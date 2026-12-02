#pragma once
// Top layer: one-line trading helpers. Quantities are UNITS, not lots. Every trading call is sent exactly once.

#include "metarpc/tradelocker_service.hpp"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace metarpc {
namespace tradelocker {

/// What became of a market order.
struct MarketResult {
    /// The last state of the order.
    api::Command command;
    /// The position it opened or changed, with its real size. Nothing: no position was found, see `note`.
    std::optional<api::Position> position;
    /// Why there is no position, in words. Unless the order was refused, a position may still be open: check.
    std::string note;
    /// The connection the order was sent on.
    std::string connectionId;
};

/// What became of one position in closeAll().
struct CloseResult {
    std::string positionId;
    /// Ask with this id. Empty when the close was not attempted.
    std::string clientRequestId;
    /// False: closeAll() stopped before this position, and nothing was sent for it.
    bool attempted = false;
    /// The answer. Its state can be REJECTED or EXECUTION_UNKNOWN.
    std::optional<api::Command> command;
    /// The error, when there is no answer.
    std::optional<ApiException> error;
    /// True when nobody knows whether the position was closed. Ask resolveOutcome, then check the positions.
    bool outcomeUnknown = false;
};

/// One-line trading helpers on top of TradeLockerService. What you pass to the constructor must live longer than this object.
class TradeLockerSugar {
public:
    explicit TradeLockerSugar(TradeLockerService& service) : service_(service) {}
    explicit TradeLockerSugar(TradeLockerAccount& account) : owned_(std::make_unique<TradeLockerService>(account)), service_(*owned_) {}

    /// The service below.
    TradeLockerService& service() const { return service_; }

    /// Buys at market. The answer can be SUBMITTED, without a position id: buyMarketAndWait() waits for the result.
    api::Command buyMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// Sells at market. See buyMarket().
    api::Command sellMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// Buys at market, waits for the result and finds the position. The order is sent once. A lost answer is asked about; when nobody knows what happened
    /// it throws TradeOutcomeUnknown. COMPLETED does not mean "fully filled": look at the size of the position.
    MarketResult buyMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// The same for a sale.
    MarketResult sellMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// Places a buy limit.
    api::Command buyLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                          const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});
    /// Places a sell limit.
    api::Command sellLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                           const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});
    /// Places a buy stop.
    api::Command buyStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                         const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});
    /// Places a sell stop.
    api::Command sellStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                          const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});

    /// Sets the stop loss and/or take profit of a position. A value left out is not changed.
    api::Command protect(const std::string& positionId, const std::optional<Decimal>& stopLoss, const std::optional<Decimal>& takeProfit = std::nullopt,
                         const TradeOptions& options = {});
    /// Removes the stop loss and/or take profit of a position.
    api::Command clearProtection(const std::string& positionId, bool stopLoss = true, bool takeProfit = true, const TradeOptions& options = {});
    /// A price here would mean "true". Use protect() to set a price.
    api::Command clearProtection(const std::string& positionId, const char* stopLoss, bool takeProfit = true, const TradeOptions& options = {}) = delete;
    /// Closes a position, or part of it. Without `units` it first reads the size of the position and then closes all of it.
    /// A position that is not open gives an ApiException with the code POSITION_NOT_FOUND, and nothing is sent.
    api::Command close(const std::string& positionId, const std::optional<Decimal>& units = std::nullopt, const TradeOptions& options = {});
    /// Closes every open position (of one symbol when given), one after another, and says for each one what happened. Once it has begun it does not throw.
    /// It stops after a close whose outcome is unknown; the positions after that are in the result with attempted = false.
    /// An answer is not the end: the state can be SUBMITTED. Wait for it, or read the positions again.
    std::vector<CloseResult> closeAll(const std::optional<std::string>& symbol = std::nullopt, const CallOptions& options = {});

private:
    api::Command market(const std::string& symbol, const char* side, const Decimal& units, const TradeOptions& options);
    MarketResult marketAndWait(const std::string& symbol, const char* side, const Decimal& units, TradeOptions options);
    api::Command closeWith(const std::string& positionId, const api::DecimalValue& quantity, const TradeOptions& options);
    std::unique_ptr<TradeLockerService> owned_;
    TradeLockerService& service_;
};

}  // namespace tradelocker
}  // namespace metarpc
