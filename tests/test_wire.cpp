// What really goes over the wire. gRPC can send a call again by itself: from a retry or hedging policy in a service config, or after the server
// went away without looking at the request. None of that may ever replay a trading call.
#include "fake_service.hpp"
#include "mini_test.hpp"
#include "sockets.hpp"

#include <map>

using sdk::TradeOutcomeUnknown;
using sockets::Answer;
using sockets::Http2Server;
using std::chrono::milliseconds;

namespace {

std::shared_ptr<grpc::Channel> channel(const std::string& address, grpc::ChannelArguments arguments) {
    arguments.SetInt(GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL, 1);
    return grpc::CreateCustomChannel(address, grpc::InsecureChannelCredentials(), arguments);
}

/// Each of the five trades reaches the server exactly once and ends as an unknown outcome.
void onceEach(Answer answer) {
    for (const char* name : TRADES) {
        Http2Server server(answer);
        sdk::Options options;
        options.apiKey = "key-1";
        options.callTimeout = milliseconds(20000);  // the answer comes at once; only a busy machine needs longer
        const auto account = sdk::TestAccess::account(options, channel(server.address(), sdk::TestAccess::channelArguments()));
        const auto lost = THROWN(TradeOutcomeUnknown, trade(*account, name));
        EXPECT_EQ(std::string(name), lost.operation());
        std::this_thread::sleep_for(milliseconds(150));
        EXPECT_EQ(1, server.requests());
        EXPECT_EQ(1, server.begun());
        EXPECT(server.bytes() > 5);
    }
}

/// How often plain gRPC, without the settings of this library, sends one call.
int plainGrpcSends(Answer answer) {
    Http2Server server(answer);
    const auto stub = api::TradingHelper::NewStub(channel(server.address(), grpc::ChannelArguments()));
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + milliseconds(1000));
    api::Command reply;
    api::CancelOrderRequest request;
    request.set_order_id("o1");
    stub->OrderCancel(&context, request, &reply);
    return server.requests();
}

const char* const RETRY_POLICY = R"({"methodConfig":[{"name":[{}],"retryPolicy":{"maxAttempts":5,"initialBackoff":"0.01s","maxBackoff":"0.02s",)"
                                 R"("backoffMultiplier":1,"retryableStatusCodes":["UNAVAILABLE"]}}]})";
const char* const HEDGING_POLICY = R"({"methodConfig":[{"name":[{}],"hedgingPolicy":{"maxAttempts":5,"hedgingDelay":"0.01s","nonFatalStatusCodes":["UNAVAILABLE"]}}]})";

void notReplayedBy(const char* policy) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    auto arguments = sdk::TestAccess::channelArguments();
    arguments.SetServiceConfigJSON(policy);
    arguments.SetInt("grpc.experimental.enable_hedging", 1);
    const auto account = f.client("", arguments);
    for (const char* name : TRADES) {
        THROWN(TradeOutcomeUnknown, trade(*account, name));
        std::this_thread::sleep_for(milliseconds(100));
        EXPECT_EQ(1, f.s.count(name));
    }
}

}  // namespace

TEST(wire_the_channel_has_grpc_retries_and_remote_service_config_off) {
    const auto given = sdk::TestAccess::channelArguments();
    const auto arguments = given.c_channel_args();
    std::map<std::string, int> numbers;
    for (std::size_t i = 0; i < arguments.num_args; ++i) {
        if (arguments.args[i].type == GRPC_ARG_INTEGER) numbers[arguments.args[i].key] = arguments.args[i].value.integer;
    }
    EXPECT_EQ(0, numbers.at(GRPC_ARG_ENABLE_RETRIES));
    EXPECT_EQ(1, numbers.at(GRPC_ARG_SERVICE_CONFIG_DISABLE_RESOLUTION));
    EXPECT_EQ(20000, numbers.at(GRPC_ARG_KEEPALIVE_TIME_MS));  // a dead link is noticed
    EXPECT_EQ(10000, numbers.at(GRPC_ARG_KEEPALIVE_TIMEOUT_MS));
    EXPECT_EQ(10000, numbers.at("grpc.http2.ping_timeout_ms"));
}

