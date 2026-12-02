#pragma once
// Middle layer: decimals, symbol names, and waiting for the result of a trade.

#include "metarpc/tradelocker_account.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace metarpc {
namespace tradelocker {

/// Two prices. An empty one is not available.
struct BidAsk {
    std::optional<Decimal> bid;
    std::optional<Decimal> ask;
};

/// What you may add to a trade. Every field may stay as it is.
struct TradeOptions {
    /// 8 to 100 of A-Z a-z 0-9 _ -. Empty: one is made.
    std::string clientRequestId;
    /// The connection to trade on. Nothing: the current one when the operation starts.
    std::optional<std::string> connectionId;
    /// Stops waiting for the answer. The trade may still happen, so this gives TradeOutcomeUnknown.
    CancellationToken cancel;
};

/// How to wait for the result of a trade.
struct WaitOptions {
    std::chrono::milliseconds timeout{45000};
    /// The connection the trade was sent on. Nothing: the account remembers it.
    std::optional<std::string> connectionId;
    CancellationToken cancel;
};

/// Plain values on top of TradeLockerAccount. The account must live longer than the service.
///
/// Every operation stays on the connection it started on, also when another thread connects another account meanwhile.
class TradeLockerService {
public:
    explicit TradeLockerService(TradeLockerAccount& account) : account_(account) {}

    /// The low-level account.
    TradeLockerAccount& account() const { return account_; }

    /// Account balance, or nothing when not available.
    std::optional<Decimal> balance(const CallOptions& options = {});
    /// Account equity, or nothing when not available.
    std::optional<Decimal> equity(const CallOptions& options = {});

    /// Finds an instrument by name (for example EURUSD) or id. First the exact name, then a name that differs only in upper and lower case, then the id.
    /// When several names fit it throws SYMBOL_AMBIGUOUS. The list is kept per connection, and read once more when a symbol is not found.
    api::Instrument symbol(const std::string& nameOrId, const CallOptions& options = {});
    /// Finds an instrument by its id only.
    api::Instrument symbolById(const std::string& id, const CallOptions& options = {});
    /// Bid and ask of a symbol.
    BidAsk quote(const std::string& symbol, const CallOptions& options = {});
    /// Open positions, all or of one symbol.
    std::vector<api::Position> positions(const std::optional<std::string>& symbol = std::nullopt, const CallOptions& options = {});

    /// Places an order. Sent exactly once.
    /// `side` is buy or sell, `type` is market, limit or stop, `quantity` is in UNITS. Limit and stop orders need a price, market orders have none.
    api::Command order(const std::string& symbol, const std::string& side, const std::string& type, const Decimal& quantity,
                       const std::optional<Decimal>& price = std::nullopt, const std::optional<Decimal>& stopLoss = std::nullopt,
                       const std::optional<Decimal>& takeProfit = std::nullopt, const TradeOptions& options = {});

    /// Waits until a command has its final state: COMPLETED, REJECTED or EXPIRED_BEFORE_DISPATCH. It only reads; it never sends a trade.
    /// It asks on the connection the trade was sent on and goes on when the service is briefly unavailable.
    ///
    /// When the time is over it returns the last command it saw, for example SUBMITTED or EXECUTION_UNKNOWN. That is neither success nor failure: check the
    /// positions and orders. A limit or stop order stays SUBMITTED while it waits at the broker, so for one the wait ends as soon as its order id is known.
    /// COMPLETED means "processing finished", not "fully filled": read the real size from the position.
    api::Command waitForResult(const api::Command& command, const WaitOptions& options = {});
    /// The same for an operation and a request id you kept. Throws when the service has no record or could not be asked in time.
    api::Command waitForResult(const std::string& operation, const std::string& clientRequestId, const WaitOptions& options = {});

    /// Asks what became of a trade whose answer was lost. It waits like waitForResult and never sends the trade again.
    ///
    /// Nothing means the service has no record of it on the connection it was sent on. That alone does not prove that nothing happened: check the positions.
    /// When the service cannot be reached in time it throws `lost` again. The state may still be EXECUTION_UNKNOWN, which is neither success nor failure.
    std::optional<api::Command> resolveOutcome(const TradeOutcomeUnknown& lost, const WaitOptions& options = {});
    /// The same for a command, for example one with the state EXECUTION_UNKNOWN.
    std::optional<api::Command> resolveOutcome(const api::Command& command, const WaitOptions& options = {});

private:
    friend class TradeLockerSugar;
    struct Wait;
    using SymbolList = std::shared_ptr<const std::vector<api::Instrument>>;
    SymbolList symbolList(const std::string& connectionId, bool again, const CallOptions& options);
    template <class Find>
    api::Instrument findSymbol(const std::string& what, const CallOptions& options, Find find);

    TradeLockerAccount& account_;
    std::mutex mutex_;
    std::map<std::string, SymbolList> symbols_;  // per connection id: symbol ids of one account mean nothing on another
};

}  // namespace tradelocker
}  // namespace metarpc
