#include "metarpc/tradelocker_account.hpp"

#include "account_core.hpp"


#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <exception>
#include <iterator>
#include <mutex>
#include <random>
#include <thread>
#include <utility>

namespace metarpc {
namespace tradelocker {

namespace {

using std::chrono::milliseconds;

constexpr int MAX_MESSAGE_BYTES = 100 * 1024 * 1024;
constexpr int MAX_ROWS = 1000;
constexpr std::size_t MAX_QUOTE_SYMBOLS = 20;
constexpr milliseconds DISCONNECT_LIMIT{10000};
constexpr milliseconds CONNECT_GRACE{5000};
constexpr milliseconds LATE_CONNECT{5000};  // a Connect without an answer may still open its connection this long
constexpr milliseconds LATE_CONNECT_STEP{250};
constexpr milliseconds FIRST_STREAM_WAIT{500};
constexpr milliseconds LONGEST_STREAM_WAIT{10000};

bool isLetterOrDigit(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool isHex(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); }

std::string trim(const std::string& text) {
    const char* blank = " \t\r\n\v\f";
    const std::size_t from = text.find_first_not_of(blank);
    return from == std::string::npos ? std::string() : text.substr(from, text.find_last_not_of(blank) - from + 1);
}

/// gRPC stops the program on a header it cannot send, so such text must not get that far.
bool isPrintable(const std::string& text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= 0x20 && c < 0x7f; });
}

/// 32 hex digits, with all four dashes or none.
bool isGuid(const std::string& text) {
    const bool dashes = text.size() == 36;
    if (!dashes && text.size() != 32) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool dash = dashes && (i == 8 || i == 13 || i == 18 || i == 23);
        if (dash ? text[i] != '-' : !isHex(text[i])) return false;
    }
    return true;
}

}  // namespace

std::string canonicalId(const std::string& connectionId) {
    if (!isGuid(connectionId)) return connectionId;
    std::string id;
    for (const char c : connectionId) {
        if (c == '-') continue;
        if (id.size() == 8 || id.size() == 13 || id.size() == 18 || id.size() == 23) id += '-';
        id += c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    return id;
}

namespace {

/// Argument, else environment, else TRIAL. A blank key never reaches the service.
std::string resolveKey(const std::string& given) {
    std::string key = trim(given);
    if (key.empty()) {
        const char* environment = std::getenv("MRPC_API_KEY");
        key = trim(environment ? environment : "");
    }
    if (key.empty()) key = "TRIAL";
    if (!isPrintable(key)) throw std::invalid_argument("the API key may hold printable ASCII characters only");
    return key;
}

bool startsWith(const std::string& text, const std::string& start) { return text.compare(0, start.size(), start) == 0; }

/// host:port without a scheme. `plain` becomes true for http://, which is allowed to this computer only.
std::string resolveServer(const std::string& given, bool& plain) {
    std::string server = trim(given);
    if (server.empty()) return TradeLockerAccount::DEFAULT_SERVER;
    plain = startsWith(server, "http://");
    if (plain) server.erase(0, 7);
    if (startsWith(server, "https://")) server.erase(0, 8);
    while (!server.empty() && server.back() == '/') server.pop_back();
    std::string host = server, port = plain ? "80" : "443";
    const std::size_t colon = server.rfind(':');
    const bool six = !server.empty() && server[0] == '[';
    if (colon != std::string::npos && (!six || (colon > 0 && server[colon - 1] == ']'))) {
        host = server.substr(0, colon);
        port = server.substr(colon + 1);
    }
    bool hostOk = !host.empty() && std::all_of(host.begin(), host.end(), [](char c) { return isLetterOrDigit(c) || c == '.' || c == '-' || c == '_'; });
    if (six) hostOk = host.size() > 3 && host.back() == ']' && std::all_of(host.begin() + 1, host.end() - 1, [](char c) { return isHex(c) || c == ':' || c == '.'; });
    const bool portOk = !port.empty() && port.size() <= 5 && std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!hostOk || !portOk) throw std::invalid_argument("grpcServer must look like host:port");
    if (plain && host != "127.0.0.1" && host != "localhost" && host != "[::1]") throw std::invalid_argument("the endpoint is always TLS: use host:port or https://host:port");
    return host + ":" + port;
}

std::string newGuid() {
    const std::string hex = newRequestId();
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-4" + hex.substr(13, 3) + "-a" + hex.substr(17, 3) + "-" + hex.substr(20, 12);
}

void needId(const std::string& id, const char* name) {
    if (id.empty()) throw std::invalid_argument(std::string(name) + " is empty");
}

/// A number of a trade: a plain decimal of more than zero.
void needPositive(const api::DecimalValue& value, const char* name) {
    if (Decimal(std::string(value.value())).sign() <= 0) throw std::invalid_argument(std::string(name) + " must be more than zero");
}

void checkProtection(const api::ProtectionChange& change, const char* name) {
    if (change.change_case() == api::ProtectionChange::kValue) needPositive(change.value(), name);
}

/// The service needs a limit of 1 to 1000.
template <class Request>
Request withLimit(Request request) {
    if (request.limit() == 0) request.set_limit(MAX_ROWS);
    if (request.limit() < 1 || request.limit() > MAX_ROWS) throw std::invalid_argument("limit must be 1 to 1000");
    return request;
}

/// True when a text can come from gRPC itself or from a proxy: then it names the network. An empty text says nothing, so it counts too.
bool namesTheNetwork(const std::string& text) {
    std::string small;
    for (const char c : text) small += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    for (const char* word : {"stream", "goaway", "http", "received message", "message returned", "no status", "transport", "socket", "proxy", "network", "reset", "handshake", "ping", "metadata", "header"}) {
        if (small.find(word) != std::string::npos) return true;
    }
    return small.empty();
}

/// True when a stream that ended like this is worth subscribing again.
bool canSubscribeAgain(const grpc::Status& status) {
    const std::string reason = reasonOf(status.error_message());
    if (reason == "RATE_LIMITED" || reason == "AUTHORITY_BUSY" || reason.find("RESYNCHRONI") != std::string::npos) return true;
    switch (status.error_code()) {
        case grpc::StatusCode::OK:
        case grpc::StatusCode::UNAVAILABLE:
        case grpc::StatusCode::RESOURCE_EXHAUSTED:
            return true;
        case grpc::StatusCode::INTERNAL:
        case grpc::StatusCode::UNKNOWN:
        case grpc::StatusCode::CANCELLED:  // not by the caller: that was looked at before
            return reason.empty();         // it came from the network, not from the service
        default:
            return false;
    }
}

}  // namespace