TEST(wire_a_retry_policy_in_a_service_config_cannot_replay_a_trade) { notReplayedBy(RETRY_POLICY); }

TEST(wire_a_hedging_policy_in_a_service_config_cannot_replay_a_trade) { notReplayedBy(HEDGING_POLICY); }

// Without these two the tests around them would prove nothing: plain gRPC does send again.
TEST(wire_check_that_the_retry_policy_works_on_a_plain_channel) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    grpc::ChannelArguments arguments;
    arguments.SetServiceConfigJSON(RETRY_POLICY);
    const auto stub = api::TradingHelper::NewStub(channel(f.address(), arguments));
    grpc::ClientContext context;
    api::Command reply;
    stub->OrderCancel(&context, api::CancelOrderRequest(), &reply);
    EXPECT_EQ(5, f.s.count("OrderCancel"));
}

TEST(wire_check_that_a_plain_channel_sends_again_after_a_goaway) { EXPECT_EQ(2, plainGrpcSends(Answer::GoAway)); }

TEST(wire_a_trade_is_sent_once_when_the_stream_is_refused) { onceEach(Answer::RefuseStream); }
TEST(wire_a_trade_is_sent_once_when_the_stream_is_reset) { onceEach(Answer::ResetStream); }
TEST(wire_a_trade_is_sent_once_when_the_connection_drops) { onceEach(Answer::DropConnection); }
TEST(wire_a_trade_is_sent_once_after_a_goaway) { onceEach(Answer::GoAway); }
TEST(wire_a_trade_is_sent_once_after_a_gateway_error_page) { onceEach(Answer::BadGateway); }
TEST(wire_a_trade_is_sent_once_after_a_gateway_timeout) { onceEach(Answer::GatewayTimeout); }
TEST(wire_ok_without_an_answer_is_an_unknown_outcome) { onceEach(Answer::OkWithoutReply); }
TEST(wire_an_unreadable_answer_is_an_unknown_outcome) { onceEach(Answer::UnreadableReply); }
TEST(wire_an_empty_command_is_an_unknown_outcome) { onceEach(Answer::EmptyReply); }

// The link is open, but nothing comes back, not even the answer to a ping. A waiting call must notice it long before its own time limit.
TEST(wire_a_dead_link_is_noticed_by_a_waiting_call) {
    sockets::Server dead([](sockets::Socket s) {
        std::string bytes;
        if (!sockets::readExactly(s, 24, bytes)) return;
        sockets::sendAll(s, std::string("\0\0\0\4\0\0\0\0\0", 9) + std::string("\0\0\0\4\1\0\0\0\0", 9));  // settings and their confirmation
        while (sockets::readExactly(s, 1, bytes)) {
        }
    });
    // Our own settings, with a shorter time before the first ping so that the test is short. gRPC keeps the first value of a setting, so it goes first.
    grpc::ChannelArguments arguments;
    arguments.SetInt(GRPC_ARG_KEEPALIVE_TIME_MS, 1000);
    const auto given = sdk::TestAccess::channelArguments();
    const auto own = given.c_channel_args();
    for (std::size_t i = 0; i < own.num_args; ++i) {
        const std::string name = own.args[i].key;
        if (own.args[i].type == GRPC_ARG_INTEGER && name != GRPC_ARG_KEEPALIVE_TIME_MS) arguments.SetInt(name, own.args[i].value.integer);
    }
    sdk::Options options;
    options.apiKey = "key-1";
    options.callTimeout = milliseconds(50000);
    const auto account = sdk::TestAccess::account(options, channel("127.0.0.1:" + std::to_string(dead.port()), arguments));
    const auto before = std::chrono::steady_clock::now();
    EXPECT_EQ("UNAVAILABLE", THROWN(sdk::ApiException, account->reconnect()).code());
    EXPECT(std::chrono::steady_clock::now() - before < milliseconds(20000));
    THROWN(sdk::ApiException, account->disconnect());  // it has a short limit of its own
    EXPECT(std::chrono::steady_clock::now() - before < milliseconds(35000));
}

