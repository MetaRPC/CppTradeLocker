#pragma once
// Internal: what the account, its streams and the service layer share.

#include "metarpc/tradelocker_account.hpp"

#include "tradelocker.grpc.pb.h"
#include "cancel_hook.hpp"

#include <grpcpp/grpcpp.h>

#include <chrono>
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

std::string newRequestId();
/// The given id when it is allowed, or a new one when it is empty.
std::string requestId(const std::string& given);
/// The REASON of a "REASON: text" detail, or of a detail that is one token. Else an empty string.
std::string reasonOf(const std::string& detail);
StatusCode codeOf(const grpc::Status& status);
ApiException errorOf(const grpc::Status& status, const std::string& clientRequestId = {}, const std::string& connectionId = {});
ApiException closedError();

struct AccountCore {
    /// A trade this object sent.
    struct Sent {
        std::string connection;
        bool resting;  ///< a limit or stop order
    };
    static constexpr std::size_t REMEMBERED_TRADES = 10000;
    static constexpr int READ_TRIES = 3;

    std::string apiKey, grpcServer, givenId;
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
    std::map<std::string, std::string> pendingIds;  // ids of Connect calls whose answer was lost
    std::vector<api::ProviderAccount> accounts;
    std::chrono::milliseconds callTimeout{};
    mutable std::map<std::string, Sent> sent;
    mutable std::deque<std::string> sentOrder;

    std::string currentId() const {
        std::lock_guard<std::mutex> lock(mutex);
        return id;
    }

    /// The connection of one operation. Ask once, at its start, and use the answer for every step.
    std::string connectionFor(const CallOptions& options) const;

    std::chrono::milliseconds timeout() const {
        std::lock_guard<std::mutex> lock(mutex);
        return callTimeout;
    }

    void requireOpen() const {
        if (closing.cancelled()) throw closedError();
    }

    void remember(const std::string& operation, const std::string& clientRequestId, const std::string& connectionId, bool resting) const {
        const std::string key = operation + ":" + clientRequestId;
        std::lock_guard<std::mutex> lock(mutex);
        if (sent.emplace(key, Sent{connectionId, resting}).second) {
            sentOrder.push_back(key);
        } else {
            sent[key] = Sent{connectionId, resting};
        }
        while (sentOrder.size() > REMEMBERED_TRADES) {
            sent.erase(sentOrder.front());
            sentOrder.pop_front();
        }
    }

    std::optional<Sent> sentTrade(const std::string& operation, const std::string& clientRequestId) const {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = sent.find(operation + ":" + clientRequestId);
        return found == sent.end() ? std::nullopt : std::optional<Sent>(found->second);
    }

    void addHeaders(grpc::ClientContext& context, const std::string& connectionId) const {
        context.AddMetadata("apikey", apiKey);
        if (!connectionId.empty()) context.AddMetadata("id", connectionId);
    }

    /// Waits. Returns true at once when the account is closed or the token is cancelled.
    bool pause(std::chrono::milliseconds time, const CancellationToken& cancel) const {
        CancellationToken wake;
        CancelHook onClose(closing, [wake] { wake.cancel(); });
        CancelHook onCancel(cancel, [wake] { wake.cancel(); });
        return wake.waitFor(time);
    }

    /// One call, sent once.
    template <class Stub, class Request, class Reply>
    grpc::Status call(Stub& stub, grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Reply*), const Request& request, Reply& reply,
                      const std::string& connectionId, const CallOptions& options = {}) const {
        grpc::ClientContext context;
        addHeaders(context, connectionId);
        context.set_deadline(std::chrono::system_clock::now() + options.timeout.value_or(timeout()));
        CancelHook onClose(closing, [&context] { context.TryCancel(); });
        CancelHook onCancel(options.cancel, [&context] { context.TryCancel(); });
        return (stub.*method)(&context, request, &reply);
    }

    template <class Stub, class Request, class Reply>
    Reply once(Stub& stub, grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Reply*), const Request& request, const std::string& connectionId,
               const CallOptions& options = {}) const {
        requireOpen();
        Reply reply;
        const grpc::Status status = call(stub, method, request, reply, connectionId, options);
        if (!status.ok()) throw errorOf(status);
        return reply;
    }

    /// A read: up to three tries when the service is briefly unavailable, all on the connection it started with.
    template <class Stub, class Request, class Reply>
    Reply read(Stub& stub, grpc::Status (Stub::*method)(grpc::ClientContext*, const Request&, Reply*), const Request& request, const CallOptions& options) const {
        const std::string connectionId = connectionFor(options);
        for (int attempt = 1;; ++attempt) {
            requireOpen();
            Reply reply;
            const grpc::Status status = call(stub, method, request, reply, connectionId, options);
            if (status.ok()) return reply;
            if (status.error_code() != grpc::StatusCode::UNAVAILABLE || attempt >= READ_TRIES) throw errorOf(status);
            if (pause(std::chrono::milliseconds(250 * attempt), options.cancel)) {
                requireOpen();
                throw ApiException("CANCELLED", "The call was cancelled.", StatusCode::CANCELLED);
            }
        }
    }

    /// Sends a trade. One attempt only: a lost answer may mean an executed trade. The caller's request is never changed.
    template <class Request>
    api::Command trade(const char* operation, grpc::Status (api::TradingHelper::Stub::*method)(grpc::ClientContext*, const Request&, api::Command*),
                       Request request, const CallOptions& options, bool resting) const;
};

}  // namespace tradelocker
}  // namespace metarpc
