#pragma once
// An in-process fake of the TradeLocker service. No test talks to the network.

#include "tradelocker.grpc.pb.h"
#include <metarpc/tradelocker.hpp>

#include <grpcpp/grpcpp.h>
#include <grpcpp/support/client_interceptor.h>

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace sdk = metarpc::tradelocker;
namespace api = sdk::api;

namespace metarpc {
namespace tradelocker {

/// Reaches what only the tests may reach.
struct TestAccess {
    static std::unique_ptr<TradeLockerAccount> account(Options options, std::shared_ptr<grpc::Channel> channel) {
        return std::unique_ptr<TradeLockerAccount>(new TradeLockerAccount(std::move(options), std::move(channel)));
    }
    static grpc::ChannelArguments channelArguments() { return TradeLockerAccount::channelArguments(); }
};

}  // namespace tradelocker
}  // namespace metarpc

/// A position of the fake.
inline api::Position position(const std::string& id, const std::string& symbolId, const std::string& quantity, const std::string& side = "buy") {
    api::Position p;
    p.set_id(id);
    p.set_symbol_id(symbolId);
    p.set_side(side);
    p.mutable_quantity()->set_value(quantity);
    p.mutable_price()->set_value("1.10001");
    return p;
}

inline const char* const CONNECTION_ID = "0f8fad5b-d9cb-469f-a165-70867728950e";

/// Headers of one call. An absent header is "(none)".
struct Headers {
    std::string apikey, id;
};

/// What the fake service saw and how it should answer.
struct State {
    std::mutex mutex;
    std::map<std::string, int> calls;
    std::map<std::string, std::string> requests;
    std::map<std::string, Headers> headers;

    std::vector<std::string> closed;                             // position id and quantity
    std::vector<std::pair<std::string, std::string>> log;       // every call: method and connection id
    std::map<std::string, std::string> accountOf;               // connection id -> account id
    std::vector<std::pair<std::string, std::string>> symbols{{"7", "EURUSD"}};  // id and name; account 2002 has other ids
    std::vector<api::Position> positions{position("p1", "7", "7"), position("p2", "8", "0.00000001"), position("p9", "7", "1000.50")};
    std::deque<int> commandStates;                               // answers of GetCommand, before commandState
    std::string commandOrderId, commandPositionId;               // of the answers of GetCommand
    /// May change the answer to a trade. `nth` counts the calls of that operation from 1.
    std::function<grpc::Status(const std::string& operation, int nth, api::Command* reply)> onTrade;
    std::atomic<int> symbolsDelayMs{0}, emptySymbols{0}, failCommands{0}, failCommandsCode{0}, quietAfter{0}, streamCode{grpc::StatusCode::UNAVAILABLE};
    /// May change the answer to OpenedOrders. `nth` counts from 1.
    std::function<void(int nth, api::Snapshot* reply)> onOpenedOrders;
    std::string tokenAccount;
    std::function<void()> onAuthenticate;
    std::atomic<bool> busySymbols{false}, burstSent{false};
    std::atomic<int> connectDelayMs{0}, disconnectDelayMs{0}, failConnects{0}, connectCode{0}, quoteBurst{0};
    std::atomic<long long> lastSequence{0};
    std::string connectDetail;
    std::atomic<bool> realConnections{false};  // a connection opens at the end of Connect, also when the client went away, and Disconnect needs an open one
    std::atomic<int> connectsCutOff{0}, disconnectsNow{0}, disconnectsMost{0}, disconnectTogether{0};
    std::map<std::string, std::string> live;   // then: the open connections and their accounts
    std::map<std::string, grpc::Status> disconnectFailures;      // by connection id
    std::string failCommandsDetail, streamDetail = "SERVICE_STARTING: wait";
    std::atomic<int> failReads{0}, failStreams{0}, commandMissing{0}, streamsEnded{0};
    std::atomic<int> failAll{0}, tradeFailure{0};  // gRPC status codes, 0: none
    std::string tradeDetail;
    std::atomic<int> tradeDelayMs{0};
    std::atomic<int> tradeState{api::SUBMITTED}, commandState{api::COMPLETED};
    std::atomic<bool> emptyToken{false}, stopping{false}, accountLive{false}, noAccounts{false};

