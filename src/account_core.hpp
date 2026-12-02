#pragma once
// Internal: what the account, its streams and the service layer share.

#include "metarpc/tradelocker_account.hpp"

#include "tradelocker.grpc.pb.h"
#include "cancel_hook.hpp"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace metarpc {
namespace tradelocker {

/// No wait is longer than this. It also keeps the arithmetic of times from overflowing.
constexpr std::chrono::milliseconds LONGEST_WAIT = std::chrono::hours(24);

std::string newRequestId();
/// The given id when it is allowed, or a new one when it is empty.
std::string requestId(const std::string& given);
/// The REASON of a "REASON: text" detail, or of a detail that is one token. Else an empty string.
std::string reasonOf(const std::string& detail);
StatusCode codeOf(const grpc::Status& status);
ApiException errorOf(const grpc::Status& status, const std::string& clientRequestId = {}, const std::string& connectionId = {});
ApiException closedError();
/// Refuses a time that is not more than zero, or too large.
void needTime(std::chrono::milliseconds time, const char* name);

/// True when the answer to a call is a refusal that the service really sent. Everything else may have been executed.
bool isRefusal(const grpc::Status& status);
/// The spelling the service uses: a GUID in lower case with dashes. Any other text stays as it is.
std::string canonicalId(const std::string& connectionId);
/// Refuses an id that gRPC cannot send.
void needSendable(const std::string& connectionId);

struct PinnedAccount {
    std::string account;      ///< empty: not known
    std::uint64_t changes = 0;
};

/// Lives as long as anything uses it: the account, every running call and every stream hold it.
struct AccountCore : std::enable_shared_from_this<AccountCore> {
    /// A trade this object sent.
    struct Sent {
        std::string connection, operation, requestId;
        bool resting;  ///< a limit or stop order
    };
    /// Which account an id stands for. The same id can be used for another account later.
    struct Identity {
        std::string account;
        std::string next;  ///< the account of a Connect that is not answered yet, else empty
        std::uint64_t opened = 0;   ///< grows with every Connect and Disconnect of the id
        std::uint64_t changes = 0;  ///< grows when the id is disconnected or connected to another account
        bool closed = false;        ///< disconnected, and not connected again
        std::uint64_t ticket = 0;   ///< the newest Connect that was begun
    };
    static constexpr std::size_t REMEMBERED_TRADES = 10000;
    static constexpr int READ_TRIES = 3;

    std::string apiKey, grpcServer, givenId;
    mutable std::atomic<bool> givenUsed{false};  // something was sent with givenId since it was closed: it may be open
    bool plain = false;
    std::chrono::milliseconds streamSilence{};
    std::shared_ptr<grpc::Channel> channel;
    std::unique_ptr<api::Authentication::Stub> auth;
    std::unique_ptr<api::Connection::Stub> connection;
    std::unique_ptr<api::AccountHelper::Stub> account;
    std::unique_ptr<api::MarketInfo::Stub> market;
    std::unique_ptr<api::TradingHelper::Stub> trading;
    std::unique_ptr<api::QuoteHistory::Stub> history;
    std::unique_ptr<api::SubscriptionService::Stub> streams;
    std::unique_ptr<api::Capabilities::Stub> capabilities;
    CancellationToken closing;

    mutable std::mutex mutex;  // guards the fields below
    std::string id, grantId;
    std::vector<std::string> openIds;
    std::map<std::string, std::string> pendingIds;  // ids of Connect calls whose answer was lost, by grant and account
    std::map<std::string, Identity> identities;     // by connection id
    std::uint64_t opened = 0;
    struct Connecting {
        std::string connection;
        std::chrono::steady_clock::time_point until;  ///< it has ended by then
    };
    std::uint64_t tickets = 0;
    std::map<std::uint64_t, Connecting> connecting;  // every Connect on its way, by ticket
    std::condition_variable connectsChanged;
    std::map<std::string, bool> unclear;  // ids of Connect calls without a clear answer. true: an older connection with this id may exist too
    std::vector<api::ProviderAccount> accounts;
    std::chrono::milliseconds callTimeout{};
    mutable std::map<std::string, Sent> sent;  // by connection id, operation and request id
    mutable std::deque<std::string> sentOrder;

    std::string currentId() const {
        std::lock_guard<std::mutex> lock(mutex);
        return id;
    }

    std::chrono::milliseconds timeout() const {
        std::lock_guard<std::mutex> lock(mutex);
        return callTimeout;
    }

    void requireOpen() const {
        if (closing.cancelled()) throw closedError();
    }

    // ------------------------------------------------------------ one operation, one connection, one account

