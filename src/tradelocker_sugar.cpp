#include "metarpc/tradelocker_sugar.hpp"

#include "account_core.hpp"

#include <map>

namespace metarpc {
namespace tradelocker {

namespace {

constexpr int POSITION_TRIES = 6;
constexpr std::chrono::milliseconds POSITION_PAUSE{400};

CallOptions callOf(const TradeOptions& options) {
    CallOptions call(options.cancel);
    call.connectionId = options.connectionId;
    call.pinnedAccount = options.pinnedAccount;
    return call;
}

void needPosition(const std::string& positionId) {
    if (positionId.empty()) throw std::invalid_argument("positionId is empty");
}

/// The size of a position, or nothing when it cannot be read.
std::optional<Decimal> sizeOf(const api::Position& position) {
    try {
        return toDecimal(position.quantity());
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

/// The service will not change this answer any more.
bool isSettled(api::CommandState state) { return state == api::COMPLETED || state == api::REJECTED || state == api::EXPIRED_BEFORE_DISPATCH; }

/// True when a position is smaller than it was, or on the other side.
bool isLess(const api::Position& now, const api::Position& before) {
    if (now.side() != before.side()) return true;
    const auto size = sizeOf(now), earlier = sizeOf(before);
    if (!size || !earlier) return now.quantity().value() != before.quantity().value();
    const auto change = Decimal::difference(*size, *earlier);
    return !change || change->sign() < 0;
}

}  // namespace

TradeCommand TradeLockerSugar::market(const std::string& symbol, const char* side, const Decimal& units, const TradeOptions& options) {
    return service_.order(symbol, side, "market", units, std::nullopt, std::nullopt, std::nullopt, options);
}

TradeCommand TradeLockerSugar::buyMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return market(symbol, "buy", units, options); }

TradeCommand TradeLockerSugar::sellMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return market(symbol, "sell", units, options); }

MarketResult TradeLockerSugar::buyMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return marketAndWait(symbol, "buy", units, options); }

MarketResult TradeLockerSugar::sellMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return marketAndWait(symbol, "sell", units, options); }

MarketResult TradeLockerSugar::marketAndWait(const std::string& symbol, const char* side, const Decimal& units, TradeOptions options) {
    if (units.sign() <= 0) throw std::invalid_argument("quantity must be more than zero");
    const auto core = service_.account().core_;
    const CallOptions call = core->pin(callOf(options));  // for every step
    MarketResult result;
    result.connectionId = *call.connectionId;
    options.connectionId = call.connectionId;
    options.pinnedAccount = call.pinnedAccount;
    options.clientRequestId = requestId(options.clientRequestId);
    const std::string symbolId(service_.symbol(symbol, call).id());
    std::map<std::string, api::Position> before;
    const auto earlier = service_.account().openedOrders(call);
    for (const auto& position : earlier.positions()) before[std::string(position.id())] = position;

    // After the order was sent, whatever goes wrong leaves as TradeOutcomeUnknown with the request id.
    const auto stop = [&](const std::string& why) {
        throw MarketStopped(TradeOutcomeUnknown("OrderSend", options.clientRequestId, StatusCode::CANCELLED, why, result.connectionId), result);
    };
    const auto checkStop = [&] {
        if (core->closing.cancelled()) stop("the account object was closed");
        if (options.cancel.cancelled()) stop("stopped by the caller");
    };
    WaitOptions wait;
    wait.connectionId = result.connectionId;
    wait.cancel = options.cancel;
    try {
        result.command = market(symbol, side, units, options);  // a refusal leaves from here, as it is
    } catch (const TradeOutcomeUnknown& lost) {
        checkStop();
        std::optional<TradeCommand> found;
        try {
            found = service_.resolveOutcome(lost, wait);
        } catch (const std::exception&) {  // an error while asking must not look like a refusal of the order
            checkStop();
        }
        if (!found) throw lost;
        result.command = *found;
    }
    try {
        result.command = service_.waitForResult(result.command, wait);
    } catch (const WaitStopped& stopped) {
        if (stopped.last()) result.command = *stopped.last();
        stop(stopped.cause());
    } catch (const TradeOutcomeUnknown& unknown) {
        stop("the result could not be read (" + unknown.cause() + ")");
    } catch (const ApiException& error) {
        stop("the result could not be read (" + error.code() + ")");
    } catch (const std::exception& error) {
        stop(std::string("the result could not be read (") + error.what() + ")");
    }
    if (result.command.state() == api::REJECTED || result.command.state() == api::EXPIRED_BEFORE_DISPATCH) {
        result.note = "The order was not executed: " + std::string(api::CommandState_Name(result.command.state())) + " " + result.command.error_code();
        checkStop();
        return result;
    }
    // Only the position that the command names is the position of this order. Size, side and time prove nothing.
    const std::string own = !result.command.position_id().empty() ? std::string(result.command.position_id()) : std::string(result.command.message().confirmed_position().id());
    // A new position can take a moment to appear.
    for (int attempt = 1; attempt <= POSITION_TRIES; ++attempt) {
        if (attempt > 1) core->pause(POSITION_PAUSE, options.cancel);
        checkStop();
        std::map<std::string, api::Position> now;
        try {
            const auto snapshot = service_.account().openedOrders(call);
            for (const auto& position : snapshot.positions()) now[std::string(position.id())] = position;
        } catch (const ApiException& error) {
            checkStop();
            if (error.code() == "CONNECTION_CHANGED") stop("the connection was connected to another account");
            result.note = "The positions could not be read (" + error.code() + ").";
            continue;
        } catch (const std::exception& error) {
            stop(std::string("the positions could not be read (") + error.what() + ")");
        }
        result.candidates.clear();
        result.olderChanged.clear();
        for (const auto& one : now) {
            const auto old = before.find(one.first);
            const bool changed = old == before.end() || old->second.quantity().value() != one.second.quantity().value() || old->second.side() != one.second.side();
            if (changed && one.first != own && one.second.symbol_id() == symbolId) result.candidates.push_back(one.second);
        }
        for (const auto& old : before) {
            const auto found = now.find(old.first);
            if (old.second.symbol_id() == symbolId && (found == now.end() || isLess(found->second, old.second))) result.olderChanged.push_back(old.second);
        }
        const std::string older = result.olderChanged.empty() ? "" : " An older position of this symbol is gone, smaller or on the other side now, so it is not clear what this order did.";
        const auto found = own.empty() ? now.end() : now.find(own);
        if (found != now.end()) {
            const auto old = before.find(own);
            result.position = found->second;
            result.existedBefore = old != before.end();
            result.note.clear();
            auto size = sizeOf(found->second);
            if (size && result.existedBefore) {
                const auto earlierSize = sizeOf(old->second);
                if (earlierSize && old->second.side() == side) {
                    size = Decimal::difference(*size, *earlierSize);
                } else {
                    size.reset();
                }
            }
            // More than ordered, or nothing at all: then other trades are in these numbers.
            const auto rest = size ? Decimal::difference(units, *size) : std::nullopt;
            if (found->second.side() == side && size && size->sign() > 0 && rest && rest->sign() >= 0) result.filled = size;
            if (result.existedBefore) result.note = "This position was open before the order. It is not only from this order.";
            if (!result.filled) result.note += (result.note.empty() ? "" : " ") + std::string("It is not clear how many units this order filled.");
            if (!older.empty()) result.note += result.note.empty() ? older.substr(1) : older;
            checkStop();
            return result;
        }
        result.note = (own.empty() ? "The service named no position for this order, so it is not clear which position is its own." : "The position of this order was not found.") + older;
        if (own.empty() && !result.candidates.empty()) break;  // nothing can prove more
    }
    result.note += " A position may be open: check.";
    checkStop();
    return result;
}