    void reset() {
        std::lock_guard<std::mutex> lock(mutex);
        calls.clear();
    }
    int count(const std::string& method) {
        std::lock_guard<std::mutex> lock(mutex);
        const auto found = calls.find(method);
        return found == calls.end() ? 0 : found->second;
    }
    /// The connection ids of every call of a method, in order.
    std::vector<std::string> idsOf(const std::string& method) {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::string> ids;
        for (const auto& call : log) {
            if (call.first == method) ids.push_back(call.second);
        }
        return ids;
    }
    int total() {
        std::lock_guard<std::mutex> lock(mutex);
        int sum = 0;
        for (const auto& call : calls) sum += call.second;
        return sum;
    }
    Headers headersOf(const std::string& method) {
        std::lock_guard<std::mutex> lock(mutex);
        return headers[method];
    }
    /// The last request of a method.
    template <class Request>
    Request last(const std::string& method) {
        std::lock_guard<std::mutex> lock(mutex);
        Request request;
        if (!request.ParseFromString(requests[method])) throw std::runtime_error("the fake cannot read back a " + method);
        return request;
    }

    template <class Request>
    void saw(const std::string& method, const Request& request, const grpc::ServerContext& context) {
        const auto& metadata = context.client_metadata();
        const auto header = [&metadata](const char* name) {
            const auto found = metadata.find(name);
            return found == metadata.end() ? std::string("(none)") : std::string(found->second.data(), found->second.size());
        };
        std::lock_guard<std::mutex> lock(mutex);
        ++calls[method];
        requests[method] = request.SerializeAsString();
        headers[method] = Headers{header("apikey"), header("id")};
        log.emplace_back(method, header("id"));
    }
};

inline grpc::Status failure(int code, const std::string& detail = "SERVICE_STARTING: wait") { return grpc::Status(static_cast<grpc::StatusCode>(code), detail); }

#define FAKE_SAW(method)                \
    s.saw(method, *request, *context); \
    if (s.failAll != 0) return failure(s.failAll)

class FakeAuth final : public api::Authentication::Service {
public:
    explicit FakeAuth(State& state) : s(state) {}
    grpc::Status Authenticate(grpc::ServerContext* context, const api::AuthenticationRequest* request, api::AuthenticationReply* reply) override {
        FAKE_SAW("Authenticate");
        if (s.onAuthenticate) s.onAuthenticate();
        reply->set_grant_id("grant-1");
        if (s.noAccounts) return grpc::Status::OK;
        auto* account = reply->add_accounts();
        account->set_live(s.accountLive);
        account->set_account_id("42");
        account->set_account_number("1001");
        account->set_currency("USD");
        return grpc::Status::OK;
    }

private:
    State& s;
};

class FakeConnection final : public api::Connection::Service {
public:
    explicit FakeConnection(State& state) : s(state) {}
    grpc::Status Connect(grpc::ServerContext* context, const api::ConnectRequest* request, api::ConnectionReply* reply) override {
        FAKE_SAW("Connect");
        if (request->grant_id() != "grant-1") return failure(grpc::StatusCode::NOT_FOUND, "GRANT_NOT_FOUND: sign in again");
        if (request->account_id() == "nothing") return grpc::Status::OK;
        auto* data = reply->mutable_data();
        const Headers sent = s.headersOf("Connect");
        data->set_id(sent.apikey == "TRIAL" || sent.id == "(none)" ? CONNECTION_ID : sent.id);  // a trial key cannot choose
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            if (s.failConnects == 0) s.accountOf[std::string(data->id())] = std::string(request->account_id());
        }
        const std::string id(data->id());
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(s.connectDelayMs);
        while (std::chrono::steady_clock::now() < until && !s.stopping) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const bool cutOff = context->IsCancelled();
        if (s.failConnects > 0) {
            --s.failConnects;
            return failure(s.connectCode, s.connectDetail);
        }
        if (s.realConnections) {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.live[id] = std::string(request->account_id());
        }
        if (cutOff) ++s.connectsCutOff;
        data->set_account_id(request->account_id());
        data->set_environment("demo");
        data->set_created_ms(9007199254740993LL);
        return grpc::Status::OK;
    }
    grpc::Status ConnectByToken(grpc::ServerContext* context, const api::Empty* request, api::ConnectionReply* reply) override {
        FAKE_SAW("ConnectByToken");
        if (!s.emptyToken) reply->mutable_data()->set_id(CONNECTION_ID);
        if (!s.tokenAccount.empty()) reply->mutable_data()->set_account_id(s.tokenAccount);
        return grpc::Status::OK;
    }
    grpc::Status Reconnect(grpc::ServerContext* context, const api::ReconnectRequest* request, api::ReconnectReply* reply) override {
        FAKE_SAW("Reconnect");
        reply->mutable_data()->set_id(CONNECTION_ID);
        reply->mutable_data()->set_link_was_recreated(request->force_reconnection());
        return grpc::Status::OK;
    }
    grpc::Status Disconnect(grpc::ServerContext* context, const api::Empty* request, api::Empty*) override {
        FAKE_SAW("Disconnect");
        for (int waited = 0; waited < s.disconnectDelayMs && !s.stopping && !context->IsCancelled(); waited += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (s.disconnectTogether > 0) {  // holds every Disconnect until so many are here
            const int now = ++s.disconnectsNow;
            for (int most = s.disconnectsMost; most < now && !s.disconnectsMost.compare_exchange_weak(most, now);) {
            }
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(8);
            while (s.disconnectsMost < s.disconnectTogether && std::chrono::steady_clock::now() < until && !s.stopping) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            --s.disconnectsNow;
        }
        std::lock_guard<std::mutex> lock(s.mutex);
        const auto id = context->client_metadata().find("id");  // of this call: several may run at the same time
        if (id == context->client_metadata().end()) return grpc::Status::OK;
        if (s.realConnections && s.live.erase(std::string(id->second.data(), id->second.size())) == 0) return failure(grpc::StatusCode::NOT_FOUND, "TERMINAL_INSTANCE_NOT_FOUND: gone");
        const auto refused = s.disconnectFailures.find(std::string(id->second.data(), id->second.size()));
        if (refused != s.disconnectFailures.end()) return refused->second;
        return grpc::Status::OK;
    }

private:
    State& s;
};