// ---------------------------------------------------------------- shared with the service layer

std::string newRequestId() {
    static std::atomic<std::uint64_t> counter{0};
    std::random_device random;
    const auto half = [&random] { return (static_cast<std::uint64_t>(random()) << 32) | random(); };
    // The time and a counter are mixed in: should a platform's random_device repeat itself, the id still does not.
    const std::uint64_t now = static_cast<std::uint64_t>(std::chrono::system_clock::now().time_since_epoch().count());
    const std::uint64_t parts[] = {half() ^ now, half() ^ (++counter * 0x9E3779B97F4A7C15ULL)};
    std::string id;
    for (const std::uint64_t part : parts) {
        for (int shift = 60; shift >= 0; shift -= 4) id += "0123456789abcdef"[(part >> shift) & 15];
    }
    return id;
}

std::string requestId(const std::string& given) {
    if (given.empty()) return newRequestId();
    const bool ok = given.size() >= 8 && given.size() <= 100 && std::all_of(given.begin(), given.end(), [](char c) { return isLetterOrDigit(c) || c == '_' || c == '-'; });
    if (!ok) throw std::invalid_argument("client_request_id must be 8 to 100 characters of A-Z a-z 0-9 _ -");
    return given;
}

std::string reasonOf(const std::string& detail) {
    std::size_t i = 0;
    while (i < detail.size() && ((detail[i] >= 'A' && detail[i] <= 'Z') || (detail[i] >= '0' && detail[i] <= '9') || detail[i] == '_')) ++i;
    if (i < 3 || (i < detail.size() && detail[i] != ':')) return {};
    const std::string reason = detail.substr(0, i);
    return reason == "CLIENT" || reason == "SERVER" ? std::string() : reason;  // "CLIENT: Received message larger than max" is gRPC's own text
}

/// True when the answer to a call is a refusal that the service really sent.
///
/// gRPC also makes up statuses of its own: for a stream reset, a GOAWAY, a proxy's error page, an answer it cannot use. Such a call may have been executed.
/// UNAVAILABLE, DEADLINE_EXCEEDED, UNKNOWN, INTERNAL and CANCELLED are never a refusal. Of the others gRPC can make up only the four below. gRPC C++ tells
/// the two apart by the text only. A refusal of the service has a REASON token or a plain text; everything else counts as unknown, to be safe.
bool isRefusal(const grpc::Status& status) {
    if (TradeOutcomeUnknown::isUnknown(codeOf(status))) return false;
    switch (status.error_code()) {
        case grpc::StatusCode::RESOURCE_EXHAUSTED:
        case grpc::StatusCode::PERMISSION_DENIED:
        case grpc::StatusCode::UNAUTHENTICATED:
        case grpc::StatusCode::UNIMPLEMENTED:
            return !reasonOf(status.error_message()).empty() || !namesTheNetwork(status.error_message());
        default:
            return true;
    }
}

StatusCode codeOf(const grpc::Status& status) { return static_cast<StatusCode>(static_cast<int>(status.error_code())); }

ApiException errorOf(const grpc::Status& status, const std::string& clientRequestId, const std::string& connectionId) {
    const std::string reason = reasonOf(status.error_message());
    return ApiException(reason.empty() ? statusName(codeOf(status)) : reason, status.error_message(), codeOf(status), clientRequestId, connectionId);
}

ApiException closedError() { return ApiException("CLIENT_CLOSED", "This account object is closed.", StatusCode::CANCELLED); }

void needSendable(const std::string& connectionId) {
    if (!isPrintable(connectionId)) throw std::invalid_argument("the connection id is not valid: it may hold printable ASCII characters only, and no line break");
}

void needTime(milliseconds time, const char* name) {
    if (time <= milliseconds(0) || time > LONGEST_WAIT) throw std::invalid_argument(std::string(name) + " must be more than zero and at most 24 hours");
}

CallOptions AccountCore::pin(const CallOptions& options) const {
    if (options.pinnedAccount) return options;
    CallOptions pinned = options;
    std::lock_guard<std::mutex> lock(mutex);
    pinned.connectionId = canonicalId(pinned.connectionId.value_or(id));
    needSendable(*pinned.connectionId);
    const auto found = identities.find(*pinned.connectionId);
    const Identity now = found == identities.end() ? Identity{} : found->second;
    pinned.pinnedAccount = std::make_shared<const PinnedAccount>(PinnedAccount{now.account, now.changes});
    return pinned;
}

// ---------------------------------------------------------------- trades

