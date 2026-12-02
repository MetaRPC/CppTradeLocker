#pragma once
// Building blocks shared by the three layers. This header needs only the standard library.

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace metarpc {
namespace tradelocker {

/// The gRPC status codes, with the same numbers.
enum class StatusCode {
    OK = 0,
    CANCELLED = 1,
    UNKNOWN = 2,
    INVALID_ARGUMENT = 3,
    DEADLINE_EXCEEDED = 4,
    NOT_FOUND = 5,
    ALREADY_EXISTS = 6,
    PERMISSION_DENIED = 7,
    RESOURCE_EXHAUSTED = 8,
    FAILED_PRECONDITION = 9,
    ABORTED = 10,
    OUT_OF_RANGE = 11,
    UNIMPLEMENTED = 12,
    INTERNAL = 13,
    UNAVAILABLE = 14,
    DATA_LOSS = 15,
    UNAUTHENTICATED = 16
};

/// For example "NOT_FOUND".
std::string statusName(StatusCode status);

/// An exact decimal number, kept as text. Money, prices and quantities never pass through binary floating point.
///
///     Decimal price = "1.10001";
///     Decimal units = 1000;
///     Decimal wrong = 1.1;      // does not compile
///
/// The text is digits with an optional minus sign and an optional fraction. Anything else throws std::invalid_argument.
class Decimal {
    template <class T>
    static constexpr bool isCharacter = std::is_same_v<T, char> || std::is_same_v<T, signed char> || std::is_same_v<T, unsigned char> ||
                                        std::is_same_v<T, wchar_t> || std::is_same_v<T, char16_t> || std::is_same_v<T, char32_t>;
    template <class T>
    static constexpr bool isWhole = std::is_integral_v<T> && !std::is_same_v<T, bool> && !isCharacter<T>;

public:
    Decimal(const std::string& text);
    Decimal(const char* text);
    template <class T, std::enable_if_t<isWhole<T>, int> = 0>
    Decimal(T whole) : text_(std::to_string(whole)) {}

    /// float, double, bool and characters are refused by the compiler.
    template <class T, std::enable_if_t<std::is_arithmetic_v<T> && !isWhole<T>, int> = 0>
    Decimal(T) = delete;
    Decimal(std::nullptr_t) = delete;

    /// The text, as it was given.
    const std::string& str() const { return text_; }
    /// -1, 0 or 1.
    int sign() const;
    /// a - b, exactly. Nothing when b is more than a, or one of them is negative.
    static std::optional<Decimal> difference(const Decimal& a, const Decimal& b);

    /// Compares the numbers: "1.10" equals "1.1".
    friend bool operator==(const Decimal& a, const Decimal& b) { return a.canonical() == b.canonical(); }
    friend bool operator!=(const Decimal& a, const Decimal& b) { return !(a == b); }

private:
    std::string canonical() const;
    std::string text_;
};

/// The service refused the call, or it could not be reached.
class ApiException : public std::runtime_error {
public:
    ApiException(std::string code, std::string message, StatusCode statusCode, std::string clientRequestId = {}, std::string connectionId = {});

    /// A stable reason such as TERMINAL_INSTANCE_NOT_FOUND, or the name of the gRPC status when there is no reason.
    const std::string& code() const { return code_; }
    /// The text of the service.
    const std::string& message() const { return message_; }
    /// The gRPC status.
    StatusCode statusCode() const { return statusCode_; }
    /// The request id of the trade, when the exception comes from a trading call. Else empty.
    const std::string& clientRequestId() const { return clientRequestId_; }
    /// The connection, when the exception comes from a trading call or from connect(). Else empty. Keep it private. what() never shows it.
    const std::string& connectionId() const { return connectionId_; }

private:
    std::string code_, message_;
    StatusCode statusCode_;
    std::string clientRequestId_, connectionId_;
};

/// A trading call lost its answer. The trade may or may not have happened. It was NOT sent again.
/// Give it to TradeLockerService::resolveOutcome() and check the open positions before you do anything else.
/// clientRequestId() names the trade and connectionId() the connection it was sent on.
class TradeOutcomeUnknown : public ApiException {
public:
    /// The code, the same in every MetaRPC SDK.
    static constexpr const char* OUTCOME_UNKNOWN = "TRADE_OUTCOME_UNKNOWN";

    TradeOutcomeUnknown(std::string operation, std::string clientRequestId, StatusCode statusCode, std::string cause = {}, std::string connectionId = {});

    /// For example OrderSend.
    const std::string& operation() const { return operation_; }
    /// What the network reported.
    const std::string& cause() const { return cause_; }

    /// True for the statuses after which the outcome of a trade is not known.
    static bool isUnknown(StatusCode status);

private:
    std::string operation_, cause_;
};

/// Lets one thread stop what another thread is waiting for. Copies share the same state. It cannot be reused after cancel().
/// Do not call it inside a signal handler: it takes a lock. examples/stop_on_signal.hpp shows how to stop on Ctrl+C.
class CancellationToken {
public:
    CancellationToken();

    /// Stops every call that was given this token.
    void cancel() const;
    bool cancelled() const;
    /// Waits. Returns true at once when the token is cancelled, false when the time is over.
    bool waitFor(std::chrono::milliseconds time) const;

private:
    friend class CancelHook;
    struct State;
    std::shared_ptr<State> state_;
};

/// Internal: what a connection id stood for when an operation began.
struct PinnedAccount;

/// What you may add to one call.
struct CallOptions {
    CallOptions() = default;
    CallOptions(CancellationToken cancel) : cancel(std::move(cancel)) {}
    CallOptions(std::string connectionId, CancellationToken cancel = {}) : connectionId(std::move(connectionId)), cancel(std::move(cancel)) {}
    CallOptions(const char* connectionId, CancellationToken cancel = {}) : connectionId(connectionId), cancel(std::move(cancel)) {}

    /// The connection to use. Nothing: the current one at the moment the call starts. Retries of the call stay on it.
    std::optional<std::string> connectionId;
    CancellationToken cancel;
    /// Time limit of this call, at most 24 hours. Nothing: the call timeout of the account.
    std::optional<std::chrono::milliseconds> timeout;
    /// Internal.
    std::shared_ptr<const PinnedAccount> pinnedAccount;
};

/// How to reach the service. Every field may stay empty.
struct Options {
    /// The MetaRPC API key. Empty: the environment variable MRPC_API_KEY, else TRIAL.
    std::string apiKey;
    /// host:port. Empty: tl.mrpc.pro:443. Always TLS, except http:// to 127.0.0.1, localhost and [::1] (a test server on this computer).
    std::string grpcServer;
    /// A GUID of your own, to use the same connection id on every run. Empty: a new GUID for every connection.
    /// A TRIAL key cannot choose: the service then makes the id.
    std::string id;
    /// Time limit of one ordinary call, at most 24 hours.
    std::chrono::milliseconds callTimeout{30000};
    /// A stream that gets no event for this long is dropped and subscribed again. The service sends something more often than that.
    /// At most 24 hours.
    std::chrono::milliseconds streamSilence{45000};
    /// PEM text of the certificate authorities to trust. Empty: the ones gRPC finds.
    std::string rootCertificates;
};

}  // namespace tradelocker
}  // namespace metarpc