class FakeAccount final : public api::AccountHelper::Service {
public:
    explicit FakeAccount(State& state) : s(state) {}
    grpc::Status AccountSummary(grpc::ServerContext* context, const api::Empty* request, api::AccountSummaryReply* reply) override {
        FAKE_SAW("AccountSummary");
        reply->set_currency("USD");
        reply->mutable_balance()->set_value("10000.12345678");
        return grpc::Status::OK;
    }
    grpc::Status OpenedOrders(grpc::ServerContext* context, const api::Empty* request, api::Snapshot* reply) override {
        FAKE_SAW("OpenedOrders");
        std::lock_guard<std::mutex> lock(s.mutex);
        for (const auto& p : s.positions) *reply->add_positions() = p;
        if (s.onOpenedOrders) s.onOpenedOrders(s.calls["OpenedOrders"], reply);
        return grpc::Status::OK;
    }
    grpc::Status History(grpc::ServerContext* context, const api::HistoryRequest* request, api::HistoryReply* reply) override {
        FAKE_SAW("History");
        reply->add_deals()->set_id("d1");
        return grpc::Status::OK;
    }
    grpc::Status Journal(grpc::ServerContext* context, const api::Empty* request, api::JournalReply* reply) override {
        FAKE_SAW("Journal");
        reply->add_entries()->set_kind("connection");
        return grpc::Status::OK;
    }

private:
    State& s;
};

