#pragma once
// Low layer: one method per call of the MetaRPC TradeLocker API.

#include "metarpc/tradelocker_common.hpp"

#include "tradelocker.pb.h"

#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace grpc {
class Channel;
class ChannelArguments;
}  // namespace grpc

namespace metarpc {
namespace tradelocker {

/// The messages of the API, generated from proto/tradelocker.proto.
namespace api = ::tradelocker_api::v1;

struct AccountCore;

/// The message for a decimal.
api::DecimalValue dec(const Decimal& value);
/// The decimal of a reply, or nothing when the provider did not send it. Nothing never means zero.
std::optional<Decimal> toDecimal(const api::DecimalValue& value);

/// The answer to a trading call. It knows the connection the trade was sent on.
class TradeCommand {
public:
    TradeCommand() = default;
    TradeCommand(api::Command message, std::string connectionId) : message_(std::move(message)), connectionId_(std::move(connectionId)) {}

    /// The raw message.
    const api::Command& message() const { return message_; }
    operator const api::Command&() const { return message_; }
    /// The connection the trade was sent on. Keep it private.
    const std::string& connectionId() const { return connectionId_; }

    api::CommandState state() const { return message_.state(); }
    std::string operation() const { return std::string(message_.operation()); }
    std::string client_request_id() const { return std::string(message_.client_request_id()); }
    std::string order_id() const { return std::string(message_.order_id()); }
    /// Often empty in the first answer. Wait for the result before you use it.
    std::string position_id() const { return std::string(message_.position_id()); }
    std::string error_code() const { return std::string(message_.error_code()); }
    std::string correlation_id() const { return std::string(message_.correlation_id()); }
    bool has_confirmed_position() const { return message_.has_confirmed_position(); }
    const api::Position& confirmed_position() const { return message_.confirmed_position(); }
    bool has_confirmed_order() const { return message_.has_confirmed_order(); }
    const api::Order& confirmed_order() const { return message_.confirmed_order(); }

private:
    api::Command message_;
    std::string connectionId_;
};

/// Why a stream subscribes again.
struct StreamReconnect {
    std::string stream;  ///< OnQuotes, OnTrade or OnAccount
    /// The error. STREAM_ENDED: the service ended the stream normally. STREAM_SILENT: no event for too long, so the link was taken for dead.
    ApiException reason;
    std::chrono::milliseconds wait;  ///< how long the stream waits first
};

/// What a stream calls. Both handlers run on one thread of the stream, never on yours and never at the same time.
/// A slow handler does not get old news: while it runs, only the newest is kept (OnQuotes: the newest price of each symbol; OnTrade and OnAccount: the newest
/// list). So events can be left out. timestamp_ms of the event says how old it is.
struct StreamHandlers {
    /// Every event. Required. An exception thrown here ends the stream; Stream::wait() throws it again.
    std::function<void(const api::StreamEvent&)> onEvent;
    /// Optional. Called before the stream subscribes again. Event sequence numbers then start again. An exception thrown here is ignored.
    std::function<void(const StreamReconnect&)> onReconnect;
};

/// A running stream. Keep it as long as you want events: the destructor stops the stream and waits for its thread.
/// The stream belongs to the connection and the account it was started on, also after a later connect(). When its connection id is used for another account,
/// it ends with the code CONNECTION_CHANGED.
/// It subscribes again by itself, after 0.5 to 10 seconds, when the service is briefly unavailable or busy, when the link breaks or stays silent, and when
/// the service ends it normally (it does so when it is updated). cancel() ends it quietly. Any other error ends it, and wait() throws that error.
class Stream {
public:
    Stream(Stream&&) noexcept;
    Stream& operator=(Stream&&) noexcept;
    ~Stream();

    /// Stops the stream. Safe from any thread, also from inside a handler, and more than once. Not inside a signal handler: see examples/stop_on_signal.hpp.
    void cancel();
    /// Waits until the stream has ended. Throws what ended it. A cancelled stream just returns.
    void wait();
    /// Waits for a while. Returns false when the stream is still running, else the same as wait().
    bool waitFor(std::chrono::milliseconds time);
    /// How often the stream had to subscribe again.
    int reconnects() const;

private:
    friend class TradeLockerAccount;
    struct State;
    explicit Stream(std::shared_ptr<State> state);
    void finish();
    std::shared_ptr<State> state_;
};

/// One TradeLocker account on the MetaRPC cloud. Every method waits for its answer, and several threads may use the object at once.
/// Reads are tried up to three times when the service is briefly unavailable. Trading calls are sent exactly once (see TradeOutcomeUnknown).
class TradeLockerAccount {
public:
    /// Production gRPC endpoint.
    static constexpr const char* DEFAULT_SERVER = "tl.mrpc.pro:443";