template <class Request>
TradeCommand AccountCore::trade(const char* operation, grpc::Status (api::TradingHelper::Stub::*method)(grpc::ClientContext*, const Request&, api::Command*),
                                Request request, const CallOptions& options, bool resting) const {
    const std::string clientRequestId = requestId(std::string(request.client_request_id()));
    request.set_client_request_id(clientRequestId);
    const CallOptions pinned = pin(options);
    const std::string connection = *pinned.connectionId;
    if (closing.cancelled()) throw ApiException("CLIENT_CLOSED", "This account object is closed. Nothing was sent.", StatusCode::CANCELLED, clientRequestId, connection);
    if (options.cancel.cancelled()) {
        throw ApiException("CANCELLED", "The trade was cancelled before it was sent. Nothing was sent.", StatusCode::CANCELLED, clientRequestId, connection);
    }
    try {
        requireOpenConnection(pinned);
        requireSameAccount(pinned);
    } catch (const ApiException& error) {
        throw ApiException(error.code(), error.message(), error.statusCode(), clientRequestId, connection);
    }
    needTime(options.timeout.value_or(timeout()), "the timeout of the call");
    remember(operation, clientRequestId, connection, resting);
    api::Command reply;
    grpc::Status status;
    // From here on the request may be on its way. Whatever goes wrong, it is never sent again.
    try {
        status = call(*trading, method, request, reply, connection, pinned);
    } catch (const std::exception& error) {
        throw TradeOutcomeUnknown(operation, clientRequestId, StatusCode::UNKNOWN, error.what(), connection);
    } catch (...) {
        throw TradeOutcomeUnknown(operation, clientRequestId, StatusCode::UNKNOWN, {}, connection);
    }
    if (status.ok()) {
        if (reply.ByteSizeLong() == 0) throw TradeOutcomeUnknown(operation, clientRequestId, StatusCode::UNKNOWN, "the answer held no command", connection);
        return TradeCommand(std::move(reply), connection);
    }
    if (isRefusal(status)) throw errorOf(status, clientRequestId, connection);
    throw TradeOutcomeUnknown(operation, clientRequestId, codeOf(status), status.error_message(), connection);
}

// ---------------------------------------------------------------- streams

struct Stream::State {
    using Opener = std::function<std::unique_ptr<grpc::ClientReader<api::StreamEvent>>(AccountCore&, grpc::ClientContext&)>;
    using Clock = std::chrono::steady_clock;

    /// Something for the handlers: an event, or the news that the stream subscribes again.
    struct Item {
        std::string key;  ///< a newer item with the same key takes the place of an older one
        api::StreamEvent event;
        std::optional<StreamReconnect> again;
    };

    std::shared_ptr<AccountCore> core;
    std::string name;
    CallOptions pinned;
    StreamHandlers handlers;
    Opener open;
    CancellationToken stop;
    std::atomic<int> reconnects{0};
    std::mutex mutex;
    std::condition_variable changed;
    std::deque<Item> waitingItems;
    bool readerDone = false, ended = false;
    std::exception_ptr error;
    grpc::ClientContext* current = nullptr;  // while the stream waits for an event
    Clock::time_point waitingSince;
    bool silent = false;
    std::thread reader, deliverer, watchdog;

    bool stopped() const { return stop.cancelled() || core->closing.cancelled(); }

    // ------------------------------------------------------------ the three threads

    void runReader() {
        std::exception_ptr failure;
        try {
            read();
        } catch (...) {
            failure = std::current_exception();
        }
        std::lock_guard<std::mutex> lock(mutex);
        readerDone = true;
        if (failure && !error) error = failure;
        changed.notify_all();
    }

    /// Calls the handlers. Events that came while a handler was busy are there already, the newest of each kind.
    void runDeliverer() {
        for (;;) {
            Item item;
            {
                std::unique_lock<std::mutex> lock(mutex);
                changed.wait(lock, [this] { return readerDone || !waitingItems.empty(); });
                if (waitingItems.empty()) break;
                item = std::move(waitingItems.front());
                waitingItems.pop_front();
            }
            if (stopped()) continue;  // what is left is not delivered any more
            if (item.again) {
                try {
                    handlers.onReconnect(*item.again);
                } catch (...) {
                    // A handler that fails must not end the stream.
                }
                continue;
            }
            try {
                handlers.onEvent(item.event);
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!error) error = std::current_exception();
                }
                stop.cancel();
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        ended = true;
        changed.notify_all();
    }

    /// Drops a stream that got no event for too long: its link is dead although nobody closed it.
    void runWatchdog() {
        const milliseconds step = std::max(milliseconds(10), std::min(milliseconds(1000), core->streamSilence / 4));
        std::unique_lock<std::mutex> lock(mutex);
        while (!readerDone) {
            changed.wait_for(lock, step, [this] { return readerDone; });
            if (current && !silent && Clock::now() - waitingSince > core->streamSilence) {
                silent = true;
                current->TryCancel();
            }
        }
    }

    // ------------------------------------------------------------ reading

    void put(Item item) {
        std::lock_guard<std::mutex> lock(mutex);
        bool againBehind = false;  // the news of a new subscription must stay in front of its events
        for (auto old = waitingItems.rbegin(); old != waitingItems.rend(); ++old) {
            if (old->key == item.key && !againBehind) {
                *old = std::move(item);  // keeps its turn, so that no symbol waits for ever behind a busier one
                changed.notify_all();
                return;
            }
            if (old->key == item.key) {
                waitingItems.erase(std::next(old).base());
                break;
            }
            againBehind = againBehind || old->again.has_value();
        }
        waitingItems.push_back(std::move(item));
        changed.notify_all();
    }

