#pragma once
// Top layer: one-line trading helpers. Quantities are UNITS, not lots. Every trading call is sent exactly once.

#include "metarpc/tradelocker_service.hpp"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace metarpc {
namespace tradelocker {

/// What became of a market order.
struct MarketResult {
    /// The last state of the order.
    TradeCommand command;
    /// The position of this order, with its real size: the one the service names in the command. Nothing: the service named none, or it is not there. See `note`.
    /// A position is never guessed from its size or its time: another trade can open the same one at the same moment.
    std::optional<api::Position> position;
    /// True when the position was there before the order (the account adds orders of one symbol together). Then it is not only yours to close or protect.
    bool existedBefore = false;
    /// The units this order filled, never more than you ordered. Nothing: cannot tell.
    std::optional<Decimal> filled;
    /// Other positions of the symbol that are new or different now. One of them may belong to this order, or to somebody else's. Look, but do not close them blindly.
    std::vector<api::Position> candidates;
    /// Positions of the symbol that were there before the order and are gone, smaller or on the other side now, as they were before.
    std::vector<api::Position> olderChanged;
    /// What is not clear, in words. Unless the order was refused, a position may be open: check.
    std::string note;
    /// The connection the order was sent on. Keep it private.
    std::string connectionId;
};

/// The order was sent, and then the helper was stopped (cancelled, the account was closed) or could not find out what happened.
/// clientRequestId() and result() say what is known so far. Nothing was sent again.
class MarketStopped : public TradeOutcomeUnknown {
public:
    MarketStopped(const TradeOutcomeUnknown& why, MarketResult result) : TradeOutcomeUnknown(why), result_(std::make_shared<const MarketResult>(std::move(result))) {}
    const MarketResult& result() const { return *result_; }

private:
    std::shared_ptr<const MarketResult> result_;
};

/// What became of one position in closeAll().
struct CloseResult {
    std::string positionId;
    /// Ask with this id. Empty when the close was not attempted.
    std::string clientRequestId;
    /// False: closeAll() stopped before this position, and nothing was sent for it.
    bool attempted = false;
    /// The answer. Its state can be REJECTED or EXECUTION_UNKNOWN.
    std::optional<TradeCommand> command;
    /// The error, when there is no answer.
    std::optional<ApiException> error;
    /// True when nobody knows whether the position was closed. Ask resolveOutcome, then check the positions.
    bool outcomeUnknown = false;
};

/// closeAll() was stopped by the caller after it had sent something. results() holds everything it did.
/// clientRequestId() names a close that nobody knows the end of (lost, EXECUTION_UNKNOWN, or not final yet) when there is one, else the last close that was sent.
class CloseAllStopped : public TradeOutcomeUnknown {
public:
    CloseAllStopped(const TradeOutcomeUnknown& why, std::vector<CloseResult> results)
        : TradeOutcomeUnknown(why), results_(std::make_shared<const std::vector<CloseResult>>(std::move(results))) {}
    const std::vector<CloseResult>& results() const { return *results_; }

private:
    std::shared_ptr<const std::vector<CloseResult>> results_;
};

/// One-line trading helpers on top of TradeLockerService. What you pass to the constructor must live longer than this object.
class TradeLockerSugar {
public:
    explicit TradeLockerSugar(TradeLockerService& service) : service_(service) {}
    explicit TradeLockerSugar(TradeLockerAccount& account) : owned_(std::make_unique<TradeLockerService>(account)), service_(*owned_) {}

    /// The service below.
    TradeLockerService& service() const { return service_; }

    /// Buys at market. The answer can be SUBMITTED, without a position id: buyMarketAndWait() waits for the result.
    TradeCommand buyMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// Sells at market. See buyMarket().
    TradeCommand sellMarket(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// Buys at market, waits for the result and reads the position the service names. The order is sent once. A lost answer is asked about; when nobody knows what happened it
    /// throws TradeOutcomeUnknown. COMPLETED does not mean "fully filled": look at `filled` and at the size of the position.
    /// When you stop it after the order was sent it throws MarketStopped, which holds what is known.
    MarketResult buyMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// The same for a sale.
    MarketResult sellMarketAndWait(const std::string& symbol, const Decimal& units, const TradeOptions& options = {});
    /// Places a buy limit.
    TradeCommand buyLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                          const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});
    /// Places a sell limit.
    TradeCommand sellLimit(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                           const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});
    /// Places a buy stop.
    TradeCommand buyStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                         const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});
    /// Places a sell stop.
    TradeCommand sellStop(const std::string& symbol, const Decimal& units, const Decimal& price, const std::optional<Decimal>& stopLoss = std::nullopt,
                          const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});

    /// Sets the stop loss and/or take profit of a whole position. A value left out is not changed.
    TradeCommand protect(const std::string& positionId, const std::optional<Decimal>& stopLoss, const std::optional<Decimal>& takeProfit = std::nullopt,
                         const TradeOptions& options = {});
    /// Removes the stop loss and/or take profit of a position.
    TradeCommand clearProtection(const std::string& positionId, bool stopLoss = true, bool takeProfit = true, const TradeOptions& options = {});
    /// A price here would mean "true". Use protect() to set a price.
    TradeCommand clearProtection(const std::string& positionId, const char* stopLoss, bool takeProfit = true, const TradeOptions& options = {}) = delete;
    /// Closes this many units of a position.
    /// Units that may be unknown (such as MarketResult::filled) must be checked first, else this does not compile: "not known" must never mean "everything".
    TradeCommand close(const std::string& positionId, const Decimal& units, const TradeOptions& options = {});
    /// Reads the size of the position and closes ALL of it, also units that were there before your order.
    /// A position that is not open gives an ApiException with the code POSITION_NOT_FOUND, and nothing is sent.
    TradeCommand close(const std::string& positionId, const TradeOptions& options = {});
    /// Closes every open position (of one symbol when given), one after another, and says for each one what happened.
    /// It goes on after a refusal. It stops after a close whose outcome is unknown; the positions after that are in the result with attempted = false.
    /// An answer is not the end: the state can be SUBMITTED. Wait for it, or read the positions again.
    /// When you stop it after it has sent something it throws CloseAllStopped, which holds every result.
    std::vector<CloseResult> closeAll(const std::optional<std::string>& symbol = std::nullopt, const CallOptions& options = {});

private:
    TradeCommand market(const std::string& symbol, const char* side, const Decimal& units, const TradeOptions& options);
    MarketResult marketAndWait(const std::string& symbol, const char* side, const Decimal& units, TradeOptions options);
    TradeCommand closeWith(const std::string& positionId, const api::DecimalValue& quantity, const TradeOptions& options);
    std::unique_ptr<TradeLockerService> owned_;
    TradeLockerService& service_;
};

}  // namespace tradelocker
}  // namespace metarpc