    /// Creates the client. No network call is made.
    explicit TradeLockerAccount(Options options = {});
    /// Closes the channel. Calls that other threads are waiting for end with an error. It does not disconnect: see DisconnectAtEnd.
    ~TradeLockerAccount();
    TradeLockerAccount(const TradeLockerAccount&) = delete;
    TradeLockerAccount& operator=(const TradeLockerAccount&) = delete;

    const std::string& apiKey() const;
    /// host:port
    const std::string& grpcServer() const;
    /// The current connection id. Set by connect(). Keep it private.
    std::string id() const;
    /// Every connection this object opened, or tried to open with an unclear result, and did not disconnect, oldest first.
    /// Each of them may be open and billed until disconnect().
    std::vector<std::string> connectionIds() const;
    /// True with the key TRIAL: about 15 minutes, 3 connections per sign-in, ids chosen by the service. Do not trade unattended with it.
    bool isTrial() const;
    /// The grant from the last sign-in. Keep it private.
    std::string grantId() const;
    /// The broker accounts the last sign-in returned. Let the user choose one.
    std::vector<api::ProviderAccount> accounts() const;
    std::chrono::milliseconds callTimeout() const;
    /// Time limit of one ordinary call.
    void setCallTimeout(std::chrono::milliseconds timeout);
    /// Closes the network channel, stops the streams and the calls on their way. It does not disconnect the account; disconnect() does.
    /// A connect() that is on its way goes on until its own time limit: cut off, it could leave a connection open.
    void close();

    // ------------------------------------------------------------ sign-in

    /// Signs in with the TradeLocker e-mail, password and broker server. The password is sent once and not kept by this class.
    api::AuthenticationReply authenticateWithPassword(const std::string& email, const std::string& password, const std::string& server);
    /// The raw sign-in call. Fills grantId() and accounts(). Not retried.
    api::AuthenticationReply authenticate(const api::AuthenticationRequest& request);
    /// Opens one account of the last sign-in, or of an earlier grant. Fills id(). Not retried.
    /// The connection is billed until disconnect() (the first hour is the minimum). Connecting again does NOT close the earlier connection: see connectionIds().
    /// When the answer was lost, the id stays in connectionIds(), and calling it again with the same account is safe: it asks for the same id.
    /// The exception carries the id in connectionId().
    api::ConnectionData connect(const std::string& accountId, const std::optional<std::string>& grantId = std::nullopt);
    /// Checks a connection without opening a new one.
    api::ConnectionReply connectByToken(const CallOptions& options = {});
    /// Repairs the broker link of a connection. `force` rebuilds it even when it is alive. Nothing is sent to the market. Not retried.
    api::ReconnectReply reconnect(bool force = false, const CallOptions& options = {});
    /// Closes a connection (the current one when none is given) and ends its billing. Open positions and orders stay at the broker. Not retried.
    /// It waits first for a connect() of the same id that is on its way. Then it takes 10 seconds at most. After a connect() without a clear answer it asks
    /// again for 5 seconds before it believes that the connection does not exist. It also works after close().
    void disconnect(const std::optional<std::string>& connectionId = std::nullopt);
    /// Disconnects every connection in connectionIds(), and the current one, all at the same time. One that the service does not know any more counts as done. It goes on after an error and never throws.
    /// It waits first for every connect() that is on its way. Returns the ids that could not be disconnected: they may still be open and billed. Also works after close().
    [[nodiscard]] std::vector<std::string> disconnectAll();

    // ------------------------------------------------------------ reads