class FakeMarket final : public api::MarketInfo::Service {
public:
    explicit FakeMarket(State& state) : s(state) {}
    grpc::Status Symbols(grpc::ServerContext* context, const api::Empty* request, api::InstrumentsReply* reply) override {
        FAKE_SAW("Symbols");
        if (s.failReads > 0) {
            --s.failReads;
            return failure(grpc::StatusCode::UNAVAILABLE);
        }
        const std::string id = s.headersOf("Symbols").id;
        for (int waited = 0; waited < s.symbolsDelayMs && !s.stopping; waited += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (s.emptySymbols > 0) {
            --s.emptySymbols;
            return grpc::Status::OK;
        }
        std::lock_guard<std::mutex> lock(s.mutex);
        auto list = s.symbols;
        if (s.accountOf[id] == "2002") list = {{"41", "EURUSD"}, {"7", "XAUUSD"}};
        for (const auto& one : list) {
            auto* instrument = reply->add_instruments();
            instrument->set_id(one.first);
            instrument->set_name(one.second);
            instrument->mutable_min_quantity()->set_value("1000");
        }
        return grpc::Status::OK;
    }
    grpc::Status SymbolInfo(grpc::ServerContext* context, const api::SymbolRequest* request, api::Instrument* reply) override {
        FAKE_SAW("SymbolInfo");
        reply->set_id(request->symbol_id());
        return grpc::Status::OK;
    }
    grpc::Status Quote(grpc::ServerContext* context, const api::SymbolRequest* request, api::Quote* reply) override {
        FAKE_SAW("Quote");
        reply->set_symbol_id(request->symbol_id());
        reply->mutable_bid()->set_value("1.10001");
        return grpc::Status::OK;
    }
    grpc::Status RequiredMargin(grpc::ServerContext* context, const api::RequiredMarginRequest* request, api::RequiredMarginReply* reply) override {
        FAKE_SAW("RequiredMargin");
        reply->set_currency("USD");
        return grpc::Status::OK;
    }

private:
    State& s;
};

class FakeTrading final : public api::TradingHelper::Service {
public:
    explicit FakeTrading(State& state) : s(state) {}
    grpc::Status OrderSend(grpc::ServerContext* c, const api::PlaceOrderRequest* r, api::Command* a) override { return trade("OrderSend", c, r, a); }
    grpc::Status OrderCancel(grpc::ServerContext* c, const api::CancelOrderRequest* r, api::Command* a) override { return trade("OrderCancel", c, r, a); }
    grpc::Status OrderModify(grpc::ServerContext* c, const api::ModifyOrderRequest* r, api::Command* a) override { return trade("OrderModify", c, r, a); }
    grpc::Status PositionClose(grpc::ServerContext* c, const api::ClosePositionRequest* r, api::Command* a) override {
        {
            std::lock_guard<std::mutex> lock(s.mutex);
            s.closed.push_back(std::string(r->position_id()) + " " + std::string(r->quantity().value()));
        }
        return trade("PositionClose", c, r, a);
    }
    grpc::Status PositionModify(grpc::ServerContext* c, const api::ModifyPositionRequest* r, api::Command* a) override { return trade("PositionModify", c, r, a); }
    grpc::Status GetCommand(grpc::ServerContext* context, const api::GetCommandRequest* request, api::Command* reply) override {
        FAKE_SAW("GetCommand");
        if (s.commandMissing > 0) {
            --s.commandMissing;
            return failure(grpc::StatusCode::NOT_FOUND, "Command not found.");
        }
        if (s.failCommands > 0) {
            --s.failCommands;
            return failure(s.failCommandsCode, s.failCommandsDetail);
        }
        std::lock_guard<std::mutex> lock(s.mutex);
        reply->set_client_request_id(request->client_request_id());
        reply->set_operation(request->operation());
        reply->set_state(static_cast<api::CommandState>(s.commandState.load()));
        if (!s.commandStates.empty()) {
            reply->set_state(static_cast<api::CommandState>(s.commandStates.front()));
            s.commandStates.pop_front();
        }
        reply->set_order_id(s.commandOrderId);
        reply->set_position_id(s.commandPositionId);
        return grpc::Status::OK;
    }

private:
    template <class Request>
    grpc::Status trade(const char* operation, grpc::ServerContext* context, const Request* request, api::Command* reply) {
        s.saw(operation, *request, *context);
        for (int waited = 0; waited < s.tradeDelayMs && !s.stopping && !context->IsCancelled(); waited += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (s.tradeFailure != 0) return failure(s.tradeFailure, s.tradeDetail);
        reply->set_client_request_id(request->client_request_id());
        reply->set_operation(operation);
        reply->set_state(static_cast<api::CommandState>(s.tradeState.load()));
        reply->set_position_id("p9");
        if (s.onTrade) return s.onTrade(operation, s.count(operation), reply);
        return grpc::Status::OK;
    }
    State& s;
};

class FakeHistory final : public api::QuoteHistory::Service {
public:
    explicit FakeHistory(State& state) : s(state) {}
    grpc::Status Bars(grpc::ServerContext* context, const api::BarsRequest* request, api::BarsReply* reply) override {
        FAKE_SAW("Bars");
        reply->add_bars()->set_timestamp_ms(1);
        return grpc::Status::OK;
    }

private:
    State& s;
};

class FakeStreams final : public api::SubscriptionService::Service {
public:
    explicit FakeStreams(State& state) : s(state) {}
    /// Sends one event and ends.
    grpc::Status OnQuotes(grpc::ServerContext* context, const api::SubscribeRequest* request, grpc::ServerWriter<api::StreamEvent>* writer) override {
        FAKE_SAW("OnQuotes");
        api::StreamEvent event;
        event.set_sequence(1);
        event.set_kind("quote");
        event.mutable_quote()->set_symbol_id(request->symbol_ids(0));
        event.mutable_quote()->mutable_bid()->set_value("1.10001");
        if (s.busySymbols) {
            for (int i = 0; !context->IsCancelled() && !s.stopping; ++i) {
                event.mutable_quote()->set_symbol_id(i % 12 == 0 ? "8" : "7");
                if (!writer->Write(event)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return grpc::Status::OK;
        }
        if (s.quoteBurst > 0) {  // many prices of every symbol, then silence
            for (int i = 1; i <= s.quoteBurst; ++i) {
                for (const auto& symbolId : request->symbol_ids()) {
                    event.mutable_quote()->set_symbol_id(symbolId);
                    event.mutable_quote()->mutable_bid()->set_value(std::to_string(i));
                    writer->Write(event);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            s.burstSent = true;
            while (!context->IsCancelled() && !s.stopping) std::this_thread::sleep_for(std::chrono::milliseconds(10));
            return grpc::Status::OK;
        }
        writer->Write(event);
        if (s.failStreams > 0) {
            --s.failStreams;
            return failure(s.streamCode, s.streamDetail);
        }
        return grpc::Status::OK;
    }
    grpc::Status OnTrade(grpc::ServerContext* context, const api::Empty* request, grpc::ServerWriter<api::StreamEvent>*) override {
        FAKE_SAW("OnTrade");
        return failure(grpc::StatusCode::PERMISSION_DENIED, "INSUFFICIENT_FUNDS: top up");
    }
    /// Sends events until the client goes away.
    grpc::Status OnAccount(grpc::ServerContext* context, const api::Empty* request, grpc::ServerWriter<api::StreamEvent>* writer) override {
        FAKE_SAW("OnAccount");
        api::StreamEvent event;
        event.set_kind("account");
        for (int sequence = 1; !context->IsCancelled() && !s.stopping; ++sequence) {
            event.set_sequence(sequence);
            if (s.quietAfter > 0 && sequence > s.quietAfter) {  // the link looks alive, but nothing comes
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            s.lastSequence = sequence;
            if (!writer->Write(event)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        ++s.streamsEnded;
        return grpc::Status::OK;
    }

private:
    State& s;
};

class FakeCapabilities final : public api::Capabilities::Service {
public:
    explicit FakeCapabilities(State& state) : s(state) {}
    grpc::Status GetCapabilities(grpc::ServerContext* context, const api::Empty* request, api::CapabilitiesReply* reply) override {
        FAKE_SAW("GetCapabilities");
        reply->set_provider("fake");
        return grpc::Status::OK;
    }

private:
    State& s;
};

/// The running fake with a client connected to it.
class Fake {
public:
    Fake() {
        grpc::ServerBuilder builder;
        builder.AddChannelArgument(GRPC_ARG_ALLOW_REUSEPORT, 0);
        builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port_);
        builder.RegisterService(&auth_);
        builder.RegisterService(&connection_);
        builder.RegisterService(&account_);
        builder.RegisterService(&market_);
        builder.RegisterService(&trading_);
        builder.RegisterService(&history_);
        builder.RegisterService(&streams_);
        builder.RegisterService(&capabilities_);
        server_ = builder.BuildAndStart();
        if (!server_) throw std::runtime_error("the fake service did not start");
        account_owner = client();
        service_owner = std::make_unique<sdk::TradeLockerService>(*account_owner);
        sugar_owner = std::make_unique<sdk::TradeLockerSugar>(*service_owner);
    }
    ~Fake() {
        account_owner->close();
        stop();
    }

    void stop() {
        s.stopping = true;
        server_->Shutdown(std::chrono::system_clock::now());
    }
    std::string address() const { return "127.0.0.1:" + std::to_string(port_); }
    std::unique_ptr<sdk::TradeLockerAccount> client(const std::string& id = "", grpc::ChannelArguments arguments = sdk::TestAccess::channelArguments(), sdk::Options options = {}) const {
        if (options.apiKey.empty()) options.apiKey = "key-1";
        options.id = id;
        arguments.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
        return sdk::TestAccess::account(options, grpc::CreateCustomChannel(address(), grpc::InsecureChannelCredentials(), arguments));
    }

    /// Runs `hook` on the thread of the call, at two exact moments: before the request leaves ("before"), and when the answer is there but not handed over yet ("after").
    using Moment = std::function<void(const std::string& method, const std::string& when)>;
    std::unique_ptr<sdk::TradeLockerAccount> watched(Moment hook) const {
        struct Watch final : grpc::experimental::Interceptor {
            Watch(std::string method, Moment hook) : method_(std::move(method)), hook_(std::move(hook)) {}
            void Intercept(grpc::experimental::InterceptorBatchMethods* methods) override {
                if (methods->QueryInterceptionHookPoint(grpc::experimental::InterceptionHookPoints::PRE_SEND_INITIAL_METADATA)) hook_(method_, "before");
                if (methods->QueryInterceptionHookPoint(grpc::experimental::InterceptionHookPoints::POST_RECV_STATUS)) hook_(method_, "after");
                methods->Proceed();
            }
            std::string method_;
            Moment hook_;
        };
        struct Factory final : grpc::experimental::ClientInterceptorFactoryInterface {
            explicit Factory(Moment hook) : hook_(std::move(hook)) {}
            grpc::experimental::Interceptor* CreateClientInterceptor(grpc::experimental::ClientRpcInfo* info) override {
                const std::string path = info->method();
                return new Watch(path.substr(path.rfind('/') + 1), hook_);
            }
            Moment hook_;
        };
        std::vector<std::unique_ptr<grpc::experimental::ClientInterceptorFactoryInterface>> factories;
        factories.push_back(std::make_unique<Factory>(std::move(hook)));
        sdk::Options options;
        options.apiKey = "key-1";
        auto arguments = sdk::TestAccess::channelArguments();
        arguments.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
        return sdk::TestAccess::account(
            options, grpc::experimental::CreateCustomChannelWithInterceptors(address(), grpc::InsecureChannelCredentials(), arguments, std::move(factories)));
    }

    sdk::TradeLockerAccount& account() { return *account_owner; }
    sdk::TradeLockerService& service() { return *service_owner; }
    sdk::TradeLockerSugar& sugar() { return *sugar_owner; }

    void signIn() {
        account().authenticateWithPassword("a@example.com", "secret", "DEMO");
        account().connect(std::string(account().accounts().at(0).account_id()));
    }

    State s;

private:
    FakeAuth auth_{s};
    FakeConnection connection_{s};
    FakeAccount account_{s};
    FakeMarket market_{s};
    FakeTrading trading_{s};
    FakeHistory history_{s};
    FakeStreams streams_{s};
    FakeCapabilities capabilities_{s};
    int port_ = 0;
    std::unique_ptr<grpc::Server> server_;
    std::unique_ptr<sdk::TradeLockerAccount> account_owner;
    std::unique_ptr<sdk::TradeLockerService> service_owner;
    std::unique_ptr<sdk::TradeLockerSugar> sugar_owner;
};

/// The names of the five trading calls.
inline const char* const TRADES[] = {"OrderSend", "OrderCancel", "OrderModify", "PositionClose", "PositionModify"};

/// The statuses after which the outcome of a trade is not known.
inline const sdk::StatusCode LOST[] = {sdk::StatusCode::UNAVAILABLE, sdk::StatusCode::DEADLINE_EXCEEDED, sdk::StatusCode::UNKNOWN, sdk::StatusCode::INTERNAL,
                                       sdk::StatusCode::CANCELLED};

/// Sends one trading call by its name.
inline sdk::TradeCommand trade(sdk::TradeLockerAccount& account, const std::string& name, const sdk::CallOptions& cancel = {}) {
    if (name == "OrderSend") {
        api::PlaceOrderRequest request;
        request.set_symbol_id("7");
        request.set_side("buy");
        request.set_type("market");
        *request.mutable_quantity() = sdk::dec(1);
        return account.orderSend(request, cancel);
    }
    if (name == "OrderCancel") {
        api::CancelOrderRequest request;
        request.set_order_id("o1");
        return account.orderCancel(request, cancel);
    }
    if (name == "OrderModify") {
        api::ModifyOrderRequest request;
        request.set_order_id("o1");
        return account.orderModify(request, cancel);
    }
    if (name == "PositionClose") {
        api::ClosePositionRequest request;
        request.set_position_id("p1");
        *request.mutable_quantity() = sdk::dec(5);
        return account.positionClose(request, cancel);
    }
    api::ModifyPositionRequest request;
    request.set_position_id("p1");
    return account.positionModify(request, cancel);
}