TradeCommand TradeLockerSugar::buyLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                  const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "buy", "limit", units, price, stopLoss, takeProfit, options);
}

TradeCommand TradeLockerSugar::sellLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                   const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "sell", "limit", units, price, stopLoss, takeProfit, options);
}

TradeCommand TradeLockerSugar::buyStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                 const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "buy", "stop", units, price, stopLoss, takeProfit, options);
}

TradeCommand TradeLockerSugar::sellStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                  const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "sell", "stop", units, price, stopLoss, takeProfit, options);
}

TradeCommand TradeLockerSugar::protect(const std::string& positionId, const std::optional<Decimal>& stopLoss, const std::optional<Decimal>& takeProfit,
                                 const TradeOptions& options) {
    needPosition(positionId);
    if (!stopLoss && !takeProfit) throw std::invalid_argument("give a stop loss, a take profit or both");
    for (const auto* value : {&stopLoss, &takeProfit}) {
        if (*value && (*value)->sign() <= 0) throw std::invalid_argument("prices must be more than zero");
    }
    api::ModifyPositionRequest request;
    request.set_client_request_id(options.clientRequestId);
    request.set_position_id(positionId);
    if (stopLoss) *request.mutable_stop_loss()->mutable_value() = dec(*stopLoss);
    if (takeProfit) *request.mutable_take_profit()->mutable_value() = dec(*takeProfit);
    return service_.account().positionModify(request, callOf(options));
}

TradeCommand TradeLockerSugar::clearProtection(const std::string& positionId, bool stopLoss, bool takeProfit, const TradeOptions& options) {
    needPosition(positionId);
    if (!stopLoss && !takeProfit) throw std::invalid_argument("nothing to clear");
    api::ModifyPositionRequest request;
    request.set_client_request_id(options.clientRequestId);
    request.set_position_id(positionId);
    if (stopLoss) request.mutable_stop_loss()->set_clear(true);
    if (takeProfit) request.mutable_take_profit()->set_clear(true);
    return service_.account().positionModify(request, callOf(options));
}

TradeCommand TradeLockerSugar::close(const std::string& positionId, const Decimal& units, const TradeOptions& options) {
    needPosition(positionId);
    if (units.sign() <= 0) throw std::invalid_argument("units must be more than zero");
    return closeWith(positionId, dec(units), options);
}