    static std::string keyOf(const api::StreamEvent& event) {
        if (event.has_quote()) return "quote " + std::string(event.quote().symbol_id());
        if (event.has_snapshot()) return "snapshot";
        if (event.has_account()) return "account";
        return "kind " + std::string(event.kind());
    }

    void waiting(grpc::ClientContext* context) {
        std::lock_guard<std::mutex> lock(mutex);
        current = context;
        waitingSince = Clock::now();
    }

    bool wasSilent() {
        std::lock_guard<std::mutex> lock(mutex);
        return std::exchange(silent, false);
    }

    bool next(grpc::ClientReader<api::StreamEvent>& source, grpc::ClientContext& context, api::StreamEvent& event) {
        waiting(&context);
        const bool more = source.Read(&event);
        waiting(nullptr);
        return more;
    }

    void read() {
        CancelHook onClose(core->closing, [this] { stop.cancel(); });
        milliseconds wait = FIRST_STREAM_WAIT;
        while (!stopped()) {
            if (core->isUndecided(pinned)) {  // a Connect with this id is on its way: wait for its result
                stop.waitFor(milliseconds(50));
                continue;
            }
            core->requireSameAccount(pinned);  // the id may be used for another account by now
            grpc::ClientContext context;
            core->addHeaders(context, *pinned.connectionId);
            CancelHook onStop(stop, [&context] { context.TryCancel(); });
            const auto source = open(*core, context);
            api::StreamEvent event;
            while (next(*source, context, event)) {
                if (stopped()) break;
                core->requireSameAccountOr(pinned, [&] { end(context, *source); });
                wait = FIRST_STREAM_WAIT;
                put(Item{keyOf(event), event, std::nullopt});
            }
            if (stopped()) {
                end(context, *source);
                return;
            }
            const grpc::Status status = source->Finish();
            const bool quiet = wasSilent();
            if (stopped()) return;
            if (!quiet && !canSubscribeAgain(status)) throw errorOf(status);
            // The service ends streams normally when it is updated. The client is expected to subscribe again.
            const ApiException lost = quiet ? ApiException("STREAM_SILENT", "STREAM_SILENT: no event for too long; subscribing again.", StatusCode::DEADLINE_EXCEEDED)
                                      : status.ok() ? ApiException("STREAM_ENDED", "STREAM_ENDED: the service ended the stream; subscribing again.", StatusCode::OK)
                                                    : errorOf(status);
            if (handlers.onReconnect) put(Item{"again", {}, StreamReconnect{name, lost, wait}});
            if (stop.waitFor(wait)) return;
            wait = std::min(wait * 2, LONGEST_STREAM_WAIT);
            ++reconnects;
        }
    }

    static void end(grpc::ClientContext& context, grpc::ClientReader<api::StreamEvent>& source) {
        context.TryCancel();
        api::StreamEvent rest;
        while (source.Read(&rest)) {
        }
        source.Finish();
    }

    static std::shared_ptr<State> start(std::shared_ptr<AccountCore> core, const char* name, const std::optional<std::string>& connectionId, StreamHandlers handlers, Opener open) {
        if (!handlers.onEvent) throw std::invalid_argument("onEvent is required");
        core->requireOpen();
        auto state = std::make_shared<State>();
        state->name = name;
        state->pinned = core->pin(connectionId ? CallOptions(*connectionId) : CallOptions());  // for every later subscription too
        state->core = std::move(core);
        state->handlers = std::move(handlers);
        state->open = std::move(open);
        try {
            state->watchdog = std::thread([state] { state->runWatchdog(); });
            state->deliverer = std::thread([state] { state->runDeliverer(); });
            state->reader = std::thread([state] { state->runReader(); });
        } catch (...) {  // the system has no more threads: end those that did start
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->readerDone = true;
                state->changed.notify_all();
            }
            if (state->watchdog.joinable()) state->watchdog.join();
            if (state->deliverer.joinable()) state->deliverer.join();
            throw;
        }
        return state;
    }
};

Stream::Stream(std::shared_ptr<State> state) : state_(std::move(state)) {}
Stream::Stream(Stream&&) noexcept = default;
Stream::~Stream() { finish(); }

Stream& Stream::operator=(Stream&& other) noexcept {
    if (this != &other) {
        finish();
        state_ = std::move(other.state_);
    }
    return *this;
}

void Stream::finish() {
    if (!state_) return;
    state_->stop.cancel();
    const bool byOwnHandler = std::this_thread::get_id() == state_->deliverer.get_id();
    for (std::thread* thread : {&state_->reader, &state_->watchdog, &state_->deliverer}) {
        if (byOwnHandler) {
            thread->detach();  // it ends by itself, and it holds what it needs
        } else {
            thread->join();
        }
    }
    state_.reset();
}

void Stream::cancel() {
    if (state_) state_->stop.cancel();
}

int Stream::reconnects() const { return state_ ? state_->reconnects.load() : 0; }

void Stream::wait() {
    while (!waitFor(std::chrono::hours(1))) {
    }
}

bool Stream::waitFor(milliseconds time) {
    if (!state_) return true;  // moved to another object
    if (std::this_thread::get_id() == state_->deliverer.get_id()) throw std::logic_error("a stream handler cannot wait for its own stream");
    std::unique_lock<std::mutex> lock(state_->mutex);
    if (!state_->changed.wait_for(lock, std::min(time, LONGEST_WAIT), [this] { return state_->ended; })) return false;
    if (state_->error) std::rethrow_exception(state_->error);
    return true;
}

// ---------------------------------------------------------------- values

