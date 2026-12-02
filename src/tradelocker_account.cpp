#include "metarpc/tradelocker_account.hpp"

#include "account_core.hpp"


#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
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
    for (const char* word : {"stream", "goaway", "http", "received message", "message returned", "no status", "transport", "socket", "proxy", "network", "reset", "handshake", "ping"}) {
        if (small.find(word) != std::string::npos) return true;
    }
    return small.empty();
}

/// True when the answer to a trade is a refusal that the service really sent.
///
/// gRPC also makes up statuses of its own: for a stream reset, a GOAWAY, a proxy's error page, an answer it cannot use. Such a trade may have run.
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

StatusCode codeOf(const grpc::Status& status) { return static_cast<StatusCode>(static_cast<int>(status.error_code())); }

ApiException errorOf(const grpc::Status& status, const std::string& clientRequestId, const std::string& connectionId) {
    const std::string reason = reasonOf(status.error_message());
    return ApiException(reason.empty() ? statusName(codeOf(status)) : reason, status.error_message(), codeOf(status), clientRequestId, connectionId);
}

ApiException closedError() { return ApiException("CLIENT_CLOSED", "This account object is closed.", StatusCode::CANCELLED); }

std::string AccountCore::connectionFor(const CallOptions& options) const {
    const std::string id = options.connectionId ? *options.connectionId : currentId();
    if (!isPrintable(id)) throw std::invalid_argument("the connection id is not valid");
    return id;
}

// ---------------------------------------------------------------- trades

template <class Request>
api::Command AccountCore::trade(const char* operation, grpc::Status (api::TradingHelper::Stub::*method)(grpc::ClientContext*, const Request&, api::Command*),
                                Request request, const CallOptions& options, bool resting) const {
    const std::string clientRequestId = requestId(std::string(request.client_request_id()));
    request.set_client_request_id(clientRequestId);
    const std::string connection = connectionFor(options);
    if (closing.cancelled()) throw ApiException("CLIENT_CLOSED", "This account object is closed. Nothing was sent.", StatusCode::CANCELLED, clientRequestId, connection);
    if (options.cancel.cancelled()) {
        throw ApiException("CANCELLED", "The trade was cancelled before it was sent. Nothing was sent.", StatusCode::CANCELLED, clientRequestId, connection);
    }
    remember(operation, clientRequestId, connection, resting);
    api::Command reply;
    grpc::Status status;
    // From here on the request may be on its way. Whatever goes wrong, it is never sent again.
    try {
        status = call(*trading, method, request, reply, connection, options);
    } catch (const std::exception& error) {
        throw TradeOutcomeUnknown(operation, clientRequestId, StatusCode::UNKNOWN, error.what(), connection);
    } catch (...) {
        throw TradeOutcomeUnknown(operation, clientRequestId, StatusCode::UNKNOWN, {}, connection);
    }
    if (status.ok()) {
        if (reply.ByteSizeLong() == 0) throw TradeOutcomeUnknown(operation, clientRequestId, StatusCode::UNKNOWN, "the answer held no command", connection);
        return reply;
    }
    if (isRefusal(status)) throw errorOf(status, clientRequestId, connection);
    throw TradeOutcomeUnknown(operation, clientRequestId, codeOf(status), status.error_message(), connection);
}

// ---------------------------------------------------------------- streams

struct Stream::State {
    using Opener = std::function<std::unique_ptr<grpc::ClientReader<api::StreamEvent>>(AccountCore&, grpc::ClientContext&)>;
    using Clock = std::chrono::steady_clock;