TradeCommand TradeLockerSugar::close(const std::string& positionId, const TradeOptions& options) {
    needPosition(positionId);
    const CallOptions call = service_.account().core_->pin(callOf(options));  // for reading the position and for closing it
    TradeOptions fixed = options;
    fixed.connectionId = call.connectionId;
    fixed.pinnedAccount = call.pinnedAccount;
    fixed.clientRequestId = requestId(options.clientRequestId);
    std::optional<api::DecimalValue> size;
    try {
        const auto open = service_.positions(std::nullopt, call);
        for (const auto& position : open) {
            if (position.id() == positionId) size = position.quantity();
        }
        if (!size) throw ApiException("POSITION_NOT_FOUND", "POSITION_NOT_FOUND: " + positionId, StatusCode::NOT_FOUND);
        if (size->value().empty()) throw ApiException("POSITION_SIZE_UNKNOWN", "POSITION_SIZE_UNKNOWN: " + positionId, StatusCode::FAILED_PRECONDITION);
    } catch (const ApiException& error) {  // nothing was sent
        throw ApiException(error.code(), error.message(), error.statusCode(), fixed.clientRequestId, *fixed.connectionId);
    }
    return closeWith(positionId, *size, fixed);
}

TradeCommand TradeLockerSugar::closeWith(const std::string& positionId, const api::DecimalValue& quantity, const TradeOptions& options) {
    api::ClosePositionRequest request;
    request.set_client_request_id(options.clientRequestId);
    request.set_position_id(positionId);
    *request.mutable_quantity() = quantity;
    return service_.account().positionClose(request, callOf(options));
}

std::vector<CloseResult> TradeLockerSugar::closeAll(const std::optional<std::string>& symbol, const CallOptions& options) {
    const auto core = service_.account().core_;
    const CallOptions call = core->pin(options);  // for the list and for every close
    const auto open = service_.positions(symbol, call);
    std::vector<CloseResult> results;
    for (const auto& position : open) {
        CloseResult one;
        one.positionId = std::string(position.id());
        results.push_back(one);
    }
    std::vector<char> sent(results.size(), 0);
    const auto isStopped = [&] { return core->closing.cancelled() || options.cancel.cancelled(); };
    // A stop of the caller is never swallowed by a normal return. The error names a close that nobody knows the end of, when there is one.
    const auto checkStop = [&] {
        const bool closed = core->closing.cancelled();
        if (!closed && !options.cancel.cancelled()) return;
        const char* why = closed ? "the account object was closed" : "stopped by the caller";
        const CloseResult *last = nullptr, *notFinal = nullptr, *unknown = nullptr;
        for (std::size_t i = 0; i < results.size(); ++i) {
            if (!sent[i]) continue;
            last = &results[i];
            if (last->command && !isSettled(last->command->state())) notFinal = last;
            if (last->outcomeUnknown) unknown = last;
        }
        if (!last) throw ApiException(closed ? "CLIENT_CLOSED" : "CANCELLED", std::string(why) + ". Nothing was sent.", StatusCode::CANCELLED, {}, *call.connectionId);
        const CloseResult* named = unknown ? unknown : notFinal ? notFinal : last;
        throw CloseAllStopped(TradeOutcomeUnknown("PositionClose", named->clientRequestId, StatusCode::CANCELLED, why, *call.connectionId), results);
    };
    for (std::size_t i = 0; i < open.size(); ++i) {
        CloseResult& one = results[i];
        TradeOptions trade;
        trade.connectionId = call.connectionId;
        trade.pinnedAccount = call.pinnedAccount;
        trade.cancel = options.cancel;
        trade.clientRequestId = one.clientRequestId = newRequestId();
        one.attempted = true;
        try {
            one.command = closeWith(one.positionId, open[i].quantity(), trade);
            one.outcomeUnknown = one.command->state() == api::EXECUTION_UNKNOWN;
        } catch (const TradeOutcomeUnknown& lost) {
            one.error = lost;
            one.outcomeUnknown = true;
        } catch (const ApiException& error) {
            one.error = error;
        } catch (const std::invalid_argument& error) {  // the size of the position cannot be used; nothing was sent
            one.error = ApiException("POSITION_SIZE_UNKNOWN", error.what(), StatusCode::FAILED_PRECONDITION, one.clientRequestId, *call.connectionId);
        } catch (const std::exception& error) {  // something inside this program, before the close was sent: the earlier results must not be lost
            one.error = ApiException("INTERNAL", error.what(), StatusCode::INTERNAL, one.clientRequestId, *call.connectionId);
        }
        sent[i] = core->sentOn(*call.connectionId, "PositionClose", one.clientRequestId).has_value();
        if (!sent[i] && isStopped()) {  // the stop came before this close left
            one = CloseResult();
            one.positionId = std::string(open[i].id());
            break;
        }
        if (one.outcomeUnknown) break;
    }
    checkStop();
    return results;
}

}  // namespace tradelocker
}  // namespace metarpc