    Identity identityOf(const std::string& connectionId) const {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = identities.find(connectionId);
        return found == identities.end() ? Identity{} : found->second;
    }

    /// The options of one operation, fixed to a connection and to the account that connection stands for now. Ask once, at the start of the operation.
    CallOptions pin(const CallOptions& options) const;

    /// An account that was not known at the start (a fixed id that was not connected here yet) counts as the same until the id is disconnected or changes account.
    static bool isSame(const Identity& now, const PinnedAccount& then) { return then.account.empty() ? now.changes == then.changes : now.account == then.account; }

    /// For a trade: after a Disconnect nothing may go out on the id any more, whoever it belongs to next.
    void requireOpenConnection(const CallOptions& pinned) const {
        if (!identityOf(*pinned.connectionId).closed) return;
        throw ApiException("TERMINAL_INSTANCE_NOT_FOUND", "TERMINAL_INSTANCE_NOT_FOUND: this connection was disconnected. Nothing was sent.", StatusCode::NOT_FOUND, {}, *pinned.connectionId);
    }

    /// Throws when the id of the operation now stands for another account, or may do so in a moment. Nothing is sent then.
    void requireSameAccount(const CallOptions& pinned) const {
        if (!pinned.pinnedAccount) return;
        const Identity now = identityOf(*pinned.connectionId);
        if (isSame(now, *pinned.pinnedAccount) && (now.next.empty() || now.next == pinned.pinnedAccount->account)) return;
        throw ApiException("CONNECTION_CHANGED", "CONNECTION_CHANGED: this connection id was connected to another account meanwhile. Nothing was sent.", StatusCode::FAILED_PRECONDITION,
                           {}, *pinned.connectionId);
    }

    /// True while nobody knows whether the id will stand for another account.
    bool isUndecided(const CallOptions& pinned) const {
        const Identity now = identityOf(*pinned.connectionId);
        return !now.next.empty() && isSame(now, *pinned.pinnedAccount) && now.next != pinned.pinnedAccount->account;
    }

    /// The same, with something to do first.
    template <class First>
    void requireSameAccountOr(const CallOptions& pinned, First first) const {
        if (isUndecided(pinned)) return;  // a refused Connect changes nothing
        try {
            requireSameAccount(pinned);
        } catch (const ApiException&) {
            first();
            throw;
        }
    }

    /// The id belongs to this account (from an answer of the service). Call with the mutex held.
    void confirmOpen(const std::string& connectionId, const std::string& accountId) {
        Identity& now = identities[connectionId];
        const bool known = !accountId.empty();
        if (now.closed || (known && !now.account.empty() && now.account != accountId)) ++now.changes;
        if (now.closed || (known && now.account != accountId)) now.opened = ++opened;
        if (known) now.account = accountId;
        now.closed = false;
        if (std::find(openIds.begin(), openIds.end(), connectionId) == openIds.end()) openIds.push_back(connectionId);
    }

    // ------------------------------------------------------------ Disconnect never overtakes Connect

    /// Waits for every Connect that is on its way now: of one id, or of all. False: one of them did not end in time.
    bool waitForConnects(const std::optional<std::string>& connectionId) {
        std::unique_lock<std::mutex> lock(mutex);
        std::map<std::uint64_t, std::chrono::steady_clock::time_point> before;
        for (const auto& one : connecting) {
            if (!connectionId || one.second.connection == *connectionId) before.emplace(one.first, one.second.until);
        }
        for (const auto& one : before) {  // close() must not end this wait
            if (!connectsChanged.wait_until(lock, one.second, [&] { return connecting.count(one.first) == 0; })) return false;
        }
        return true;
    }

    /// Closes one connection. `closed` is true when it is sure that nothing of it is left at the service.
    struct Closing {
        grpc::Status status;
        bool closed = false;
    };
    Closing closeConnection(const std::string& connectionId);

    // ------------------------------------------------------------ where trades were sent

    static std::string sentKey(const std::string& connectionId, const std::string& operation, const std::string& clientRequestId) {
        return connectionId + "\n" + operation + "\n" + clientRequestId;
    }

    void remember(const std::string& operation, const std::string& clientRequestId, const std::string& connectionId, bool resting) const {
        const std::string key = sentKey(connectionId, operation, clientRequestId);
        std::lock_guard<std::mutex> lock(mutex);
        const Sent one{connectionId, operation, clientRequestId, resting};
        if (sent.emplace(key, one).second) {
            sentOrder.push_back(key);
        } else {
            sent[key] = one;
        }
        while (sentOrder.size() > REMEMBERED_TRADES) {
            sent.erase(sentOrder.front());
            sentOrder.pop_front();
        }
    }