    std::shared_ptr<AccountCore> core;
    std::string name, connection;
    StreamHandlers handlers;
    Opener open;
    CancellationToken stop;
    std::atomic<int> reconnects{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool ended = false;
    std::exception_ptr error;
    grpc::ClientContext* current = nullptr;  // while the stream waits for an event
    Clock::time_point waitingSince;
    bool silent = false;
    std::thread thread, watchdog;

    bool stopped() const { return stop.cancelled() || core->closing.cancelled(); }

    void run() {
        std::exception_ptr failure;
        try {
            read();
        } catch (...) {
            failure = std::current_exception();
        }
        std::lock_guard<std::mutex> lock(mutex);
        ended = true;
        error = failure;
        changed.notify_all();
    }

    /// Drops a stream that got no event for too long: its link is dead although nobody closed it.
    void watch() {
        const milliseconds step = std::max(milliseconds(10), std::min(milliseconds(1000), core->streamSilence / 4));
        std::unique_lock<std::mutex> lock(mutex);
        while (!changed.wait_for(lock, step, [this] { return ended; })) {
            if (current && !silent && Clock::now() - waitingSince > core->streamSilence) {
                silent = true;
                current->TryCancel();
            }
        }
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

    /// The next event. The time is watched only while the stream waits for the network, not while a handler runs.
    bool next(grpc::ClientReader<api::StreamEvent>& reader, grpc::ClientContext& context, api::StreamEvent& event) {
        waiting(&context);
        const bool more = reader.Read(&event);
        waiting(nullptr);
        return more;
    }

    void read() {
        CancelHook onClose(core->closing, [this] { stop.cancel(); });
        milliseconds wait = FIRST_STREAM_WAIT;
        while (!stopped()) {
            grpc::ClientContext context;
            core->addHeaders(context, connection);
            CancelHook onStop(stop, [&context] { context.TryCancel(); });
            const auto reader = open(*core, context);
            api::StreamEvent event;
            while (next(*reader, context, event)) {
                if (stopped()) break;
                wait = FIRST_STREAM_WAIT;
                try {
                    handlers.onEvent(event);
                } catch (...) {
                    end(context, *reader);
                    throw;
                }
            }
            if (stopped()) {
                end(context, *reader);
                return;
            }
            const grpc::Status status = reader->Finish();
            const bool quiet = wasSilent();
            if (stopped()) return;
            if (!quiet && !canSubscribeAgain(status)) throw errorOf(status);
            // The service ends streams normally when it is updated. The client is expected to subscribe again.
            const ApiException lost = quiet ? ApiException("STREAM_SILENT", "STREAM_SILENT: no event for too long; subscribing again.", StatusCode::DEADLINE_EXCEEDED)
                                      : status.ok() ? ApiException("STREAM_ENDED", "STREAM_ENDED: the service ended the stream; subscribing again.", StatusCode::OK)
                                                    : errorOf(status);
            if (handlers.onReconnect) {
                try {
                    handlers.onReconnect(StreamReconnect{name, lost, wait});
                } catch (...) {
                    // A handler that fails must not end the stream.
                }
            }
            if (stop.waitFor(wait)) return;
            wait = std::min(wait * 2, LONGEST_STREAM_WAIT);
            ++reconnects;
        }
    }

    static void end(grpc::ClientContext& context, grpc::ClientReader<api::StreamEvent>& reader) {
        context.TryCancel();
        api::StreamEvent rest;
        while (reader.Read(&rest)) {
        }
        reader.Finish();
    }

    static std::shared_ptr<State> start(std::shared_ptr<AccountCore> core, const char* name, const std::optional<std::string>& connectionId, StreamHandlers handlers, Opener open) {
        if (!handlers.onEvent) throw std::invalid_argument("onEvent is required");
        core->requireOpen();
        auto state = std::make_shared<State>();
        state->name = name;
        state->connection = core->connectionFor(connectionId ? CallOptions(*connectionId) : CallOptions());  // for every later subscription too
        state->core = std::move(core);
        state->handlers = std::move(handlers);
        state->open = std::move(open);
        state->watchdog = std::thread([state] { state->watch(); });
        state->thread = std::thread([state] { state->run(); });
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
    if (std::this_thread::get_id() == state_->thread.get_id()) {
        state_->thread.detach();  // destroyed by one of its own handlers
        state_->watchdog.detach();
    } else {
        state_->thread.join();
        state_->watchdog.join();
    }
    state_.reset();
}

void Stream::cancel() { state_->stop.cancel(); }

int Stream::reconnects() const { return state_->reconnects; }

void Stream::wait() {
    while (!waitFor(std::chrono::hours(1))) {
    }
}

bool Stream::waitFor(milliseconds time) {
    if (std::this_thread::get_id() == state_->thread.get_id()) throw std::logic_error("a stream handler cannot wait for its own stream");
    std::unique_lock<std::mutex> lock(state_->mutex);
    if (!state_->changed.wait_for(lock, time, [this] { return state_->ended; })) return false;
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
    c.id = c.givenId = options.id;
    setCallTimeout(options.callTimeout);
    if (options.streamSilence <= milliseconds(0)) throw std::invalid_argument("streamSilence must be more than zero");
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
    const auto sent = core_->sentTrade(operation, clientRequestId);
    return sent ? std::optional<std::string>(sent->connection) : std::nullopt;
}

void TradeLockerAccount::setCallTimeout(milliseconds timeout) {
    if (timeout <= milliseconds(0)) throw std::invalid_argument("the timeout must be more than zero");
    std::lock_guard<std::mutex> lock(core_->mutex);
    core_->callTimeout = timeout;
}

// ---------------------------------------------------------------- sign-in

api::AuthenticationReply TradeLockerAccount::authenticateWithPassword(const std::string& email, const std::string& password, const std::string& server) {
    api::AuthenticationRequest request;
    request.set_email(email);
    request.set_password(password);
    request.set_server(server);
    return authenticate(request);
}

api::AuthenticationReply TradeLockerAccount::authenticate(const api::AuthenticationRequest& request) {
    auto reply = core_->once(*core_->auth, &api::Authentication::Stub::Authenticate, request, "");
    std::lock_guard<std::mutex> lock(core_->mutex);
    core_->grantId = reply.grant_id();
    core_->accounts.assign(reply.accounts().begin(), reply.accounts().end());
    return reply;
}

api::ConnectionData TradeLockerAccount::connect(const std::string& accountId, const std::optional<std::string>& grantId) {
    needId(accountId, "accountId");
    api::ConnectRequest request;
    request.set_grant_id(grantId ? *grantId : this->grantId());
    request.set_account_id(accountId);
    // The id is chosen here, so that a Connect whose answer was lost can be repeated without opening a second connection.
    const std::string pendingKey = std::string(request.grant_id()) + "\n" + accountId;
    std::string sendId = core_->givenId;
    if (sendId.empty()) {
        std::lock_guard<std::mutex> lock(core_->mutex);
        const auto pending = core_->pendingIds.find(pendingKey);
        if (pending == core_->pendingIds.end()) {
            sendId = newGuid();
        } else {
            sendId = pending->second;
            core_->pendingIds.erase(pending);
        }
    }
    api::ConnectionReply reply;
    try {
        reply = core_->once(*core_->connection, &api::Connection::Stub::Connect, request, sendId);
    } catch (const ApiException& error) {
        if (core_->givenId.empty() && TradeOutcomeUnknown::isUnknown(error.statusCode())) {
            std::lock_guard<std::mutex> lock(core_->mutex);
            core_->pendingIds[pendingKey] = sendId;
        }
        throw;
    }
    if (reply.data().id().empty() || !isPrintable(std::string(reply.data().id()))) throw ApiException("EMPTY_REPLY", "The answer holds no connection id.", StatusCode::UNKNOWN);
    std::lock_guard<std::mutex> lock(core_->mutex);
    core_->grantId = request.grant_id();
    core_->id = reply.data().id();
    if (std::find(core_->openIds.begin(), core_->openIds.end(), core_->id) == core_->openIds.end()) core_->openIds.push_back(core_->id);
    return reply.data();
}

api::ConnectionReply TradeLockerAccount::connectByToken(const CallOptions& options) {
    auto reply = core_->read(*core_->connection, &api::Connection::Stub::ConnectByToken, api::Empty(), options);
    if (!reply.has_data()) throw ApiException("EMPTY_REPLY", "The answer holds no connection.", StatusCode::UNKNOWN);
    return reply;
}

api::ReconnectReply TradeLockerAccount::reconnect(bool force, const CallOptions& options) {
    api::ReconnectRequest request;
    if (force) request.set_force_reconnection(true);
    return core_->once(*core_->connection, &api::Connection::Stub::Reconnect, request, core_->connectionFor(options), options);
}

void TradeLockerAccount::disconnect(const std::optional<std::string>& connectionId) {
    const std::string id = core_->connectionFor(connectionId ? CallOptions(*connectionId) : CallOptions());
    core_->once(*core_->connection, &api::Connection::Stub::Disconnect, api::Empty(), id);
    std::lock_guard<std::mutex> lock(core_->mutex);
    core_->openIds.erase(std::remove(core_->openIds.begin(), core_->openIds.end(), id), core_->openIds.end());
}

DisconnectAtEnd::DisconnectAtEnd(TradeLockerAccount& account, std::function<void(const std::exception&)> onError)
    : account_(account), connectionId_(account.id()), onError_(std::move(onError)) {}

DisconnectAtEnd::~DisconnectAtEnd() {
    if (connectionId_.empty()) return;
    try {
        account_.disconnect(connectionId_);
    } catch (const std::exception& error) {
        try {
            if (onError_) onError_(error);
        } catch (...) {
        }
    }
}

// ---------------------------------------------------------------- reads

api::CapabilitiesReply TradeLockerAccount::getCapabilities(const CallOptions& options) { return core_->read(*core_->capabilities, &api::Capabilities::Stub::GetCapabilities, api::Empty(), options); }

api::AccountSummaryReply TradeLockerAccount::accountSummary(const CallOptions& options) { return core_->read(*core_->account, &api::AccountHelper::Stub::AccountSummary, api::Empty(), options); }

api::Snapshot TradeLockerAccount::openedOrders(const CallOptions& options) { return core_->read(*core_->account, &api::AccountHelper::Stub::OpenedOrders, api::Empty(), options); }

api::HistoryReply TradeLockerAccount::history(const api::HistoryRequest& request, const CallOptions& options) { return core_->read(*core_->account, &api::AccountHelper::Stub::History, withLimit(request), options); }

api::JournalReply TradeLockerAccount::journal(const CallOptions& options) { return core_->read(*core_->account, &api::AccountHelper::Stub::Journal, api::Empty(), options); }

api::InstrumentsReply TradeLockerAccount::symbols(const CallOptions& options) { return core_->read(*core_->market, &api::MarketInfo::Stub::Symbols, api::Empty(), options); }

api::Instrument TradeLockerAccount::symbolInfo(const std::string& symbolId, const CallOptions& options) {
    needId(symbolId, "symbolId");
    api::SymbolRequest request;
    request.set_symbol_id(symbolId);
    return core_->read(*core_->market, &api::MarketInfo::Stub::SymbolInfo, request, options);
}

api::Quote TradeLockerAccount::quote(const std::string& symbolId, const CallOptions& options) {
    needId(symbolId, "symbolId");
    api::SymbolRequest request;
    request.set_symbol_id(symbolId);
    return core_->read(*core_->market, &api::MarketInfo::Stub::Quote, request, options);
}

api::RequiredMarginReply TradeLockerAccount::requiredMargin(const api::RequiredMarginRequest& request, const CallOptions& options) {
    return core_->read(*core_->market, &api::MarketInfo::Stub::RequiredMargin, request, options);
}

api::BarsReply TradeLockerAccount::bars(const api::BarsRequest& request, const CallOptions& options) { return core_->read(*core_->history, &api::QuoteHistory::Stub::Bars, withLimit(request), options); }

api::Command TradeLockerAccount::getCommand(const std::string& operation, const std::string& clientRequestId, const CallOptions& options) {
    api::GetCommandRequest request;
    request.set_operation(operation);
    request.set_client_request_id(clientRequestId);
    return core_->read(*core_->trading, &api::TradingHelper::Stub::GetCommand, request, options);
}

// ---------------------------------------------------------------- trading: sent exactly once, never replayed

api::Command TradeLockerAccount::orderSend(const api::PlaceOrderRequest& request, const CallOptions& options) {
    needId(std::string(request.symbol_id()), "symbol_id");
    needPositive(request.quantity(), "quantity");
    if (request.type() == "market" && request.has_price()) throw std::invalid_argument("a market order has no price");
    if (request.type() != "market" && !request.has_price()) throw std::invalid_argument("price is required for limit and stop orders");
    if (request.has_price()) needPositive(request.price(), "price");
    if (request.has_stop_loss()) needPositive(request.stop_loss(), "stop_loss");
    if (request.has_take_profit()) needPositive(request.take_profit(), "take_profit");
    return core_->trade("OrderSend", &api::TradingHelper::Stub::OrderSend, request, options, request.type() != "market");
}

api::Command TradeLockerAccount::orderCancel(const api::CancelOrderRequest& request, const CallOptions& options) {
    needId(std::string(request.order_id()), "order_id");
    return core_->trade("OrderCancel", &api::TradingHelper::Stub::OrderCancel, request, options, false);
}

api::Command TradeLockerAccount::orderModify(const api::ModifyOrderRequest& request, const CallOptions& options) {
    needId(std::string(request.order_id()), "order_id");
    if (request.has_quantity()) needPositive(request.quantity(), "quantity");
    if (request.has_price()) needPositive(request.price(), "price");
    checkProtection(request.stop_loss(), "stop_loss");
    checkProtection(request.take_profit(), "take_profit");
    return core_->trade("OrderModify", &api::TradingHelper::Stub::OrderModify, request, options, false);
}

api::Command TradeLockerAccount::positionClose(const api::ClosePositionRequest& request, const CallOptions& options) {
    needId(std::string(request.position_id()), "position_id");
    needPositive(request.quantity(), "quantity");
    return core_->trade("PositionClose", &api::TradingHelper::Stub::PositionClose, request, options, false);
}

api::Command TradeLockerAccount::positionModify(const api::ModifyPositionRequest& request, const CallOptions& options) {
    needId(std::string(request.position_id()), "position_id");
    checkProtection(request.stop_loss(), "stop_loss");
    checkProtection(request.take_profit(), "take_profit");
    return core_->trade("PositionModify", &api::TradingHelper::Stub::PositionModify, request, options, false);
}

// ---------------------------------------------------------------- streams

Stream TradeLockerAccount::onQuotes(const std::vector<std::string>& symbolIds, StreamHandlers handlers, const std::optional<std::string>& connectionId) {
    if (symbolIds.empty() || symbolIds.size() > MAX_QUOTE_SYMBOLS) throw std::invalid_argument("subscribe to 1 to 20 symbols");
    for (const std::string& symbolId : symbolIds) needId(symbolId, "symbolId");
    api::SubscribeRequest request;
    for (const std::string& symbolId : symbolIds) request.add_symbol_ids(symbolId);
    return Stream(Stream::State::start(core_, "OnQuotes", connectionId, std::move(handlers),
                                       [request](AccountCore& core, grpc::ClientContext& context) { return core.streams->OnQuotes(&context, request); }));
}

Stream TradeLockerAccount::onTrade(StreamHandlers handlers, const std::optional<std::string>& connectionId) {
    return Stream(Stream::State::start(core_, "OnTrade", connectionId, std::move(handlers),
                                       [](AccountCore& core, grpc::ClientContext& context) { return core.streams->OnTrade(&context, api::Empty()); }));
}

Stream TradeLockerAccount::onAccount(StreamHandlers handlers, const std::optional<std::string>& connectionId) {
    return Stream(Stream::State::start(core_, "OnAccount", connectionId, std::move(handlers),
                                       [](AccountCore& core, grpc::ClientContext& context) { return core.streams->OnAccount(&context, api::Empty()); }));
}

}  // namespace tradelocker
}  // namespace metarpc
