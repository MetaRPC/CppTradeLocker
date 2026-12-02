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

bool isFinal(api::CommandState state) { return state == api::COMPLETED || state == api::REJECTED || state == api::EXPIRED_BEFORE_DISPATCH; }

/// Worth asking again: the service is briefly away or busy, or the network made the status up. Only a refusal the service really sent ends the questions.
bool askAgain(const grpc::Status& status) {
    const std::string reason = reasonOf(status.error_message());
    return reason == "RATE_LIMITED" || reason == "AUTHORITY_BUSY" || (!isRefusal(status) && (reason.empty() || status.error_code() == grpc::StatusCode::UNAVAILABLE ||
                                                                                          status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED));
}

bool isNoRecord(const grpc::Status& status) {
    return status.error_code() == grpc::StatusCode::NOT_FOUND && status.error_message().compare(0, 17, "Command not found") == 0;
}

void needCommand(const api::Command& command) {
    if (command.operation().empty() || command.client_request_id().empty()) throw std::invalid_argument("the command has no operation or no request id");
}

}  // namespace

// ---------------------------------------------------------------- values

std::optional<Decimal> TradeLockerService::balance(const CallOptions& options) { return toDecimal(account_.accountSummary(options).balance()); }

std::optional<Decimal> TradeLockerService::equity(const CallOptions& options) { return toDecimal(account_.accountSummary(options).equity()); }

// ---------------------------------------------------------------- symbols

/// The kept list, when it still belongs to what the connection id stands for now.
std::shared_ptr<const std::vector<api::Instrument>> TradeLockerService::keptSymbols(const std::string& connectionId) {
    const std::uint64_t opened = account_.core_->identityOf(connectionId).opened;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto kept = symbols_.find(connectionId);
    return kept != symbols_.end() && kept->second.opened == opened ? kept->second.list : nullptr;
}

std::shared_ptr<const std::vector<api::Instrument>> TradeLockerService::readSymbols(const CallOptions& pinned) {
    const std::uint64_t opened = account_.core_->identityOf(*pinned.connectionId).opened;  // asked first: a list read across a Connect is not kept as a new one
    const auto reply = account_.symbols(pinned);
    auto list = std::make_shared<const std::vector<api::Instrument>>(reply.instruments().begin(), reply.instruments().end());
    std::lock_guard<std::mutex> lock(mutex_);
    if (list->empty()) {
        symbols_.erase(*pinned.connectionId);  // an empty list is never kept
    } else {
        if (symbols_.size() >= KEPT_SYMBOL_LISTS && symbols_.count(*pinned.connectionId) == 0) symbols_.clear();
        symbols_[*pinned.connectionId] = KeptSymbols{opened, list};
    }
    return list;
}

/// Looks in the kept list first, and in a fresh one when that does not hold the symbol.
template <class Find>
api::Instrument TradeLockerService::findSymbol(const std::string& what, const CallOptions& options, Find find) {
    const CallOptions pinned = account_.core_->pin(options);
    if (what.empty()) throw std::invalid_argument("symbol is empty");
    const auto kept = keptSymbols(*pinned.connectionId);
    for (const bool fresh : {false, true}) {
        if (!fresh && !kept) continue;
        const auto list = fresh ? readSymbols(pinned) : kept;
        account_.core_->requireSameAccount(pinned);  // the list must be the one of the account this operation started on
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
    const CallOptions pinned = account_.core_->pin(options);
    const auto q = account_.quote(std::string(this->symbol(symbol, pinned).id()), pinned);
    return BidAsk{toDecimal(q.bid()), toDecimal(q.ask())};
}

std::vector<api::Position> TradeLockerService::positions(const std::optional<std::string>& symbol, const CallOptions& options) {
    const CallOptions pinned = account_.core_->pin(options);
    const std::string wanted = symbol ? std::string(this->symbol(*symbol, pinned).id()) : std::string();
    const auto snapshot = account_.openedOrders(pinned);
    std::vector<api::Position> found;
    for (const auto& position : snapshot.positions()) {
        if (!symbol || position.symbol_id() == wanted) found.push_back(position);
    }
    return found;
}

// ---------------------------------------------------------------- orders

TradeCommand TradeLockerService::order(const std::string& symbol, const std::string& side, const std::string& type, const Decimal& quantity,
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
    call.pinnedAccount = options.pinnedAccount;
    call = account_.core_->pin(call);  // for the lookup and for the trade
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
        throw ApiException(error.code(), error.message(), error.statusCode(), std::string(request.client_request_id()), *call.connectionId);
    }
    return account_.orderSend(request, call);
}

