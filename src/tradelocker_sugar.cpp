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
    return call;
}

void needPosition(const std::string& positionId) {
    if (positionId.empty()) throw std::invalid_argument("positionId is empty");
}

}  // namespace

api::Command TradeLockerSugar::market(const std::string& symbol, const char* side, const Decimal& units, const TradeOptions& options) {
    return service_.order(symbol, side, "market", units, std::nullopt, std::nullopt, std::nullopt, options);
}

api::Command TradeLockerSugar::buyMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return market(symbol, "buy", units, options); }

api::Command TradeLockerSugar::sellMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return market(symbol, "sell", units, options); }

MarketResult TradeLockerSugar::buyMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return marketAndWait(symbol, "buy", units, options); }

MarketResult TradeLockerSugar::sellMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options) { return marketAndWait(symbol, "sell", units, options); }

MarketResult TradeLockerSugar::marketAndWait(const std::string& symbol, const char* side, const Decimal& units, TradeOptions options) {
    MarketResult result;
    result.connectionId = service_.account().core_->connectionFor(callOf(options));
    options.connectionId = result.connectionId;  // for every step
    options.clientRequestId = requestId(options.clientRequestId);
    const CallOptions call = callOf(options);
    if (units.sign() <= 0) throw std::invalid_argument("quantity must be more than zero");
    const std::string symbolId(service_.symbol(symbol, call).id());
    std::map<std::string, std::string> before;
    const auto earlier = service_.account().openedOrders(call);
    for (const auto& position : earlier.positions()) before[std::string(position.id())] = std::string(position.quantity().value());

    WaitOptions wait;
    wait.connectionId = result.connectionId;
    wait.cancel = options.cancel;
    try {
        result.command = market(symbol, side, units, options);
        result.command = service_.waitForResult(result.command, wait);
    } catch (const TradeOutcomeUnknown& lost) {
        // An error while asking must not look like a refusal of the order: then the outcome is still unknown.
        std::optional<api::Command> found;
        try {
            found = service_.resolveOutcome(lost, wait);
        } catch (const ApiException&) {
        }
        if (!found) throw lost;
        result.command = *found;
    } catch (const ApiException& error) {
        if (result.command.ByteSizeLong() == 0) throw;  // the order was refused, or never sent
        result.note = "The result could not be read (" + error.code() + "). A position may be open: check.";
        return result;
    }
    if (result.command.state() == api::REJECTED || result.command.state() == api::EXPIRED_BEFORE_DISPATCH) {
        result.note = "The order was not executed: " + std::string(api::CommandState_Name(result.command.state())) + " " + std::string(result.command.error_code());
        return result;
    }
    // A new position can take a moment to appear.
    for (int attempt = 1; attempt <= POSITION_TRIES; ++attempt) {
        if (attempt > 1 && service_.account().core_->pause(POSITION_PAUSE, options.cancel)) break;
        std::vector<api::Position> found;
        try {
            const auto now = service_.account().openedOrders(call);
            for (const auto& position : now.positions()) {
                const auto old = before.find(std::string(position.id()));
                const bool fits = !result.command.position_id().empty()
                                      ? position.id() == result.command.position_id()
                                      : position.symbol_id() == symbolId && position.side() == side && (old == before.end() || old->second != position.quantity().value());
                if (fits) found.push_back(position);
            }
            result.note = "No position was found for this order.";
        } catch (const ApiException& error) {
            result.note = "The positions could not be read (" + error.code() + ").";
            continue;
        }
        if (found.size() == 1) {
            result.position = found[0];
            result.note.clear();
            return result;
        }
        if (found.size() > 1) {
            result.note = "Several positions changed at the same time, so it is not clear which one belongs to this order.";
            break;
        }
    }
    result.note += " A position may be open: check.";
    return result;
}

api::Command TradeLockerSugar::buyLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                  const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "buy", "limit", units, price, stopLoss, takeProfit, options);
}

api::Command TradeLockerSugar::sellLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                   const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "sell", "limit", units, price, stopLoss, takeProfit, options);
}

api::Command TradeLockerSugar::buyStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                 const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "buy", "stop", units, price, stopLoss, takeProfit, options);
}

api::Command TradeLockerSugar::sellStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss,
                                  const std::optional<Decimal>& takeProfit, const TradeOptions& options) {
    return service_.order(symbol, "sell", "stop", units, price, stopLoss, takeProfit, options);
}

api::Command TradeLockerSugar::protect(const std::string& positionId, const std::optional<Decimal>& stopLoss, const std::optional<Decimal>& takeProfit,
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

api::Command TradeLockerSugar::clearProtection(const std::string& positionId, bool stopLoss, bool takeProfit, const TradeOptions& options) {
    needPosition(positionId);
    if (!stopLoss && !takeProfit) throw std::invalid_argument("nothing to clear");
    api::ModifyPositionRequest request;
    request.set_client_request_id(options.clientRequestId);
    request.set_position_id(positionId);
    if (stopLoss) request.mutable_stop_loss()->set_clear(true);
    if (takeProfit) request.mutable_take_profit()->set_clear(true);
    return service_.account().positionModify(request, callOf(options));
}

api::Command TradeLockerSugar::close(const std::string& positionId, const std::optional<Decimal>& units, const TradeOptions& options) {
    needPosition(positionId);
    if (units && units->sign() <= 0) throw std::invalid_argument("units must be more than zero");
    TradeOptions fixed = options;
    fixed.connectionId = service_.account().core_->connectionFor(callOf(options));  // for reading the position and for closing it
    fixed.clientRequestId = requestId(options.clientRequestId);
    if (units) return closeWith(positionId, dec(*units), fixed);
    try {
        const auto open = service_.positions(std::nullopt, callOf(fixed));
        for (const auto& position : open) {
            if (position.id() != positionId) continue;
            if (position.quantity().value().empty()) throw ApiException("POSITION_SIZE_UNKNOWN", "POSITION_SIZE_UNKNOWN: " + positionId, StatusCode::FAILED_PRECONDITION);
            return closeWith(positionId, position.quantity(), fixed);
        }
        throw ApiException("POSITION_NOT_FOUND", "POSITION_NOT_FOUND: " + positionId, StatusCode::NOT_FOUND);
    } catch (const TradeOutcomeUnknown&) {
        throw;
    } catch (const ApiException& error) {
        throw ApiException(error.code(), error.message(), error.statusCode(), fixed.clientRequestId, *fixed.connectionId);
    }
}

api::Command TradeLockerSugar::closeWith(const std::string& positionId, const api::DecimalValue& quantity, const TradeOptions& options) {
    api::ClosePositionRequest request;
    request.set_client_request_id(options.clientRequestId);
    request.set_position_id(positionId);
    *request.mutable_quantity() = quantity;
    return service_.account().positionClose(request, callOf(options));
}

std::vector<CloseResult> TradeLockerSugar::closeAll(const std::optional<std::string>& symbol, const CallOptions& options) {
    CallOptions call = options;
    call.connectionId = service_.account().core_->connectionFor(options);  // for the list and for every close
    const auto open = service_.positions(symbol, call);
    std::vector<CloseResult> results;
    for (const auto& position : open) {
        CloseResult one;
        one.positionId = std::string(position.id());
        results.push_back(one);
    }
    for (std::size_t i = 0; i < open.size(); ++i) {
        CloseResult& one = results[i];
        if (options.cancel.cancelled()) break;
        TradeOptions trade;
        trade.connectionId = call.connectionId;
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
        }
        if (one.outcomeUnknown) break;
    }
    return results;
}

}  // namespace tradelocker
}  // namespace metarpc
