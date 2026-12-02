#include "metarpc/tradelocker_service.hpp"

#include "account_core.hpp"

#include <algorithm>
#include <utility>

namespace metarpc {
namespace tradelocker {

namespace {

using std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

constexpr std::size_t KEPT_SYMBOL_LISTS = 16;
constexpr milliseconds FIRST_POLL{250};
constexpr milliseconds LONGEST_POLL{1000};
constexpr milliseconds LONGEST_QUESTION{10000};
constexpr milliseconds NO_RECORD_WAIT{5000};

std::string lower(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

/// `options` fixed to one connection.
CallOptions on(const std::string& connectionId, CallOptions options) {
    options.connectionId = connectionId;
    return options;
}

bool isFinal(api::CommandState state) { return state == api::COMPLETED || state == api::REJECTED || state == api::EXPIRED_BEFORE_DISPATCH; }

/// Worth asking again: the service is briefly away or busy, or the link broke.
bool askAgain(const grpc::Status& status) {
    const std::string reason = reasonOf(status.error_message());
    if (reason == "RATE_LIMITED" || reason == "AUTHORITY_BUSY") return true;
    switch (status.error_code()) {
        case grpc::StatusCode::UNAVAILABLE:
        case grpc::StatusCode::DEADLINE_EXCEEDED:
            return true;
        case grpc::StatusCode::INTERNAL:
        case grpc::StatusCode::UNKNOWN:
        case grpc::StatusCode::CANCELLED:
            return reason.empty();
        default:
            return false;
    }
}

bool isNoRecord(const grpc::Status& status) {
    return status.error_code() == grpc::StatusCode::NOT_FOUND && status.error_message().compare(0, 17, "Command not found") == 0;
}

}  // namespace

// ---------------------------------------------------------------- values

std::optional<Decimal> TradeLockerService::balance(const CallOptions& options) { return toDecimal(account_.accountSummary(options).balance()); }

std::optional<Decimal> TradeLockerService::equity(const CallOptions& options) { return toDecimal(account_.accountSummary(options).equity()); }

// ---------------------------------------------------------------- symbols

TradeLockerService::SymbolList TradeLockerService::symbolList(const std::string& connectionId, bool again, const CallOptions& options) {
    if (!again) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto kept = symbols_.find(connectionId);
        if (kept != symbols_.end()) return kept->second;
    }
    const auto reply = account_.symbols(on(connectionId, options));
    auto list = std::make_shared<const std::vector<api::Instrument>>(reply.instruments().begin(), reply.instruments().end());
    std::lock_guard<std::mutex> lock(mutex_);
    if (list->empty()) {
        symbols_.erase(connectionId);  // an empty list is never kept
    } else {
        if (symbols_.size() >= KEPT_SYMBOL_LISTS && symbols_.count(connectionId) == 0) symbols_.clear();
        symbols_[connectionId] = list;
    }
    return list;
}

/// Looks in the kept list first, and in a fresh one when that does not hold the symbol.
template <class Find>
api::Instrument TradeLockerService::findSymbol(const std::string& what, const CallOptions& options, Find find) {
    const std::string connectionId = account_.core_->connectionFor(options);
    if (what.empty()) throw std::invalid_argument("symbol is empty");
    bool kept = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        kept = symbols_.count(connectionId) != 0;
    }
    for (const bool again : {false, true}) {
        if (again && !kept) break;
        const SymbolList list = symbolList(connectionId, again, options);
        const std::vector<const api::Instrument*> found = find(*list);
        if (found.size() == 1) return *found[0];
        if (found.size() > 1) {
            std::string ids;
            for (const auto* instrument : found) ids += (ids.empty() ? "" : ", ") + std::string(instrument->name()) + "=" + std::string(instrument->id());
            throw ApiException("SYMBOL_AMBIGUOUS", "SYMBOL_AMBIGUOUS: " + what + " fits several symbols: " + ids, StatusCode::FAILED_PRECONDITION);
        }
    }
    throw ApiException("SYMBOL_NOT_FOUND", "SYMBOL_NOT_FOUND: " + what, StatusCode::NOT_FOUND);
}

api::Instrument TradeLockerService::symbol(const std::string& nameOrId, const CallOptions& options) {
    return findSymbol(nameOrId, options, [&nameOrId](const std::vector<api::Instrument>& list) {
        std::vector<const api::Instrument*> exact, similar, byId;
        const std::string small = lower(nameOrId);
        for (const auto& instrument : list) {
            if (instrument.name() == nameOrId) exact.push_back(&instrument);
            if (lower(std::string(instrument.name())) == small) similar.push_back(&instrument);
            if (instrument.id() == nameOrId) byId.push_back(&instrument);
        }
        return !exact.empty() ? exact : !similar.empty() ? similar : byId;
    });
}

api::Instrument TradeLockerService::symbolById(const std::string& id, const CallOptions& options) {
    return findSymbol(id, options, [&id](const std::vector<api::Instrument>& list) {
        std::vector<const api::Instrument*> found;
        for (const auto& instrument : list) {
            if (instrument.id() == id) found.push_back(&instrument);
        }
        return found;
    });
}

BidAsk TradeLockerService::quote(const std::string& symbol, const CallOptions& options) {
    const CallOptions fixed = on(account_.core_->connectionFor(options), options);
    const auto q = account_.quote(std::string(this->symbol(symbol, fixed).id()), fixed);
    return BidAsk{toDecimal(q.bid()), toDecimal(q.ask())};
}

std::vector<api::Position> TradeLockerService::positions(const std::optional<std::string>& symbol, const CallOptions& options) {
    const CallOptions fixed = on(account_.core_->connectionFor(options), options);
    const std::string wanted = symbol ? std::string(this->symbol(*symbol, fixed).id()) : std::string();
    const auto snapshot = account_.openedOrders(fixed);
    std::vector<api::Position> found;
    for (const auto& position : snapshot.positions()) {
        if (!symbol || position.symbol_id() == wanted) found.push_back(position);
    }
    return found;
}

// ---------------------------------------------------------------- orders

api::Command TradeLockerService::order(const std::string& symbol, const std::string& side, const std::string& type, const Decimal& quantity,
                                 const std::optional<Decimal>& price, const std::optional<Decimal>& stopLoss, const std::optional<Decimal>& takeProfit,
                                 const TradeOptions& options) {
    if (side != "buy" && side != "sell") throw std::invalid_argument("side must be buy or sell");
    if (type != "market" && type != "limit" && type != "stop") throw std::invalid_argument("type must be market, limit or stop");
    if (quantity.sign() <= 0) throw std::invalid_argument("quantity must be more than zero");
    if (type == "market" && price) throw std::invalid_argument("a market order has no price");
    if (type != "market" && !price) throw std::invalid_argument("price is required for limit and stop orders");
    for (const auto* value : {&price, &stopLoss, &takeProfit}) {
        if (*value && (*value)->sign() <= 0) throw std::invalid_argument("prices must be more than zero");
    }
    if (symbol.empty()) throw std::invalid_argument("symbol is empty");
    CallOptions call(options.cancel);
    call.connectionId = options.connectionId;
    const std::string connectionId = account_.core_->connectionFor(call);  // for the lookup and for the trade
    call.connectionId = connectionId;
    api::PlaceOrderRequest request;
    request.set_client_request_id(requestId(options.clientRequestId));
    request.set_side(side);
    request.set_type(type);
    *request.mutable_quantity() = dec(quantity);
    if (price) *request.mutable_price() = dec(*price);
    if (stopLoss) *request.mutable_stop_loss() = dec(*stopLoss);
    if (takeProfit) *request.mutable_take_profit() = dec(*takeProfit);
    try {
        request.set_symbol_id(this->symbol(symbol, call).id());
    } catch (const ApiException& error) {  // nothing was sent
        throw ApiException(error.code(), error.message(), error.statusCode(), std::string(request.client_request_id()), connectionId);
    }
    return account_.orderSend(request, call);
}

// ---------------------------------------------------------------- waiting

/// Asks GetCommand again and again on one connection.
struct TradeLockerService::Wait {
    enum class End { Answered, NoRecord, Unreachable, Refused };
    End end = End::Unreachable;
    std::optional<api::Command> last;  // the newest answer
    std::optional<ApiException> error;