// ---------------------------------------------------------------- waiting

/// Asks GetCommand again and again on one connection. A stop of the caller leaves as WaitStopped.
struct TradeLockerService::Wait {
    enum class End { Answered, NoRecord, Unreachable, Refused };
    End end = End::Unreachable;
    std::optional<TradeCommand> last;  // the newest answer
    std::optional<ApiException> error;

    /// The question was refused or not answered, not the order: the outcome of the order is unknown.
    TradeOutcomeUnknown unknown(const std::string& operation, const std::string& clientRequestId, const std::string& connectionId) const {
        return TradeOutcomeUnknown(operation, clientRequestId, error ? error->statusCode() : StatusCode::UNKNOWN,
                                   error ? error->code() + (error->message().empty() ? "" : ": " + error->message()) : std::string(), connectionId);
    }

    Wait(TradeLockerAccount& account, const std::string& operation, const std::string& clientRequestId, const std::string& connectionId, const std::optional<TradeCommand>& known,
         const WaitOptions& options) {
        needTime(options.timeout, "the timeout of the wait");
        needSendable(connectionId);
        const auto core = account.core_;
        const auto sent = core->sentOn(connectionId, operation, clientRequestId);
        const bool resting = sent && sent->resting;
        const auto enough = [&](const api::Command& command) {
            const auto& kind = command.confirmed_order().type();
            const bool waitsAtBroker = resting || (operation == "OrderSend" && (kind == "limit" || kind == "stop"));
            return isFinal(command.state()) || (waitsAtBroker && command.state() == api::SUBMITTED && !command.order_id().empty());
        };
        const auto stopped = [&](const char* why) {
            throw WaitStopped(TradeOutcomeUnknown(operation, clientRequestId, StatusCode::CANCELLED, why, connectionId), last ? last : known);
        };
        const auto checkStop = [&] {
            if (core->closing.cancelled()) stopped("the account object was closed");
            if (options.cancel.cancelled()) stopped("stopped by the caller");
        };
        const auto until = Clock::now() + options.timeout;
        std::optional<Clock::time_point> missing;
        milliseconds pause = FIRST_POLL;
        checkStop();
        if (known && enough(*known)) {
            last = known;
            end = End::Answered;
            return;
        }
        for (;;) {
            CallOptions call(options.cancel);
            const auto left = std::chrono::duration_cast<milliseconds>(until - Clock::now());
            call.timeout = std::min({core->timeout(), LONGEST_QUESTION, std::max(left, FIRST_POLL)});
            api::GetCommandRequest request;
            request.set_operation(operation);
            request.set_client_request_id(clientRequestId);
            api::Command reply;
            const grpc::Status status = core->call(*core->trading, &api::TradingHelper::Stub::GetCommand, request, reply, connectionId, call);
            if (status.ok()) {
                last = TradeCommand(reply, connectionId);
                missing.reset();
                end = End::Answered;
                checkStop();  // also when the answer is final: a stop is never swallowed by a normal return
                if (enough(reply)) return;
            } else {
                checkStop();
                error = errorOf(status, clientRequestId, connectionId);
                if (isNoRecord(status)) {
                    if (!last) end = End::NoRecord;
                    if (!missing) missing = Clock::now();
                    if (!last && Clock::now() - *missing >= NO_RECORD_WAIT) return;  // a late record had its chance
                } else if (askAgain(status)) {
                    if (!last) end = End::Unreachable;
                } else {
                    end = End::Refused;
                    return;
                }
            }
            if (Clock::now() + pause >= until) return;
            core->pause(pause, options.cancel);
            checkStop();
            pause = std::min(pause * 2, LONGEST_POLL);
        }
    }
};