api::DecimalValue dec(const Decimal& value) {
    api::DecimalValue message;
    message.set_value(value.str());
    return message;
}

std::optional<Decimal> toDecimal(const api::DecimalValue& value) {
    if (value.value().empty()) return std::nullopt;
    return Decimal(std::string(value.value()));
}

// ---------------------------------------------------------------- account

/// gRPC can send a call again by itself: from a retry policy (which can also arrive over DNS), or when the server went away without looking at the request.
/// A second OrderSend is a second order, so all of that is off. The only retries are the ones in AccountCore::read, and trades never go there.
/// The pings notice a link that is dead although nobody closed it.
grpc::ChannelArguments TradeLockerAccount::channelArguments() {
    grpc::ChannelArguments arguments;
    arguments.SetInt(GRPC_ARG_ENABLE_RETRIES, 0);
    arguments.SetInt(GRPC_ARG_SERVICE_CONFIG_DISABLE_RESOLUTION, 1);
    arguments.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 250);
    arguments.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 10000);
    arguments.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, 20000);
    arguments.SetInt(GRPC_ARG_KEEPALIVE_TIMEOUT_MS, 10000);
    arguments.SetInt("grpc.http2.ping_timeout_ms", 10000);  // without it newer gRPC waits a minute for the answer to a ping
    arguments.SetInt(GRPC_ARG_HTTP2_MAX_PINGS_WITHOUT_DATA, 0);
    arguments.SetMaxReceiveMessageSize(MAX_MESSAGE_BYTES);
    return arguments;
}

TradeLockerAccount::TradeLockerAccount(Options options) : TradeLockerAccount(std::move(options), nullptr) {}

TradeLockerAccount::TradeLockerAccount(Options options, std::shared_ptr<grpc::Channel> channel) : core_(std::make_shared<AccountCore>()) {
    AccountCore& c = *core_;
    c.apiKey = resolveKey(options.apiKey);
    c.grpcServer = resolveServer(options.grpcServer, c.plain);
    if (!options.id.empty() && !isGuid(options.id)) throw std::invalid_argument("the connection id must be a GUID");
    c.id = c.givenId = canonicalId(options.id);
    setCallTimeout(options.callTimeout);
    needTime(options.streamSilence, "streamSilence");
    c.streamSilence = options.streamSilence;
    if (!channel) {
        grpc::SslCredentialsOptions tls;
        tls.pem_root_certs = options.rootCertificates;
        channel = grpc::CreateCustomChannel(c.grpcServer, c.plain ? grpc::InsecureChannelCredentials() : grpc::SslCredentials(tls), channelArguments());
    }
    c.channel = std::move(channel);
    c.auth = api::Authentication::NewStub(c.channel);
    c.connection = api::Connection::NewStub(c.channel);
    c.account = api::AccountHelper::NewStub(c.channel);
    c.market = api::MarketInfo::NewStub(c.channel);
    c.trading = api::TradingHelper::NewStub(c.channel);
    c.history = api::QuoteHistory::NewStub(c.channel);
    c.streams = api::SubscriptionService::NewStub(c.channel);
    c.capabilities = api::Capabilities::NewStub(c.channel);
}

TradeLockerAccount::~TradeLockerAccount() { close(); }

void TradeLockerAccount::close() { core_->closing.cancel(); }

const std::string& TradeLockerAccount::apiKey() const { return core_->apiKey; }
const std::string& TradeLockerAccount::grpcServer() const { return core_->grpcServer; }
bool TradeLockerAccount::isTrial() const { return core_->apiKey == "TRIAL"; }
std::string TradeLockerAccount::id() const { return core_->currentId(); }
milliseconds TradeLockerAccount::callTimeout() const { return core_->timeout(); }

std::string TradeLockerAccount::grantId() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->grantId;
}

std::vector<api::ProviderAccount> TradeLockerAccount::accounts() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->accounts;
}

std::vector<std::string> TradeLockerAccount::connectionIds() const {
    std::lock_guard<std::mutex> lock(core_->mutex);
    return core_->openIds;
}

std::optional<std::string> TradeLockerAccount::connectionOf(const std::string& operation, const std::string& clientRequestId) const {
    return core_->sentConnection(operation, clientRequestId);
}

void TradeLockerAccount::setCallTimeout(milliseconds timeout) {
    needTime(timeout, "the call timeout");
    std::lock_guard<std::mutex> lock(core_->mutex);
    core_->callTimeout = timeout;
}

// ---------------------------------------------------------------- sign-in

api::AuthenticationReply TradeLockerAccount::authenticateWithPassword(const std::string& email, const std::string& password, const std::string& server) {
    const auto core = core_;
    api::AuthenticationRequest request;
    request.set_email(email);
    request.set_password(password);
    request.set_server(server);
    return authenticate(request);
}

api::AuthenticationReply TradeLockerAccount::authenticate(const api::AuthenticationRequest& request) {
    const auto core = core_;
    auto reply = core->once(*core->auth, &api::Authentication::Stub::Authenticate, request, CallOptions(""));
    std::lock_guard<std::mutex> lock(core->mutex);
    core->grantId = reply.grant_id();
    core->accounts.assign(reply.accounts().begin(), reply.accounts().end());
    return reply;
}