    std::optional<Sent> sentOn(const std::string& connectionId, const std::string& operation, const std::string& clientRequestId) const {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = sent.find(sentKey(connectionId, operation, clientRequestId));
        return found == sent.end() ? std::nullopt : std::optional<Sent>(found->second);
    }

    /// The connection a trade was sent on, when there is only one. Several: AMBIGUOUS_REQUEST_ID, never a guess.
    std::optional<std::string> sentConnection(const std::string& operation, const std::string& clientRequestId) const {
        std::optional<std::string> found;
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& one : sent) {
            if (one.second.operation != operation || one.second.requestId != clientRequestId) continue;
            if (found) {
                throw ApiException("AMBIGUOUS_REQUEST_ID", "AMBIGUOUS_REQUEST_ID: this request id was used on several connections. Say which connection you mean.",
                                   StatusCode::FAILED_PRECONDITION, clientRequestId);
            }
            found = one.second.connection;
        }
        return found;
    }

    // ------------------------------------------------------------ calls

    void addHeaders(grpc::ClientContext& context, const std::string& connectionId) const {
        context.AddMetadata("apikey", apiKey);
        if (connectionId.empty()) return;
        context.AddMetadata("id", connectionId);
        if (connectionId == givenId) givenUsed = true;
    }

    /// Waits. Returns true at once when the account is closed or the token is cancelled.
    bool pause(std::chrono::milliseconds time, const CancellationToken& cancel) const {
        CancellationToken wake;
        CancelHook onClose(closing, [wake] { wake.cancel(); });
        CancelHook onCancel(cancel, [wake] { wake.cancel(); });
        return wake.waitFor(time);
    }

    /// One call, sent once. `stoppable` is false for Connect and Disconnect: a Connect that is cut off may still open a connection, which is billed,
    /// and a Disconnect must go out also while everything else is being stopped.
    template <class Stub, class Request, class Reply>
    grpc::Status call(Stub& stub, grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Reply*), const Request& request, Reply& reply,
                      const std::string& connectionId, const CallOptions& options = {}, bool stoppable = true) const {
        grpc::ClientContext context;
        addHeaders(context, connectionId);
        const std::chrono::milliseconds limit = options.timeout.value_or(timeout());
        needTime(limit, "the timeout of the call");
        context.set_deadline(std::chrono::system_clock::now() + limit);
        const CancellationToken never;  // not static: this must also work while global objects are destroyed at the end of the program
        CancelHook onClose(stoppable ? closing : never, [&context] { context.TryCancel(); });
        CancelHook onCancel(options.cancel, [&context] { context.TryCancel(); });
        return (stub.*method)(&context, request, &reply);
    }

    template <class Stub, class Request, class Reply>
    Reply once(Stub& stub, grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Reply*), const Request& request, const CallOptions& pinned) const {
        requireOpen();
        requireSameAccount(pinned);
        Reply reply;
        const grpc::Status status = call(stub, method, request, reply, pinned.connectionId.value_or(std::string()), pinned);
        if (!status.ok()) throw errorOf(status);
        return reply;
    }

    /// A read: up to three tries when the service is briefly unavailable, all on the connection it started with.
    template <class Stub, class Request, class Reply>
    Reply read(Stub& stub, grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Reply*), const Request& request, const CallOptions& options) const {
        const CallOptions pinned = pin(options);
        for (int attempt = 1;; ++attempt) {
            requireOpen();
            requireSameAccount(pinned);
            Reply reply;
            const grpc::Status status = call(stub, method, request, reply, *pinned.connectionId, pinned);
            if (status.ok()) return reply;
            if (status.error_code() == grpc::StatusCode::CANCELLED) requireOpen();  // close() cut it off: say so
            if (status.error_code() != grpc::StatusCode::UNAVAILABLE || attempt >= READ_TRIES) throw errorOf(status);
            if (pause(std::chrono::milliseconds(250 * attempt), options.cancel)) {
                requireOpen();
                throw ApiException("CANCELLED", "The call was cancelled.", StatusCode::CANCELLED);
            }
        }
    }

    /// Sends a trade. One attempt only: a lost answer may mean an executed trade. The caller's request is never changed.
    template <class Request>
    TradeCommand trade(const char* operation, grpc::Status (api::TradingHelper::Stub::*method)(grpc::ClientContext*, const Request&, api::Command*),
                       Request request, const CallOptions& options, bool resting) const;
};

}  // namespace tradelocker
}  // namespace metarpc