TradeCommand TradeLockerService::waitOn(const std::string& connectionId, const api::Command& command, const WaitOptions& options) {
    const std::string id = canonicalId(connectionId);
    const TradeCommand known(command, id);
    const Wait wait(account_, known.operation(), known.client_request_id(), id, known, options);
    if (wait.end == Wait::End::Refused) throw wait.unknown(known.operation(), known.client_request_id(), id);
    return wait.last ? *wait.last : known;  // the last state, whatever it is
}

TradeCommand TradeLockerService::waitForResult(const TradeCommand& command, const WaitOptions& options) {
    needCommand(command);
    return waitOn(options.connectionId.value_or(command.connectionId()), command, options);
}

TradeCommand TradeLockerService::waitForResult(const api::Command& command, const WaitOptions& options) {
    needCommand(command);
    const auto sent = options.connectionId ? options.connectionId : account_.connectionOf(std::string(command.operation()), std::string(command.client_request_id()));
    return waitOn(sent.value_or(account_.id()), command, options);
}

TradeCommand TradeLockerService::waitForResult(const std::string& operation, const std::string& clientRequestId, const WaitOptions& options) {
    if (operation.empty() || clientRequestId.empty()) throw std::invalid_argument("the operation and the request id are required");
    const auto sent = options.connectionId ? options.connectionId : account_.connectionOf(operation, clientRequestId);
    const std::string connectionId = canonicalId(sent.value_or(account_.id()));
    const Wait wait(account_, operation, clientRequestId, connectionId, std::nullopt, options);
    if (wait.end == Wait::End::Refused || !wait.last) throw wait.unknown(operation, clientRequestId, connectionId);
    return *wait.last;
}

std::optional<TradeCommand> TradeLockerService::resolveOutcome(const TradeOutcomeUnknown& lost, const WaitOptions& options) {
    std::optional<std::string> connectionId = options.connectionId;
    if (!connectionId && !lost.connectionId().empty()) connectionId = lost.connectionId();
    if (!connectionId) connectionId = account_.connectionOf(lost.operation(), lost.clientRequestId());
    const std::string id = canonicalId(connectionId.value_or(account_.id()));
    const Wait wait(account_, lost.operation(), lost.clientRequestId(), id, std::nullopt, options);
    switch (wait.end) {
        case Wait::End::Answered:
            return wait.last;
        case Wait::End::NoRecord:
            return std::nullopt;
        case Wait::End::Refused:
            throw wait.unknown(lost.operation(), lost.clientRequestId(), id);
        case Wait::End::Unreachable:
            break;
    }
    throw lost;
}

std::optional<TradeCommand> TradeLockerService::resolveOutcome(const TradeCommand& command, const WaitOptions& options) {
    needCommand(command);
    const std::string connectionId = canonicalId(options.connectionId.value_or(command.connectionId()));
    if (isFinal(command.state())) return TradeCommand(command.message(), connectionId);
    WaitOptions on = options;
    on.connectionId = connectionId;
    return resolveOutcome(TradeOutcomeUnknown(command.operation(), command.client_request_id(), StatusCode::UNKNOWN,
                                              "the state was " + std::string(api::CommandState_Name(command.state())), connectionId), on);
}

std::optional<TradeCommand> TradeLockerService::resolveOutcome(const api::Command& command, const WaitOptions& options) {
    needCommand(command);
    const auto sent = options.connectionId ? options.connectionId : account_.connectionOf(std::string(command.operation()), std::string(command.client_request_id()));
    return resolveOutcome(TradeCommand(command, sent.value_or(account_.id())), options);
}

}  // namespace tradelocker
}  // namespace metarpc