api::ConnectionData TradeLockerAccount::connect(const std::string& accountId, const std::optional<std::string>& grantId) {
    const auto core = core_;
    needId(accountId, "accountId");
    api::ConnectRequest request;
    request.set_grant_id(grantId ? *grantId : this->grantId());
    request.set_account_id(accountId);
    // The id is chosen here, so that a Connect whose answer was lost can be repeated without opening a second connection.
    // It is listed before it is sent: whatever happens, disconnectAll() can close it.
    const std::string pendingKey = std::string(request.grant_id()) + "\n" + accountId;
    std::string sendId = core->givenId;
    bool isNew = false;
    bool wasKnown = false;
    const milliseconds limit = core->timeout();
    struct Begun {  // Disconnect waits until this is gone
        AccountCore& core;
        std::uint64_t ticket = 0;
        ~Begun() {
            std::lock_guard<std::mutex> lock(core.mutex);
            core.connecting.erase(ticket);
            core.connectsChanged.notify_all();
        }
    } begun{*core};
    {
        std::lock_guard<std::mutex> lock(core->mutex);
        if (sendId.empty()) {
            const auto pending = core->pendingIds.find(pendingKey);
            sendId = pending == core->pendingIds.end() ? newGuid() : pending->second;
        }
        isNew = std::find(core->openIds.begin(), core->openIds.end(), sendId) == core->openIds.end();
        if (isNew) core->openIds.push_back(sendId);
        wasKnown = core->identities.count(sendId) != 0;
        // From now on the id may stand for the new account. What was started for another one must not send anything with it.
        core->identities[sendId].next = accountId;
        begun.ticket = core->identities[sendId].ticket = ++core->tickets;
        core->connecting[begun.ticket] = {sendId, std::chrono::steady_clock::now() + limit + CONNECT_GRACE};
    }
    api::ConnectionReply reply;
    bool refused = false;
    std::optional<ApiException> problem;
    try {
        core->requireOpen();
    } catch (const ApiException& error) {  // nothing was sent
        refused = true;
        problem = error;
    }
    if (!problem) {
        try {
            CallOptions bounded;
            bounded.timeout = limit;
            const grpc::Status status = core->call(*core->connection, &api::Connection::Stub::Connect, request, reply, sendId, bounded, false);
            if (!status.ok()) {
                refused = isRefusal(status);  // a status that the network made up is none: the connection may be open
                problem = errorOf(status);
            } else if (reply.data().id().empty() || !isPrintable(std::string(reply.data().id()))) {
                problem = ApiException("EMPTY_REPLY", "The answer holds no connection id.", StatusCode::UNKNOWN);
            }
        } catch (const std::exception& error) {
            problem = ApiException("INTERNAL", error.what(), StatusCode::INTERNAL);
        }
    }
    std::lock_guard<std::mutex> lock(core->mutex);
    if (problem) {
        AccountCore::Identity& now = core->identities[sendId];
        now.next.clear();
        if (!refused) {  // it may be open: keep the id, and use it again next time
            if (core->givenId.empty()) core->pendingIds[pendingKey] = sendId;
            core->unclear[sendId] = core->unclear[sendId] || !isNew;
            ++now.changes;  // nobody knows which account the id stands for: what was started before must not go on
            now.opened = ++core->opened;
            now.account = accountId;
            now.closed = false;
        } else {  // a refusal says nothing about an earlier Connect with this id
            if (isNew) core->openIds.erase(std::remove(core->openIds.begin(), core->openIds.end(), sendId), core->openIds.end());
            if (!wasKnown) core->identities.erase(sendId);
        }
        throw ApiException(problem->code(), problem->message(), problem->statusCode(), {}, sendId);
    }
    const std::string id = canonicalId(std::string(reply.data().id()));
    core->pendingIds.erase(pendingKey);
    core->unclear.erase(sendId);
    core->grantId = request.grant_id();
    core->id = id;
    if (id != sendId) {  // a trial key: the service chose the id
        if (isNew) core->openIds.erase(std::remove(core->openIds.begin(), core->openIds.end(), sendId), core->openIds.end());
        if (wasKnown) {
            core->identities[sendId].next.clear();
        } else {
            core->identities.erase(sendId);
        }
    }
    core->confirmOpen(id, accountId);
    core->identities[id].next.clear();
    core->identities[id].opened = ++core->opened;  // what was read before this Connect is not valid any more
    return reply.data();
}

api::ConnectionReply TradeLockerAccount::connectByToken(const CallOptions& options) {
    const auto core = core_;
    const CallOptions pinned = core->pin(options);
    auto reply = core->read(*core->connection, &api::Connection::Stub::ConnectByToken, api::Empty(), pinned);
    if (!reply.has_data()) throw ApiException("EMPTY_REPLY", "The answer holds no connection.", StatusCode::UNKNOWN);
    // It is open, so it is billed: disconnectAll() must know it, also when an earlier run opened it.
    std::lock_guard<std::mutex> lock(core->mutex);
    core->confirmOpen(*pinned.connectionId, std::string(reply.data().account_id()));
    return reply;
}

api::ReconnectReply TradeLockerAccount::reconnect(bool force, const CallOptions& options) {
    const auto core = core_;
    api::ReconnectRequest request;
    if (force) request.set_force_reconnection(true);
    const CallOptions pinned = core->pin(options);
    auto reply = core->once(*core->connection, &api::Connection::Stub::Reconnect, request, pinned);
    if (reply.has_data() && !reply.data().account_id().empty()) {
        std::lock_guard<std::mutex> lock(core->mutex);
        core->confirmOpen(*pinned.connectionId, std::string(reply.data().account_id()));
    }
    return reply;
}