    Wait(TradeLockerAccount& account, const std::string& operation, const std::string& clientRequestId, const std::string& connectionId, bool resting, const WaitOptions& options) {
        const AccountCore& core = *account.core_;
        const auto until = Clock::now() + options.timeout;
        std::optional<Clock::time_point> missing;
        milliseconds pause = FIRST_POLL;
        for (;;) {
            if (core.closing.cancelled()) throw ApiException("CLIENT_CLOSED", "This account object is closed.", StatusCode::CANCELLED, clientRequestId, connectionId);
            if (options.cancel.cancelled()) throw ApiException("CANCELLED", "Waiting for the result was cancelled.", StatusCode::CANCELLED, clientRequestId, connectionId);
            CallOptions call(options.cancel);
            const auto left = std::chrono::duration_cast<milliseconds>(until - Clock::now());
            call.timeout = std::min({core.timeout(), LONGEST_QUESTION, std::max(left, FIRST_POLL)});
            api::GetCommandRequest request;
            request.set_operation(operation);
            request.set_client_request_id(clientRequestId);
            api::Command reply;
            const grpc::Status status = core.call(*core.trading, &api::TradingHelper::Stub::GetCommand, request, reply, connectionId, call);
            if (status.ok()) {
                last = reply;
                missing.reset();
                end = End::Answered;
                const auto& kind = reply.confirmed_order().type();
                const bool waitsAtBroker = resting || (operation == "OrderSend" && (kind == "limit" || kind == "stop"));
                if (isFinal(reply.state()) || (waitsAtBroker && reply.state() == api::SUBMITTED && !reply.order_id().empty())) return;
            } else if (core.closing.cancelled() || options.cancel.cancelled()) {
                continue;  // the top of the loop says which
            } else if (isNoRecord(status)) {
                error = errorOf(status, clientRequestId, connectionId);
                if (!last) end = End::NoRecord;
                if (!missing) missing = Clock::now();
                if (!last && Clock::now() - *missing >= NO_RECORD_WAIT) return;  // a late record had its chance
            } else if (askAgain(status)) {
                error = errorOf(status, clientRequestId, connectionId);
                if (!last) end = End::Unreachable;
            } else {
                error = errorOf(status, clientRequestId, connectionId);
                end = End::Refused;
                return;
            }
            if (Clock::now() + pause >= until) return;
            core.pause(pause, options.cancel);
            pause = std::min(pause * 2, LONGEST_POLL);
        }
    }
};

api::Command TradeLockerService::waitForResult(const api::Command& command, const WaitOptions& options) {
    if (command.operation().empty() || command.client_request_id().empty()) throw std::invalid_argument("the command has no operation or no request id");
    if (isFinal(command.state())) return command;
    const std::string operation(command.operation()), id(command.client_request_id());
    const auto sent = account_.core_->sentTrade(operation, id);
    const std::string connectionId = options.connectionId ? *options.connectionId : sent ? sent->connection : account_.id();
    const bool resting = sent && sent->resting;
    if (resting && command.state() == api::SUBMITTED && !command.order_id().empty()) return command;
    const Wait wait(account_, operation, id, connectionId, resting, options);
    if (wait.end == Wait::End::Refused) throw *wait.error;
    return wait.last ? *wait.last : command;  // the last state, whatever it is
}

api::Command TradeLockerService::waitForResult(const std::string& operation, const std::string& clientRequestId, const WaitOptions& options) {
    if (operation.empty() || clientRequestId.empty()) throw std::invalid_argument("the operation and the request id are required");
    const auto sent = account_.core_->sentTrade(operation, clientRequestId);
    const std::string connectionId = options.connectionId ? *options.connectionId : sent ? sent->connection : account_.id();
    const Wait wait(account_, operation, clientRequestId, connectionId, sent && sent->resting, options);
    if (wait.end == Wait::End::Refused || !wait.last) throw *wait.error;
    return *wait.last;
}

std::optional<api::Command> TradeLockerService::resolveOutcome(const TradeOutcomeUnknown& lost, const WaitOptions& options) {
    const auto sent = account_.core_->sentTrade(lost.operation(), lost.clientRequestId());
    const std::string connectionId = options.connectionId            ? *options.connectionId
                                     : !lost.connectionId().empty() ? lost.connectionId()
                                     : sent                         ? sent->connection
                                                                    : account_.id();
    const Wait wait(account_, lost.operation(), lost.clientRequestId(), connectionId, sent && sent->resting, options);
    switch (wait.end) {
        case Wait::End::Answered:
            return wait.last;
        case Wait::End::NoRecord:
            return std::nullopt;
        case Wait::End::Refused:
            throw *wait.error;
        case Wait::End::Unreachable:
            break;
    }
    throw lost;
}

std::optional<api::Command> TradeLockerService::resolveOutcome(const api::Command& command, const WaitOptions& options) {
    if (command.operation().empty() || command.client_request_id().empty()) throw std::invalid_argument("the command has no operation or no request id");
    if (isFinal(command.state())) return command;
    const std::string operation(command.operation()), id(command.client_request_id());
    const auto connectionId = options.connectionId ? options.connectionId : account_.connectionOf(operation, id);
    return resolveOutcome(TradeOutcomeUnknown(operation, id, StatusCode::UNKNOWN, "the state was " + std::string(api::CommandState_Name(command.state())), connectionId.value_or(account_.id())),
                          options);
}

}  // namespace tradelocker
}  // namespace metarpc