    /// What this deployment supports. Needs no connection.
    api::CapabilitiesReply getCapabilities(const CallOptions& options = {});
    /// Balance, equity, margin and profit. A missing value means "not available", never zero.
    api::AccountSummaryReply accountSummary(const CallOptions& options = {});
    /// Open positions and pending orders.
    api::Snapshot openedOrders(const CallOptions& options = {});
    /// Deals in a time range of at most 31 days. limit: 1 to 1000 (1000 when you set none). Look at has_more.
    /// TradeLocker usually returns only the current session of the broker: look at coverage (CURRENT_PROVIDER_SESSION or REQUESTED_INTERVAL).
    api::HistoryReply history(const api::HistoryRequest& request, const CallOptions& options = {});
    /// Recent events and commands of this connection.
    api::JournalReply journal(const CallOptions& options = {});
    /// All instruments.
    api::InstrumentsReply symbols(const CallOptions& options = {});
    /// One instrument.
    api::Instrument symbolInfo(const std::string& symbolId, const CallOptions& options = {});
    /// Current bid and ask.
    api::Quote quote(const std::string& symbolId, const CallOptions& options = {});
    /// Margin an order would need. The service answers REQUIRED_MARGIN_UNSUPPORTED on TradeLocker.
    api::RequiredMarginReply requiredMargin(const api::RequiredMarginRequest& request, const CallOptions& options = {});
    /// Price bars in a range of at most 31 days. Periods: M1 M5 M15 M30 H1 H4 D1 W1 MN1. limit: 1 to 1000 (1000 when you set none). Look at has_more.
    api::BarsReply bars(const api::BarsRequest& request, const CallOptions& options = {});
    /// The stored state of a trading command. The service finds it only on the connection the trade was sent on. TradeLockerService::waitForResult() is easier.
    TradeCommand getCommand(const std::string& operation, const std::string& clientRequestId, const CallOptions& options = {});
    /// The connection a trade of this object was sent on, when it is still remembered (the last 10000 trades).
    /// When the same request id was used on several connections it throws AMBIGUOUS_REQUEST_ID.
    std::optional<std::string> connectionOf(const std::string& operation, const std::string& clientRequestId) const;

    // ------------------------------------------------------------ trading: sent exactly once, never replayed
    //
    // client_request_id: 8 to 100 of A-Z a-z 0-9 _ -. One is made when you give none. Quantities are UNITS, not lots.
    // Cancelling the token while the order is on its way gives TradeOutcomeUnknown. Every ApiException from here carries clientRequestId().
    // An order the broker refuses is not an exception: the Command has the state REJECTED and an error_code.
    // Empty ids and prices or quantities that are not more than zero throw std::invalid_argument, and nothing is sent.

    /// Places an order.
    TradeCommand orderSend(const api::PlaceOrderRequest& request, const CallOptions& options = {});
    /// Cancels a pending order.
    TradeCommand orderCancel(const api::CancelOrderRequest& request, const CallOptions& options = {});
    /// Changes a pending order.
    TradeCommand orderModify(const api::ModifyOrderRequest& request, const CallOptions& options = {});
    /// Closes a position, or part of it. The quantity is required: TradeLockerSugar::close() can read it for you.
    TradeCommand positionClose(const api::ClosePositionRequest& request, const CallOptions& options = {});
    /// Changes the stop loss or take profit of a position.
    TradeCommand positionModify(const api::ModifyPositionRequest& request, const CallOptions& options = {});

    // ------------------------------------------------------------ streams

    /// Live quotes of 1 to 20 symbol ids.
    [[nodiscard]] Stream onQuotes(const std::vector<std::string>& symbolIds, StreamHandlers handlers, const std::optional<std::string>& connectionId = std::nullopt);
    /// Positions and orders. Every event is the full list. The list also comes again and again while nothing changed (about 10 times a second on TradeLocker,
    /// about once a second on cTrader): compare it with the one before to find changes.
    [[nodiscard]] Stream onTrade(StreamHandlers handlers, const std::optional<std::string>& connectionId = std::nullopt);
    /// Account figures, at least once a second.
    [[nodiscard]] Stream onAccount(StreamHandlers handlers, const std::optional<std::string>& connectionId = std::nullopt);

private:
    friend struct TestAccess;
    TradeLockerAccount(Options options, std::shared_ptr<grpc::Channel> channel);
    static grpc::ChannelArguments channelArguments();
    friend class TradeLockerService;
    friend class TradeLockerSugar;
    std::shared_ptr<AccountCore> core_;
};

/// Disconnects every connection of an account at the end of a block, also when an exception leaves it, so that nothing stays open and billed.
/// Make it BEFORE connect(), so that a connect() whose answer was lost is covered too. Ctrl+C ends a program without it: see examples/stop_on_signal.hpp.
/// An exception that nobody catches ends the program without it too: catch exceptions in main() and in every thread.
class DisconnectAtEnd {
public:
    /// `onFailed` (optional) gets the ids that could not be disconnected: they may still be open and billed.
    explicit DisconnectAtEnd(TradeLockerAccount& account, std::function<void(const std::vector<std::string>&)> onFailed = {});
    ~DisconnectAtEnd();
    DisconnectAtEnd(const DisconnectAtEnd&) = delete;
    DisconnectAtEnd& operator=(const DisconnectAtEnd&) = delete;

private:
    TradeLockerAccount& account_;
    std::function<void(const std::vector<std::string>&)> onFailed_;
};

}  // namespace tradelocker
}  // namespace metarpc