AccountCore::Closing AccountCore::closeConnection(const std::string& connectionId) {
    if (!waitForConnects(connectionId)) return {grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "A connect with this id is still running."), false};
    std::uint64_t ticket = 0;
    bool isUnclear = false, mayBeTwo = false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto known = identities.find(connectionId);
        if (known != identities.end()) ticket = known->second.ticket;
        const auto found = unclear.find(connectionId);
        isUnclear = found != unclear.end();
        mayBeTwo = isUnclear && found->second;
    }
    CallOptions limited;
    limited.timeout = std::min(timeout(), DISCONNECT_LIMIT);
    Closing result;
    bool wasOpen = false;
    using Clock = std::chrono::steady_clock;
    auto goneSince = Clock::now();
    for (bool first = true;; first = false) {
        api::Empty reply;
        result.status = call(*connection, &api::Connection::Stub::Disconnect, api::Empty(), reply, connectionId, limited, false);
        if (!result.status.ok() && reasonOf(result.status.error_message()) != "TERMINAL_INSTANCE_NOT_FOUND") return result;
        if (first || result.status.ok()) goneSince = Clock::now();
        wasOpen = wasOpen || result.status.ok();
        if (!isUnclear || (result.status.ok() && !mayBeTwo) || Clock::now() - goneSince >= LATE_CONNECT) break;
        std::this_thread::sleep_for(LATE_CONNECT_STEP);  // a Connect without an answer may arrive at the service after this Disconnect
    }
    if (wasOpen) result.status = grpc::Status::OK;
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = identities.find(connectionId);
    if (now != identities.end() && now->second.ticket != ticket) return result;  // a newer Connect with this id: nobody knows which of the two came last
    result.closed = true;
    openIds.erase(std::remove(openIds.begin(), openIds.end(), connectionId), openIds.end());
    unclear.erase(connectionId);
    if (connectionId == givenId) givenUsed = false;
    Identity& known = identities[connectionId];
    known.opened = ++opened;  // what was read for it is not valid any more
    ++known.changes;
    known.closed = true;
    for (auto pending = pendingIds.begin(); pending != pendingIds.end();) {
        pending = pending->second == connectionId ? pendingIds.erase(pending) : std::next(pending);
    }
    return result;
}

void TradeLockerAccount::disconnect(const std::optional<std::string>& connectionId) {
    const auto core = core_;
    const std::string id = *core->pin(connectionId ? CallOptions(*connectionId) : CallOptions()).connectionId;
    const auto result = core->closeConnection(id);
    if (!result.status.ok()) throw errorOf(result.status, {}, id);
}

std::vector<std::string> TradeLockerAccount::disconnectAll() {
    const auto core = core_;
    core->waitForConnects(std::nullopt);  // a trial key learns its id only from the answer
    std::vector<std::string> ids = connectionIds();
    // A fixed id may be open from an earlier run of the program, or opened again by another program after it was closed here.
    for (const std::string& one : {core->currentId(), core->givenId}) {
        const bool mayBeOpen = !core->identityOf(one).closed || (one == core->givenId && core->givenUsed);
        if (!one.empty() && mayBeOpen && std::find(ids.begin(), ids.end(), one) == ids.end()) ids.push_back(one);
    }
    std::vector<char> done(ids.size(), 0);
    const auto one = [&](std::size_t i) {
        try {
            done[i] = core->closeConnection(ids[i]).closed;
        } catch (...) {
        }
    };
    // All at the same time: one that does not answer must not use up the time of the others.
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (i + 1 == ids.size()) {
            one(i);
            continue;
        }
        try {
            threads.emplace_back([&one, i] { one(i); });
        } catch (const std::exception&) {  // no more threads: then one after the other
            one(i);
        }
    }
    for (auto& thread : threads) thread.join();
    std::vector<std::string> failed;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (!done[i]) failed.push_back(ids[i]);
    }
    return failed;
}

DisconnectAtEnd::DisconnectAtEnd(TradeLockerAccount& account, std::function<void(const std::vector<std::string>&)> onFailed) : account_(account), onFailed_(std::move(onFailed)) {}

DisconnectAtEnd::~DisconnectAtEnd() {
    try {
        const auto failed = account_.disconnectAll();
        if (!failed.empty() && onFailed_) onFailed_(failed);
    } catch (...) {
    }
}

// ---------------------------------------------------------------- reads

api::CapabilitiesReply TradeLockerAccount::getCapabilities(const CallOptions& options) { const auto core = core_; return core->read(*core->capabilities, &api::Capabilities::Stub::GetCapabilities, api::Empty(), options); }

api::AccountSummaryReply TradeLockerAccount::accountSummary(const CallOptions& options) { const auto core = core_; return core->read(*core->account, &api::AccountHelper::Stub::AccountSummary, api::Empty(), options); }

api::Snapshot TradeLockerAccount::openedOrders(const CallOptions& options) { const auto core = core_; return core->read(*core->account, &api::AccountHelper::Stub::OpenedOrders, api::Empty(), options); }

api::HistoryReply TradeLockerAccount::history(const api::HistoryRequest& request, const CallOptions& options) { const auto core = core_; return core->read(*core->account, &api::AccountHelper::Stub::History, withLimit(request), options); }

api::JournalReply TradeLockerAccount::journal(const CallOptions& options) { const auto core = core_; return core->read(*core->account, &api::AccountHelper::Stub::Journal, api::Empty(), options); }

api::InstrumentsReply TradeLockerAccount::symbols(const CallOptions& options) { const auto core = core_; return core->read(*core->market, &api::MarketInfo::Stub::Symbols, api::Empty(), options); }

api::Instrument TradeLockerAccount::symbolInfo(const std::string& symbolId, const CallOptions& options) {
    const auto core = core_;
    needId(symbolId, "symbolId");
    api::SymbolRequest request;
    request.set_symbol_id(symbolId);
    return core->read(*core->market, &api::MarketInfo::Stub::SymbolInfo, request, options);
}