// Statuses that gRPC makes up look like refusals (RESOURCE_EXHAUSTED, PERMISSION_DENIED ...), but the trade may have run.
TEST(wire_a_reset_enhance_your_calm_is_an_unknown_outcome) { onceEach(Answer::ResetCalm); }
TEST(wire_a_reset_inadequate_security_is_an_unknown_outcome) { onceEach(Answer::ResetSecurity); }
TEST(wire_a_goaway_enhance_your_calm_is_an_unknown_outcome) { onceEach(Answer::GoAwayCalm); }
TEST(wire_a_proxy_page_401_is_an_unknown_outcome) { onceEach(Answer::Page401); }
TEST(wire_a_proxy_page_403_is_an_unknown_outcome) { onceEach(Answer::Page403); }
TEST(wire_a_proxy_page_404_is_an_unknown_outcome) { onceEach(Answer::Page404); }
TEST(wire_a_proxy_page_429_is_an_unknown_outcome) { onceEach(Answer::Page429); }
TEST(wire_an_answer_without_trailers_is_an_unknown_outcome) { onceEach(Answer::NoTrailers); }
TEST(wire_a_redirect_is_never_followed) { onceEach(Answer::Redirect); }

namespace {

/// Everything that can happen to an answer, also the statuses that look like refusals.
#define EVERY_BROKEN_ANSWER(X)                                                                                                              \
    X(RefuseStream) X(ResetStream) X(DropConnection) X(GoAway) X(BadGateway) X(GatewayTimeout) X(OkWithoutReply) X(UnreadableReply)         \
    X(ResetCalm) X(ResetSecurity) X(GoAwayCalm) X(Page401) X(Page403) X(Page404) X(Page429) X(NoTrailers) X(Redirect) X(HugeHeaders)

std::unique_ptr<sdk::TradeLockerAccount> accountOn(const Http2Server& server) {
    sdk::Options options;
    options.apiKey = "key-1";
    options.callTimeout = milliseconds(20000);
    return sdk::TestAccess::account(options, channel(server.address(), sdk::TestAccess::channelArguments()));
}

}  // namespace

TEST(wire_a_trade_is_sent_once_when_the_answer_has_too_many_headers) { onceEach(Answer::HugeHeaders); }

namespace {

/// `count` requests arrive, and no more come after them.
void exactly(const Http2Server& server, int count) {
    EXPECT(mini::until([&] { return server.requests() >= count; }));
    std::this_thread::sleep_for(milliseconds(150));
    EXPECT_EQ(count, server.requests());
    EXPECT_EQ(count, server.begun());
}

void connectStaysInTheList(Answer answer) {
    Http2Server server(answer);
    const auto account = accountOn(server);
    const auto first = THROWN(sdk::ApiException, account->connect("42", "grant-1"));
    EXPECT(first.code() != "DEADLINE_EXCEEDED");  // it was this answer, not the time limit
    EXPECT_EQ(std::size_t(1), account->connectionIds().size());
    EXPECT_EQ(first.connectionId(), account->connectionIds()[0]);
    exactly(server, 1);  // a Connect that is sent twice could be billed twice
    const auto second = THROWN(sdk::ApiException, account->connect("42", "grant-1"));  // the same id, so that no second connection is opened
    EXPECT_EQ(first.connectionId(), second.connectionId());
    EXPECT_EQ(std::size_t(1), account->connectionIds().size());
    exactly(server, 2);
}

void questionIsNoRefusal(Answer answer) {
    Http2Server server(answer);
    const auto account = accountOn(server);
    sdk::TradeLockerService service(*account);
    sdk::WaitOptions wait;
    const TradeOutcomeUnknown lost("OrderSend", "request-1", sdk::StatusCode::UNAVAILABLE, "", "some-connection");
    bool askedAgain = false;
    for (const int limit : {900, 8000}) {  // the long one only on a busy machine
        wait.timeout = milliseconds(limit);
        const int before = server.begun();
        EXPECT_EQ("request-1", THROWN(TradeOutcomeUnknown, service.resolveOutcome(lost, wait)).clientRequestId());
        askedAgain = server.begun() >= before + 2;
        if (askedAgain) break;
    }
    EXPECT(askedAgain);
    wait.timeout = milliseconds(900);
    THROWN(TradeOutcomeUnknown, service.waitForResult("OrderSend", "request-1", wait));
}

}  // namespace

// One test for each answer, so that the 60 seconds of a test are enough on a slow machine too.
#define CONNECT_STAYS(answer) \
    TEST(wire_a_connect_whose_answer_the_network_broke_stays_in_the_list_##answer) { connectStaysInTheList(Answer::answer); }
EVERY_BROKEN_ANSWER(CONNECT_STAYS)

#define QUESTION_IS_NO_REFUSAL(answer) \
    TEST(wire_a_broken_answer_to_a_question_never_looks_like_a_refused_order_##answer) { questionIsNoRefusal(Answer::answer); }
EVERY_BROKEN_ANSWER(QUESTION_IS_NO_REFUSAL)

TEST(wire_a_refusal_of_the_service_stays_a_refusal) {
    Fake f;
    for (const int code : {grpc::StatusCode::RESOURCE_EXHAUSTED, grpc::StatusCode::PERMISSION_DENIED, grpc::StatusCode::UNAUTHENTICATED, grpc::StatusCode::FAILED_PRECONDITION,
                           grpc::StatusCode::INVALID_ARGUMENT, grpc::StatusCode::NOT_FOUND}) {
        f.s.tradeFailure = code;
        for (const char* detail : {"SESSION_LIMIT_REACHED: too many", "SESSION_LIMIT_REACHED"}) {
            f.s.tradeDetail = detail;
            for (const char* name : TRADES) {
                try {
                    trade(f.account(), name);
                    EXPECT(false);
                } catch (const TradeOutcomeUnknown&) {
                    EXPECT(false);
                } catch (const sdk::ApiException& e) {
                    EXPECT_EQ("SESSION_LIMIT_REACHED", e.code());
                    EXPECT_EQ(std::size_t(32), e.clientRequestId().size());
                }
            }
        }
    }
    f.s.tradeFailure = grpc::StatusCode::PERMISSION_DENIED;
    f.s.tradeDetail = "API key does not allow trading.";  // the service sends this one without a REASON
    try {
        trade(f.account(), "OrderSend");
        EXPECT(false);
    } catch (const TradeOutcomeUnknown&) {
        EXPECT(false);
    } catch (const sdk::ApiException& e) {
        EXPECT_EQ("PERMISSION_DENIED", e.code());
    }
    // Texts gRPC itself or a proxy uses, and an empty text, are not a refusal of the service.
    for (const int code : {grpc::StatusCode::RESOURCE_EXHAUSTED, grpc::StatusCode::PERMISSION_DENIED, grpc::StatusCode::UNAUTHENTICATED, grpc::StatusCode::UNIMPLEMENTED}) {
        f.s.tradeFailure = code;
        for (const char* text : {"", "CLIENT: Received message larger than max (9 vs. 4)", "Received http2 header with status: 403", "Received RST_STREAM with error code 11",
                                 "Stream removed (RST_STREAM (Received RST_STREAM with error code 12))", "GOAWAY received; Error code: 11", "No message returned for unary request"}) {
            f.s.tradeDetail = text;
            THROWN(TradeOutcomeUnknown, trade(f.account(), "OrderSend"));
        }
    }
}