api::Quote TradeLockerAccount::quote(const std::string& symbolId, const CallOptions& options) {
    const auto core = core_;
    needId(symbolId, "symbolId");
    api::SymbolRequest request;
    request.set_symbol_id(symbolId);
    return core->read(*core->market, &api::MarketInfo::Stub::Quote, request, options);
}

api::RequiredMarginReply TradeLockerAccount::requiredMargin(const api::RequiredMarginRequest& request, const CallOptions& options) {
    const auto core = core_;
    return core->read(*core->market, &api::MarketInfo::Stub::RequiredMargin, request, options);
}

api::BarsReply TradeLockerAccount::bars(const api::BarsRequest& request, const CallOptions& options) { const auto core = core_; return core->read(*core->history, &api::QuoteHistory::Stub::Bars, withLimit(request), options); }

TradeCommand TradeLockerAccount::getCommand(const std::string& operation, const std::string& clientRequestId, const CallOptions& options) {
    const auto core = core_;
    api::GetCommandRequest request;
    request.set_operation(operation);
    request.set_client_request_id(clientRequestId);
    const CallOptions pinned = core->pin(options);
    return TradeCommand(core->read(*core->trading, &api::TradingHelper::Stub::GetCommand, request, pinned), *pinned.connectionId);
}

// ---------------------------------------------------------------- trading: sent exactly once, never replayed

TradeCommand TradeLockerAccount::orderSend(const api::PlaceOrderRequest& request, const CallOptions& options) {
    const auto core = core_;
    needId(std::string(request.symbol_id()), "symbol_id");
    needPositive(request.quantity(), "quantity");
    if (request.type() == "market" && request.has_price()) throw std::invalid_argument("a market order has no price");
    if (request.type() != "market" && !request.has_price()) throw std::invalid_argument("price is required for limit and stop orders");
    if (request.has_price()) needPositive(request.price(), "price");
    if (request.has_stop_loss()) needPositive(request.stop_loss(), "stop_loss");
    if (request.has_take_profit()) needPositive(request.take_profit(), "take_profit");
    return core->trade("OrderSend", &api::TradingHelper::Stub::OrderSend, request, options, request.type() != "market");
}

TradeCommand TradeLockerAccount::orderCancel(const api::CancelOrderRequest& request, const CallOptions& options) {
    const auto core = core_;
    needId(std::string(request.order_id()), "order_id");
    return core->trade("OrderCancel", &api::TradingHelper::Stub::OrderCancel, request, options, false);
}

TradeCommand TradeLockerAccount::orderModify(const api::ModifyOrderRequest& request, const CallOptions& options) {
    const auto core = core_;
    needId(std::string(request.order_id()), "order_id");
    if (request.has_quantity()) needPositive(request.quantity(), "quantity");
    if (request.has_price()) needPositive(request.price(), "price");
    checkProtection(request.stop_loss(), "stop_loss");
    checkProtection(request.take_profit(), "take_profit");
    return core->trade("OrderModify", &api::TradingHelper::Stub::OrderModify, request, options, false);
}

TradeCommand TradeLockerAccount::positionClose(const api::ClosePositionRequest& request, const CallOptions& options) {
    const auto core = core_;
    needId(std::string(request.position_id()), "position_id");
    needPositive(request.quantity(), "quantity");
    return core->trade("PositionClose", &api::TradingHelper::Stub::PositionClose, request, options, false);
}

TradeCommand TradeLockerAccount::positionModify(const api::ModifyPositionRequest& request, const CallOptions& options) {
    const auto core = core_;
    needId(std::string(request.position_id()), "position_id");
    checkProtection(request.stop_loss(), "stop_loss");
    checkProtection(request.take_profit(), "take_profit");
    return core->trade("PositionModify", &api::TradingHelper::Stub::PositionModify, request, options, false);
}

// ---------------------------------------------------------------- streams

Stream TradeLockerAccount::onQuotes(const std::vector<std::string>& symbolIds, StreamHandlers handlers, const std::optional<std::string>& connectionId) {
    const auto core = core_;
    if (symbolIds.empty() || symbolIds.size() > MAX_QUOTE_SYMBOLS) throw std::invalid_argument("subscribe to 1 to 20 symbols");
    for (const std::string& symbolId : symbolIds) needId(symbolId, "symbolId");
    api::SubscribeRequest request;
    for (const std::string& symbolId : symbolIds) request.add_symbol_ids(symbolId);
    return Stream(Stream::State::start(core, "OnQuotes", connectionId, std::move(handlers),
                                       [request](AccountCore& core, grpc::ClientContext& context) { return core.streams->OnQuotes(&context, request); }));
}

Stream TradeLockerAccount::onTrade(StreamHandlers handlers, const std::optional<std::string>& connectionId) {
    const auto core = core_;
    return Stream(Stream::State::start(core, "OnTrade", connectionId, std::move(handlers),
                                       [](AccountCore& core, grpc::ClientContext& context) { return core.streams->OnTrade(&context, api::Empty()); }));
}

Stream TradeLockerAccount::onAccount(StreamHandlers handlers, const std::optional<std::string>& connectionId) {
    const auto core = core_;
    return Stream(Stream::State::start(core, "OnAccount", connectionId, std::move(handlers),
                                       [](AccountCore& core, grpc::ClientContext& context) { return core.streams->OnAccount(&context, api::Empty()); }));
}

}  // namespace tradelocker
}  // namespace metarpc
