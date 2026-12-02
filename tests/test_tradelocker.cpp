// Tests against an in-process fake service. Run: ctest, or the program itself with a part of a test name.
#include "fake_service.hpp"
#include "mini_test.hpp"

#include <google/protobuf/util/json_util.h>

#include <cctype>
#include <future>
#include <limits>

using sdk::ApiException;
using sdk::Decimal;
using sdk::StatusCode;
using sdk::TradeOutcomeUnknown;
using std::chrono::milliseconds;

namespace {

void setEnv(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/// Sets an environment variable for one test.
class Env {
public:
    Env(const char* name, const char* value) : name_(name) {
        const char* before = std::getenv(name);
        before_ = before ? before : "";
        setEnv(name, value);
    }
    ~Env() { setEnv(name_, before_.c_str()); }

private:
    const char* name_;
    std::string before_;
};

sdk::WaitOptions within(int ms) {
    sdk::WaitOptions options;
    options.timeout = milliseconds(ms);
    return options;
}

const char* const MY_ID = "0f8fad5b-d9cb-469f-a165-708677289511";

}  // namespace

// ---------------------------------------------------------------- sign-in

TEST(sign_in_sends_the_key_without_an_id_and_connect_sets_the_id) {
    Fake f;
    f.signIn();
    EXPECT_EQ("key-1", f.s.headersOf("Authenticate").apikey);
    EXPECT_EQ("(none)", f.s.headersOf("Authenticate").id);
    EXPECT_EQ(f.account().id(), f.s.headersOf("Connect").id);  // the client chose it
    EXPECT_EQ(std::size_t(36), f.account().id().size());
    const auto sent = f.s.last<api::AuthenticationRequest>("Authenticate");
    EXPECT_EQ("a@example.com", sent.email());
    EXPECT_EQ("secret", sent.password());
    EXPECT_EQ("DEMO", sent.server());
    EXPECT_EQ("grant-1", f.account().grantId());
    EXPECT_EQ("1001", f.account().accounts().at(0).account_number());
    EXPECT(f.service().balance() == Decimal("10000.12345678"));
    EXPECT(!f.service().equity());
    EXPECT_EQ(f.account().id(), f.s.headersOf("AccountSummary").id);
    EXPECT_EQ("key-1", f.s.headersOf("AccountSummary").apikey);
}

TEST(the_id_goes_with_trades_and_streams_but_never_with_a_sign_in) {
    Fake f;
    f.signIn();
    f.sugar().buyMarket("EURUSD", 1000);
    EXPECT_EQ(f.account().id(), f.s.headersOf("OrderSend").id);
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return f.s.count("OnQuotes") == 1; }));
    stream.cancel();
    EXPECT_EQ(f.account().id(), f.s.headersOf("OnQuotes").id);
    f.account().authenticate(api::AuthenticationRequest());
    EXPECT_EQ("(none)", f.s.headersOf("Authenticate").id);
}

TEST(connect_makes_a_new_id_every_time_unless_the_caller_gave_one) {
    Fake f;
    f.signIn();
    const std::string first = f.account().id();
    f.account().connect("43");
    EXPECT(f.account().id() != first);  // not the id of the earlier connection
    EXPECT_EQ(std::size_t(2), f.account().connectionIds().size());  // the first one is still open
    EXPECT_EQ(first, f.account().connectionIds()[0]);
    const auto own = f.client(MY_ID);
    EXPECT_EQ(std::string(MY_ID), own->id());
    own->authenticate(api::AuthenticationRequest());
    EXPECT_EQ("(none)", f.s.headersOf("Authenticate").id);
    own->connect("42");
    EXPECT_EQ(std::string(MY_ID), f.s.headersOf("Connect").id);
    own->connect("42");
    EXPECT_EQ(std::string(MY_ID), f.s.headersOf("Connect").id);
}

TEST(a_grant_of_an_earlier_run_can_be_used) {
    Fake f;
    f.account().connect("42", "grant-1");
    EXPECT_EQ("grant-1", f.account().grantId());
    EXPECT_EQ("42", f.s.last<api::ConnectRequest>("Connect").account_id());
}

TEST(a_refused_connect_keeps_the_reason_and_is_not_retried) {
    Fake f;
    const auto e = THROWN(ApiException, f.account().connect("42", "wrong"));
    EXPECT_EQ("GRANT_NOT_FOUND", e.code());
    EXPECT_EQ("GRANT_NOT_FOUND: sign in again", e.message());
    EXPECT_EQ(StatusCode::NOT_FOUND, e.statusCode());
    EXPECT_EQ(1, f.s.count("Connect"));
    EXPECT_EQ("", f.account().id());
    EXPECT_EQ("", f.account().grantId());
}

TEST(a_connect_answer_without_an_id_is_an_error) {
    Fake f;
    EXPECT_EQ("EMPTY_REPLY", THROWN(ApiException, f.account().connect("nothing", "grant-1")).code());
    EXPECT_EQ("", f.account().id());
}

TEST(sign_in_and_connection_calls_are_sent_once) {
    Fake f;
    f.s.failAll = grpc::StatusCode::UNAVAILABLE;
    EXPECT_EQ("SERVICE_STARTING", THROWN(ApiException, f.account().authenticate(api::AuthenticationRequest())).code());
    EXPECT_EQ("SERVICE_STARTING", THROWN(ApiException, f.account().connect("42")).code());
    EXPECT_EQ("SERVICE_STARTING", THROWN(ApiException, f.account().reconnect(true)).code());
    EXPECT_EQ("SERVICE_STARTING", THROWN(ApiException, f.account().disconnect()).code());
    for (const char* method : {"Authenticate", "Connect", "Reconnect", "Disconnect"}) EXPECT_EQ(1, f.s.count(method));
}

TEST(a_blank_key_never_reaches_the_service) {
    const auto account = [](const char* key) {
        sdk::Options options;
        options.apiKey = key;
        return std::make_unique<sdk::TradeLockerAccount>(options);
    };
    {
        Env env("MRPC_API_KEY", " ");
        EXPECT_EQ("TRIAL", account("  ")->apiKey());
        EXPECT_EQ("tl.mrpc.pro:443", account("")->grpcServer());
    }
    {
        Env env("MRPC_API_KEY", " from-env ");
        EXPECT_EQ("from-env", account("")->apiKey());
        EXPECT_EQ("mine", account(" mine ")->apiKey());
    }
    THROWN(std::invalid_argument, account("a\nb"));
    THROWN(std::invalid_argument, account("k\xc3\xa9y"));
}

TEST(the_connection_id_must_be_a_guid) {
    const auto account = [](const std::string& id) {
        sdk::Options options;
        options.id = id;
        sdk::TradeLockerAccount made(options);
        return made.id();
    };
    EXPECT_EQ(std::string(MY_ID), account(MY_ID));
    EXPECT_EQ("0f8fad5b-d9cb-469f-a165-708677289511", account("0f8fad5bd9cb469fa165708677289511"));  // the spelling of the service
    for (const char* bad : {"not-a-guid", "0f8fad5b-d9cb469fa165708677289511", "0f8fad5b-d9cb-469f-a165-70867728951", "0f8fad5b-d9cb-469f-a165-70867728951g"}) {
        THROWN(std::invalid_argument, account(bad));
    }
}

TEST(the_server_address_is_checked) {
    const auto server = [](const std::string& given) {
        sdk::Options options;
        options.grpcServer = given;
        sdk::TradeLockerAccount made(options);
        return made.grpcServer();
    };
    EXPECT_EQ("h:1", server("h:1"));
    EXPECT_EQ("h:443", server("https://h/"));
    EXPECT_EQ("h:443", server(" h "));
    EXPECT_EQ("127.0.0.1:5", server("http://127.0.0.1:5"));  // no TLS to this computer only
    EXPECT_EQ("localhost:5", server("http://localhost:5/"));
    EXPECT_EQ("[::1]:5", server("http://[::1]:5"));
    EXPECT_EQ("[2001:db8::1]:443", server("[2001:db8::1]"));
    for (const char* bad : {"http://h:1", "http://127.0.0.1.evil.example:1", "http://localhost.evil.example:1", "http://127.0.0.1@h:1", "http://https://h:1", "http://[::2]:1", "[::1", "[]:1", "[g::1]:1", "https://", "h/path", "user@h:1", "h:", ":1", "h:x", "dns:///h:1", "h:1\nx"}) THROWN(std::invalid_argument, server(bad));
}

TEST(the_time_limit_must_be_positive) {
    sdk::Options options;
    options.callTimeout = milliseconds(0);
    THROWN(std::invalid_argument, sdk::TradeLockerAccount(options));
}

TEST(a_closed_account_is_not_opened_again) {
    Fake f;
    f.account().close();
    f.account().close();
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    EXPECT_EQ("CLIENT_CLOSED", THROWN(ApiException, f.account().symbols()).code());
    EXPECT_EQ("CLIENT_CLOSED", THROWN(ApiException, trade(f.account(), "OrderSend")).code());
    EXPECT_EQ("CLIENT_CLOSED", THROWN(ApiException, f.account().authenticate(api::AuthenticationRequest())).code());
    EXPECT_EQ("CLIENT_CLOSED", THROWN(ApiException, f.account().onAccount(handlers)).code());
    EXPECT_EQ(0, f.s.total());
}

// ---------------------------------------------------------------- reads

TEST(reads_are_retried_twice_at_most) {
    Fake f;
    f.s.failReads = 2;
    EXPECT_EQ(1, f.account().symbols().instruments_size());
    EXPECT_EQ(3, f.s.count("Symbols"));
    f.s.failReads = 5;
    f.s.reset();
    EXPECT_EQ("SERVICE_STARTING", THROWN(ApiException, f.account().symbols()).code());
    EXPECT_EQ(3, f.s.count("Symbols"));
}

TEST(a_read_is_retried_on_unavailable_only) {
    Fake f;
    for (const auto status : {grpc::StatusCode::INTERNAL, grpc::StatusCode::UNKNOWN, grpc::StatusCode::DEADLINE_EXCEEDED, grpc::StatusCode::RESOURCE_EXHAUSTED}) {
        f.s.failAll = status;
        f.s.reset();
        EXPECT_EQ(static_cast<int>(status), static_cast<int>(THROWN(ApiException, f.account().symbols()).statusCode()));
        EXPECT_EQ(1, f.s.count("Symbols"));
    }
}

TEST(every_read_reaches_its_method) {
    Fake f;
    auto& a = f.account();
    EXPECT_EQ(std::string(CONNECTION_ID), a.connectByToken().data().id());
    EXPECT_EQ("fake", a.getCapabilities().provider());
    EXPECT_EQ("d1", a.history(api::HistoryRequest()).deals(0).id());
    EXPECT_EQ("connection", a.journal().entries(0).kind());
    EXPECT_EQ("7", a.symbolInfo("7").id());
    EXPECT_EQ("USD", a.requiredMargin(api::RequiredMarginRequest()).currency());
    EXPECT_EQ(1, a.bars(api::BarsRequest()).bars(0).timestamp_ms());
    a.disconnect();
    EXPECT_EQ(1, f.s.count("Disconnect"));
}

TEST(an_empty_answer_to_connect_by_token_is_an_error) {
    Fake f;
    f.s.emptyToken = true;
    EXPECT_EQ("EMPTY_REPLY", THROWN(ApiException, f.account().connectByToken()).code());
}

TEST(reconnect_sends_the_force_flag_only_when_asked) {
    Fake f;
    f.account().reconnect();
    EXPECT(!f.s.last<api::ReconnectRequest>("Reconnect").has_force_reconnection());
    EXPECT(f.account().reconnect(true).data().link_was_recreated());
    EXPECT(f.s.last<api::ReconnectRequest>("Reconnect").force_reconnection());
}

TEST(whole_numbers_keep_every_digit) {
    Fake f;
    EXPECT_EQ(9007199254740993LL, static_cast<long long>(f.account().connect("42", "grant-1").created_ms()));
    api::HistoryRequest request;
    request.set_from_ms(9007199254740993LL);
    f.account().history(request);
    EXPECT_EQ(9007199254740993LL, static_cast<long long>(f.s.last<api::HistoryRequest>("History").from_ms()));
}

TEST(a_missing_price_is_nothing_and_symbols_are_read_once) {
    Fake f;
    const auto quote = f.service().quote("eurusd");
    EXPECT(quote.bid == Decimal("1.10001"));
    EXPECT(!quote.ask);
    f.service().quote("7");
    EXPECT_EQ(1, f.s.count("Symbols"));
    EXPECT_EQ("7", f.s.last<api::SymbolRequest>("Quote").symbol_id());
}

TEST(positions_can_be_filtered_by_symbol) {
    Fake f;
    EXPECT_EQ(std::size_t(3), f.service().positions().size());
    const auto some = f.service().positions("EURUSD");
    EXPECT_EQ(std::size_t(2), some.size());
    EXPECT_EQ("p1", some[0].id());
    EXPECT_EQ("p9", some[1].id());
    EXPECT_EQ("SYMBOL_NOT_FOUND", THROWN(ApiException, f.service().positions("NOPE")).code());
}

// ---------------------------------------------------------------- trading

TEST(a_trade_that_lost_its_answer_is_never_sent_again) {
    Fake f;
    for (const StatusCode status : LOST) {
        f.s.tradeFailure = static_cast<int>(status);
        f.s.reset();
        const auto e = THROWN(TradeOutcomeUnknown, f.sugar().buyMarket("EURUSD", 1000));
        EXPECT_EQ(1, f.s.count("OrderSend"));
        EXPECT_EQ("OrderSend", e.operation());
        EXPECT_EQ("TRADE_OUTCOME_UNKNOWN", e.code());
        EXPECT_EQ(status, e.statusCode());
        EXPECT_EQ(std::string(f.s.last<api::PlaceOrderRequest>("OrderSend").client_request_id()), e.clientRequestId());
        EXPECT_EQ(std::size_t(32), e.clientRequestId().size());
        for (const char c : e.clientRequestId()) EXPECT(std::isxdigit(static_cast<unsigned char>(c)));
        const auto command = f.service().resolveOutcome(e);
        EXPECT(command.has_value());
        EXPECT_EQ(api::COMPLETED, command->state());
        EXPECT_EQ(e.clientRequestId(), std::string(command->client_request_id()));
        EXPECT_EQ("OrderSend", command->operation());
        EXPECT_EQ(1, f.s.count("OrderSend"));
    }
}

TEST(none_of_the_five_trading_calls_is_ever_sent_again) {
    Fake f;
    for (const char* name : TRADES) {
        for (const StatusCode status : LOST) {
            f.s.tradeFailure = static_cast<int>(status);
            f.s.reset();
            const auto e = THROWN(TradeOutcomeUnknown, trade(f.account(), name));
            EXPECT_EQ(std::string(name), e.operation());
            EXPECT_EQ(status, e.statusCode());
            std::this_thread::sleep_for(milliseconds(20));
            EXPECT_EQ(1, f.s.count(name));
            EXPECT_EQ(1, f.s.total());
        }
    }
}

TEST(a_lost_answer_is_also_an_api_exception_with_its_cause) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    f.s.tradeDetail = "SOMETHING_BROKE: details";
    const auto e = THROWN(ApiException, trade(f.account(), "OrderSend"));
    EXPECT_EQ("TRADE_OUTCOME_UNKNOWN", e.code());
    EXPECT_EQ("SOMETHING_BROKE: details", THROWN(TradeOutcomeUnknown, trade(f.account(), "OrderSend")).cause());
}

// What gRPC itself says when the headers of an answer are too big. Only newer versions also name the stream.
TEST(an_answer_with_too_many_headers_is_an_unknown_outcome) {
    for (const char* text : {"received initial metadata size exceeds limit", "received trailing metadata size exceeds hard limit (20000 vs. 16384)", "Header list too large"}) {
        Fake f;
        f.s.tradeFailure = grpc::StatusCode::RESOURCE_EXHAUSTED;
        f.s.tradeDetail = text;
        EXPECT_EQ(std::string(text), THROWN(TradeOutcomeUnknown, trade(f.account(), "OrderSend")).cause());
        EXPECT_EQ(1, f.s.count("OrderSend"));
    }
}

TEST(a_trade_that_timed_out_is_never_sent_again) {
    Fake f;
    f.s.tradeDelayMs = 1500;
    f.account().setCallTimeout(milliseconds(300));
    const auto e = THROWN(TradeOutcomeUnknown, trade(f.account(), "PositionClose"));
    EXPECT_EQ(StatusCode::DEADLINE_EXCEEDED, e.statusCode());
    std::this_thread::sleep_for(milliseconds(100));
    EXPECT_EQ(1, f.s.count("PositionClose"));
}

TEST(a_cancelled_trade_keeps_its_request_id) {
    Fake f;
    f.s.tradeDelayMs = 5000;
    for (const char* name : TRADES) {
        sdk::CancellationToken cancel;
        std::thread stopper([&] {
            mini::until([&] { return f.s.count(name) == 1; });
            cancel.cancel();
        });
        const auto lost = std::async(std::launch::async, [&] { return THROWN(TradeOutcomeUnknown, trade(f.account(), name, cancel)); }).get();
        stopper.join();
        EXPECT_EQ(StatusCode::CANCELLED, lost.statusCode());
        EXPECT_EQ(1, f.s.count(name));
        EXPECT(!lost.clientRequestId().empty());
    }
    EXPECT_EQ(5, f.s.total());
}

TEST(the_request_id_of_a_cancelled_trade_is_the_one_that_was_sent) {
    Fake f;
    f.s.tradeDelayMs = 5000;
    sdk::TradeOptions options;
    std::thread stopper([&] {
        mini::until([&] { return f.s.count("OrderSend") == 1; });
        options.cancel.cancel();
    });
    const auto lost = std::async(std::launch::async, [&] { return THROWN(TradeOutcomeUnknown, f.sugar().buyMarket("EURUSD", 1, options)); }).get();
    stopper.join();
    EXPECT_EQ(std::string(f.s.last<api::PlaceOrderRequest>("OrderSend").client_request_id()), lost.clientRequestId());
}

TEST(a_trade_cancelled_before_it_was_sent_is_not_sent) {
    Fake f;
    sdk::CancellationToken cancel;
    cancel.cancel();
    try {
        trade(f.account(), "OrderSend", cancel);
        EXPECT(false);
    } catch (const TradeOutcomeUnknown&) {
        EXPECT(false);
    } catch (const ApiException& e) {
        EXPECT_EQ("CANCELLED", e.code());
    }
    EXPECT_EQ(0, f.s.count("OrderSend"));
}

TEST(closing_the_account_during_a_trade_is_an_unknown_outcome) {
    Fake f;
    f.s.tradeDelayMs = 5000;
    std::thread closer([&] {
        mini::until([&] { return f.s.count("OrderModify") == 1; });
        f.account().close();
    });
    const auto lost = std::async(std::launch::async, [&] { return THROWN(TradeOutcomeUnknown, trade(f.account(), "OrderModify")); }).get();
    closer.join();
    EXPECT_EQ(std::string(f.s.last<api::ModifyOrderRequest>("OrderModify").client_request_id()), lost.clientRequestId());
    EXPECT_EQ(1, f.s.count("OrderModify"));
}

TEST(a_trade_is_not_sent_again_when_the_server_goes_away) {
    Fake f;
    f.s.tradeDelayMs = 5000;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    std::thread stopper([&] {
        mini::until([&] { return f.s.count("PositionClose") == 1; });
        f.stop();
    });
    const auto lost = std::async(std::launch::async, [&] { return THROWN(TradeOutcomeUnknown, trade(f.account(), "PositionClose")); }).get();
    stopper.join();
    EXPECT_EQ("PositionClose", lost.operation());
    EXPECT_EQ(1, f.s.count("PositionClose"));
}

TEST(an_unknown_execution_is_not_reported_as_finished) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    f.s.commandState = api::EXECUTION_UNKNOWN;
    const auto e = THROWN(TradeOutcomeUnknown, f.sugar().buyMarket("EURUSD", 1));
    const auto command = f.service().resolveOutcome(e, within(1200));
    EXPECT_EQ(api::EXECUTION_UNKNOWN, command->state());
    EXPECT(f.s.count("GetCommand") >= 2);
}

TEST(a_command_state_this_version_does_not_know_is_never_taken_for_a_known_one) {
    Fake f;
    f.s.commandState = 99;
    const auto command = f.service().resolveOutcome(TradeOutcomeUnknown("OrderSend", "request-1", StatusCode::UNAVAILABLE), within(1200));
    EXPECT_EQ(99, static_cast<int>(command->state()));
    EXPECT(f.s.count("GetCommand") >= 2);
}

TEST(resolve_outcome_waits_for_a_late_record_and_returns_nothing_without_one) {
    Fake f;
    const TradeOutcomeUnknown lost("OrderSend", "request-1", StatusCode::UNAVAILABLE);
    f.s.commandMissing = 2;
    EXPECT_EQ(api::COMPLETED, f.service().resolveOutcome(lost)->state());
    EXPECT_EQ(3, f.s.count("GetCommand"));
    f.s.commandMissing = 99;
    EXPECT(!f.service().resolveOutcome(lost));  // only after a late record had some seconds to appear
    EXPECT_EQ(0, f.s.count("OrderSend"));
}

TEST(resolve_outcome_can_be_cancelled_and_reports_other_errors) {
    Fake f;
    const TradeOutcomeUnknown lost("OrderSend", "request-1", StatusCode::UNAVAILABLE);
    f.s.commandMissing = 99;
    sdk::WaitOptions cancelled;
    cancelled.cancel.cancel();
    const auto e = THROWN(ApiException, f.service().resolveOutcome(lost, cancelled));
    EXPECT_EQ("TRADE_OUTCOME_UNKNOWN", e.code());
    EXPECT_EQ("request-1", e.clientRequestId());
    f.s.failAll = grpc::StatusCode::PERMISSION_DENIED;
    EXPECT_EQ(StatusCode::PERMISSION_DENIED, THROWN(TradeOutcomeUnknown, f.service().resolveOutcome(lost)).statusCode());
}

TEST(a_refused_trade_is_an_ordinary_error) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::PERMISSION_DENIED;
    f.s.tradeDetail = "API_KEY_READ_ONLY: no trading";
    try {
        f.sugar().sellMarket("EURUSD", 1);
        EXPECT(false);
    } catch (const TradeOutcomeUnknown&) {
        EXPECT(false);
    } catch (const ApiException& e) {
        EXPECT_EQ("API_KEY_READ_ONLY", e.code());
    }
    EXPECT_EQ(1, f.s.count("OrderSend"));
    f.s.tradeFailure = grpc::StatusCode::UNIMPLEMENTED;  // a real refusal has a REASON
    f.s.tradeDetail = "NOT_SUPPORTED: no";
    try {
        trade(f.account(), "OrderSend");
        EXPECT(false);
    } catch (const TradeOutcomeUnknown&) {
        EXPECT(false);
    } catch (const ApiException& e) {
        EXPECT_EQ("NOT_SUPPORTED", e.code());
        EXPECT_EQ(std::size_t(32), e.clientRequestId().size());
    }
}

TEST(orders_carry_exact_decimals_and_the_callers_request_id) {
    Fake f;
    sdk::TradeOptions options;
    options.clientRequestId = "my-request-1";
    f.service().order("eurusd", "buy", "limit", "1000.5", "1.00001", "0.00001", std::nullopt, options);
    const auto o = f.s.last<api::PlaceOrderRequest>("OrderSend");
    EXPECT_EQ("7", o.symbol_id());
    EXPECT_EQ("buy", o.side());
    EXPECT_EQ("limit", o.type());
    EXPECT_EQ("1000.5", o.quantity().value());
    EXPECT_EQ("1.00001", o.price().value());
    EXPECT_EQ("0.00001", o.stop_loss().value());
    EXPECT_EQ("my-request-1", o.client_request_id());
    EXPECT(!o.has_take_profit());
}

TEST(bad_orders_are_refused_before_anything_is_sent) {
    Fake f;
    auto& s = f.service();
    THROWN(std::invalid_argument, s.order("EURUSD", "long", "market", 1));
    THROWN(std::invalid_argument, s.order("EURUSD", "buy", "later", 1));
    THROWN(std::invalid_argument, s.order("EURUSD", "buy", "limit", 1));
    for (const char* quantity : {"0", "0.00", "-1", "-0", "", "1e3", "1,5", " 1", "+1", "NaN", ".5", "5.", "0x10", "inf", "1 ", "--1", "-"}) {
        THROWN(std::invalid_argument, s.order("EURUSD", "buy", "market", quantity));
    }
    const std::string longId(101, 'a');
    for (const std::string& id : {std::string("short"), std::string("has spaces in it"), longId, std::string("caf\xc3\xa9-1234567")}) {
        sdk::TradeOptions options;
        options.clientRequestId = id;
        THROWN(std::invalid_argument, s.order("EURUSD", "buy", "market", 1, std::nullopt, std::nullopt, std::nullopt, options));
        THROWN(std::invalid_argument, f.sugar().close("p1", options));
    }
    EXPECT_EQ("SYMBOL_NOT_FOUND", THROWN(ApiException, s.order("NOPE", "buy", "market", 1)).code());
    THROWN(std::invalid_argument, s.order("", "buy", "market", 1));
    THROWN(std::invalid_argument, s.order("EURUSD", "buy", "market", 1, "1.1"));  // a market order has no price
    for (const char* price : {"0", "-1.1"}) {
        THROWN(std::invalid_argument, s.order("EURUSD", "buy", "limit", 1, price));
        THROWN(std::invalid_argument, s.order("EURUSD", "buy", "limit", 1, "1.1", price));
        THROWN(std::invalid_argument, s.order("EURUSD", "buy", "limit", 1, "1.1", std::nullopt, price));
        THROWN(std::invalid_argument, f.sugar().protect("p1", price));
        THROWN(std::invalid_argument, f.sugar().protect("p1", std::nullopt, price));
        THROWN(std::invalid_argument, f.sugar().close("p1", price));
    }
    THROWN(std::invalid_argument, f.sugar().clearProtection(""));
    THROWN(std::invalid_argument, f.sugar().clearProtection("p1", false, false));
    THROWN(std::invalid_argument, f.sugar().close(""));
    THROWN(std::invalid_argument, f.sugar().protect("p1", std::nullopt));
    THROWN(std::invalid_argument, f.sugar().protect("", "1.1"));
    for (const char* name : TRADES) EXPECT_EQ(0, f.s.count(name));
}

TEST(bad_raw_requests_are_refused_before_anything_is_sent) {
    Fake f;
    auto& a = f.account();
    api::PlaceOrderRequest good;
    good.set_symbol_id("7");
    good.set_side("buy");
    good.set_type("limit");
    *good.mutable_quantity() = sdk::dec(1);
    *good.mutable_price() = sdk::dec("1.1");
    const auto refused = [&](void (*change)(api::PlaceOrderRequest&)) {
        auto request = good;
        change(request);
        THROWN(std::invalid_argument, a.orderSend(request));
    };
    refused([](api::PlaceOrderRequest& r) { r.clear_symbol_id(); });
    refused([](api::PlaceOrderRequest& r) { r.clear_quantity(); });
    refused([](api::PlaceOrderRequest& r) { r.clear_price(); });
    refused([](api::PlaceOrderRequest& r) { r.set_type("market"); });  // it still has a price
    refused([](api::PlaceOrderRequest& r) { r.mutable_quantity()->set_value("1e3"); });
    refused([](api::PlaceOrderRequest& r) { r.mutable_quantity()->set_value("0"); });
    refused([](api::PlaceOrderRequest& r) { r.mutable_price()->set_value("1,1"); });
    refused([](api::PlaceOrderRequest& r) { r.mutable_stop_loss()->set_value("-1"); });
    refused([](api::PlaceOrderRequest& r) { r.mutable_take_profit()->set_value("0"); });
    THROWN(std::invalid_argument, a.orderCancel(api::CancelOrderRequest()));
    api::ModifyOrderRequest change;
    THROWN(std::invalid_argument, a.orderModify(change));
    change.set_order_id("o1");
    change.mutable_price()->set_value("-1");
    THROWN(std::invalid_argument, a.orderModify(change));
    change.clear_price();
    change.mutable_stop_loss()->mutable_value()->set_value("0");
    THROWN(std::invalid_argument, a.orderModify(change));
    api::ClosePositionRequest close;
    close.set_position_id("p1");
    THROWN(std::invalid_argument, a.positionClose(close));  // the service needs a quantity
    close.clear_position_id();
    *close.mutable_quantity() = sdk::dec(1);
    THROWN(std::invalid_argument, a.positionClose(close));
    api::ModifyPositionRequest protect;
    THROWN(std::invalid_argument, a.positionModify(protect));
    protect.set_position_id("p1");
    protect.mutable_take_profit()->mutable_value()->set_value("-1");
    THROWN(std::invalid_argument, a.positionModify(protect));
    THROWN(std::invalid_argument, a.connect("", "grant-1"));
    THROWN(std::invalid_argument, a.symbolInfo(""));
    THROWN(std::invalid_argument, a.quote(""));
    EXPECT_EQ(0, f.s.total());
}

TEST(a_quote_stream_takes_1_to_20_symbols) {
    Fake f;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    THROWN(std::invalid_argument, f.account().onQuotes({}, handlers));
    THROWN(std::invalid_argument, f.account().onQuotes(std::vector<std::string>(21, "7"), handlers));
    THROWN(std::invalid_argument, f.account().onQuotes({"7", ""}, handlers));
    EXPECT_EQ(0, f.s.total());
    auto stream = f.account().onQuotes(std::vector<std::string>(20, "7"), handlers);
    EXPECT(mini::until([&] { return f.s.count("OnQuotes") == 1; }));
}

TEST(plaintext_works_to_this_computer) {
    Fake f;
    sdk::Options options;
    options.grpcServer = "http://" + f.address();
    sdk::TradeLockerAccount account(options);
    EXPECT_EQ("fake", account.getCapabilities().provider());
}

TEST(request_ids_of_every_allowed_length_are_sent) {
    Fake f;
    for (const std::string& id : {std::string(8, 'a'), std::string(100, 'Z'), std::string("A-Z_a-z_0-9")}) {
        api::CancelOrderRequest request;
        request.set_client_request_id(id);
        request.set_order_id("o1");
        f.account().orderCancel(request);
        EXPECT_EQ(id, std::string(f.s.last<api::CancelOrderRequest>("OrderCancel").client_request_id()));
    }
}

TEST(the_callers_request_is_not_changed) {
    Fake f;
    api::CancelOrderRequest request;
    request.set_order_id("o1");
    const std::string first(f.account().orderCancel(request).client_request_id());
    const std::string second(f.account().orderCancel(request).client_request_id());
    EXPECT_EQ("", request.client_request_id());
    EXPECT(first != second);
    EXPECT_EQ(2, f.s.count("OrderCancel"));
}

TEST(sugar_sends_what_its_name_says) {
    Fake f;
    auto& s = f.sugar();
    const auto sent = [&](const char* side, const char* type) {
        const auto o = f.s.last<api::PlaceOrderRequest>("OrderSend");
        EXPECT_EQ(std::string(side), std::string(o.side()));
        EXPECT_EQ(std::string(type), std::string(o.type()));
        EXPECT_EQ(std::string(type) != "market", o.has_price());
    };
    s.buyMarket("EURUSD", 1);
    sent("buy", "market");
    s.sellMarket("EURUSD", 1);
    sent("sell", "market");
    s.buyLimit("EURUSD", 1, "1.1");
    sent("buy", "limit");
    s.sellLimit("EURUSD", 1, "1.1");
    sent("sell", "limit");
    s.buyStop("EURUSD", 1, "1.1");
    sent("buy", "stop");
    sdk::TradeOptions options;
    options.clientRequestId = "request-42";
    s.sellStop("EURUSD", 10, "1.02", std::nullopt, "1.01", options);
    sent("sell", "stop");
    const auto o = f.s.last<api::PlaceOrderRequest>("OrderSend");
    EXPECT_EQ("1.01", o.take_profit().value());
    EXPECT(!o.has_stop_loss());
    EXPECT_EQ("request-42", o.client_request_id());
}

TEST(protect_and_close_send_only_what_was_given) {
    Fake f;
    f.sugar().protect("p1", std::nullopt, "1.2");
    auto modify = f.s.last<api::ModifyPositionRequest>("PositionModify");
    EXPECT_EQ("p1", modify.position_id());
    EXPECT_EQ("1.2", modify.take_profit().value().value());
    EXPECT(!modify.has_stop_loss());
    f.sugar().protect("p1", "1.05");
    modify = f.s.last<api::ModifyPositionRequest>("PositionModify");
    EXPECT_EQ("1.05", modify.stop_loss().value().value());
    EXPECT(!modify.has_take_profit());
    f.sugar().close("p1", 500);
    EXPECT_EQ("500", f.s.last<api::ClosePositionRequest>("PositionClose").quantity().value());
    EXPECT_EQ(0, f.s.count("OpenedOrders"));
}

TEST(close_without_units_sends_the_size_of_the_position_as_it_is) {
    Fake f;
    f.sugar().close("p9");
    f.sugar().close("p2");
    EXPECT_EQ(std::size_t(2), f.s.closed.size());
    EXPECT_EQ("p9 1000.50", f.s.closed[0]);
    EXPECT_EQ("p2 0.00000001", f.s.closed[1]);
}

TEST(closing_an_unknown_position_sends_nothing) {
    Fake f;
    EXPECT_EQ("POSITION_NOT_FOUND", THROWN(ApiException, f.sugar().close("gone")).code());
    EXPECT_EQ(0, f.s.count("PositionClose"));
}

TEST(clear_protection_removes_what_was_asked) {
    Fake f;
    f.sugar().clearProtection("p1");
    auto sent = f.s.last<api::ModifyPositionRequest>("PositionModify");
    EXPECT_EQ("p1", sent.position_id());
    EXPECT(sent.stop_loss().clear() && sent.take_profit().clear());
    f.sugar().clearProtection("p1", true, false);
    sent = f.s.last<api::ModifyPositionRequest>("PositionModify");
    EXPECT(sent.stop_loss().clear() && !sent.has_take_profit());
    f.sugar().clearProtection("p1", false, true);
    sent = f.s.last<api::ModifyPositionRequest>("PositionModify");
    EXPECT(!sent.has_stop_loss() && sent.take_profit().clear());
}

TEST(close_all_stops_after_an_unknown_outcome) {
    Fake f;
    const auto all = f.sugar().closeAll();
    EXPECT_EQ(std::size_t(3), all.size());
    for (const auto& one : all) EXPECT(one.attempted && one.command && !one.error && !one.outcomeUnknown && one.clientRequestId == one.command->client_request_id());
    EXPECT_EQ("p1 7", f.s.closed.at(0));  // each with its own size
    EXPECT_EQ("p2 0.00000001", f.s.closed.at(1));
    EXPECT_EQ("p9 1000.50", f.s.closed.at(2));
    EXPECT_EQ(std::size_t(2), f.sugar().closeAll("EURUSD").size());
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    f.s.reset();
    const auto some = f.sugar().closeAll();
    EXPECT_EQ(std::size_t(3), some.size());
    EXPECT(some[0].attempted && some[0].outcomeUnknown && some[0].error && !some[1].attempted && !some[2].attempted);
    EXPECT_EQ("TRADE_OUTCOME_UNKNOWN", some[0].error->code());
    EXPECT_EQ(1, f.s.count("PositionClose"));
}

// ---------------------------------------------------------------- streams

TEST(a_stream_reconnects_when_the_service_is_briefly_away) {
    Fake f;
    f.s.failStreams = 1;
    std::vector<std::string> seen, lost;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent& e) { seen.push_back(std::to_string(e.sequence()) + " " + std::string(e.quote().symbol_id())); };
    handlers.onReconnect = [&](const sdk::StreamReconnect& r) { lost.push_back(r.stream + " " + r.reason.code()); };
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return stream.reconnects() == 2; }));
    stream.cancel();
    stream.wait();
    EXPECT(seen.size() >= 2);
    EXPECT_EQ("1 7", seen[0]);
    EXPECT_EQ("1 7", seen[1]);
    EXPECT_EQ("OnQuotes SERVICE_STARTING", lost.at(0));
    EXPECT_EQ("OnQuotes STREAM_ENDED", lost.at(1));
}

TEST(a_stream_that_ends_normally_subscribes_again) {
    Fake f;
    std::atomic<int> events{0}, told{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    handlers.onReconnect = [&](const sdk::StreamReconnect& r) {
        if (r.reason.code() == "STREAM_ENDED" && r.reason.statusCode() == StatusCode::OK && r.wait == milliseconds(500)) ++told;
    };
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return events >= 3; }));
    EXPECT(f.s.count("OnQuotes") >= 3);
    EXPECT(told >= 2);
    stream.cancel();
    stream.wait();  // a cancelled stream just ends
}

TEST(a_stream_stops_on_a_real_error) {
    Fake f;
    int events = 0;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    auto stream = f.account().onTrade(handlers);
    EXPECT_EQ("INSUFFICIENT_FUNDS", THROWN(ApiException, stream.wait()).code());
    EXPECT_EQ(0, events);
    EXPECT_EQ(1, f.s.count("OnTrade"));
}

TEST(a_stream_can_be_stopped_by_the_caller) {
    Fake f;
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent& e) {
        if (e.kind() == "account") ++events;
    };
    auto stream = f.account().onAccount(handlers);
    EXPECT(mini::until([&] { return events >= 3; }));
    EXPECT(!stream.waitFor(milliseconds(1)));
    stream.cancel();
    stream.cancel();
    stream.wait();
    const int after = events;
    EXPECT(mini::until([&] { return f.s.streamsEnded == 1; }));
    EXPECT_EQ(after, events.load());
    EXPECT_EQ(1, f.s.count("OnAccount"));
}

TEST(a_stream_can_be_stopped_from_its_own_handler) {
    Fake f;
    std::atomic<int> events{0};
    std::promise<sdk::Stream*> where;
    auto known = where.get_future().share();
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) {
        ++events;
        THROWN(std::logic_error, known.get()->wait());
        known.get()->cancel();
    };
    auto stream = f.account().onAccount(handlers);
    where.set_value(&stream);
    stream.wait();
    EXPECT_EQ(1, events.load());
}

TEST(destroying_a_stream_ends_it_on_the_server) {
    Fake f;
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    {
        auto first = f.account().onAccount(handlers);
        EXPECT(mini::until([&] { return events >= 1; }));
        first = f.account().onAccount(handlers);  // replacing a stream ends the old one
        EXPECT(mini::until([&] { return f.s.streamsEnded == 1; }));
        EXPECT(mini::until([&] { return f.s.count("OnAccount") == 2; }));  // a stream that never reached the service cannot end there
    }
    EXPECT(mini::until([&] { return f.s.streamsEnded == 2; }));
}

TEST(closing_the_account_ends_its_streams) {
    Fake f;
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    auto stream = f.account().onAccount(handlers);
    EXPECT(mini::until([&] { return events >= 1; }));
    f.account().close();
    stream.wait();
    EXPECT(mini::until([&] { return f.s.streamsEnded == 1; }));
}

TEST(a_stream_waiting_to_reconnect_can_be_stopped_at_once) {
    Fake f;
    f.s.failStreams = 1000;
    std::atomic<int> lost{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    handlers.onReconnect = [&](const sdk::StreamReconnect&) { ++lost; };
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return lost >= 1; }));
    const auto before = std::chrono::steady_clock::now();
    stream.cancel();
    stream.wait();
    EXPECT(std::chrono::steady_clock::now() - before < milliseconds(400));
}

TEST(an_exception_in_a_handler_ends_the_stream_and_reaches_the_caller) {
    Fake f;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) { throw std::runtime_error("mine"); };
    auto stream = f.account().onAccount(handlers);
    EXPECT_EQ("mine", std::string(THROWN(std::runtime_error, stream.wait()).what()));
    EXPECT(mini::until([&] { return f.s.streamsEnded == 1; }));
    THROWN(std::invalid_argument, f.account().onAccount({}));
}

// ---------------------------------------------------------------- one operation, one connection

TEST(symbols_belong_to_a_connection) {
    Fake f;
    f.account().connect("42", "grant-1");
    f.sugar().buyMarket("EURUSD", 1000);
    EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
    f.account().connect("2002");
    f.sugar().buyMarket("EURUSD", 1000);
    EXPECT_EQ("41", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());  // 7 is gold on this account
    EXPECT_EQ(f.account().id(), f.s.headersOf("OrderSend").id);
    EXPECT_EQ(2, f.s.count("Symbols"));
    // positions of a symbol use the list of the same connection
    EXPECT_EQ(std::size_t(0), f.service().positions("EURUSD").size());
    EXPECT_EQ(std::size_t(2), f.service().positions("XAUUSD").size());
    EXPECT_EQ(std::size_t(2), f.service().positions("EURUSD", f.account().connectionIds().at(0)).size());
}

TEST(an_order_never_moves_to_a_connection_made_meanwhile) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string first = f.account().id();
    f.s.symbolsDelayMs = 400;
    auto order = std::async(std::launch::async, [&] { return f.sugar().buyMarket("EURUSD", 1000); });
    EXPECT(mini::until([&] { return f.s.count("Symbols") == 1; }));
    f.account().connect("2002");
    order.get();
    EXPECT_EQ(first, f.s.headersOf("OrderSend").id);
    EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
    EXPECT(f.account().id() != first);
}

TEST(a_helper_never_moves_to_a_connection_made_meanwhile) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string first = f.account().id();
    f.s.onTrade = [&](const std::string&, int nth, api::Command*) {
        if (nth == 1) f.account().connect("2002");  // another thread switches accounts between two closes
        return grpc::Status::OK;
    };
    EXPECT_EQ(std::size_t(3), f.sugar().closeAll().size());
    for (const auto& id : f.s.idsOf("PositionClose")) EXPECT_EQ(first, id);
    EXPECT_EQ(std::size_t(3), f.s.idsOf("PositionClose").size());
}

TEST(a_retried_read_stays_on_its_connection) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string first = f.account().id();
    f.s.failReads = 2;
    auto read = std::async(std::launch::async, [&] { return f.account().symbols(); });
    EXPECT(mini::until([&] { return f.s.count("Symbols") == 1; }));
    f.account().connect("2002");
    read.get();
    EXPECT_EQ(std::size_t(3), f.s.idsOf("Symbols").size());
    for (const auto& id : f.s.idsOf("Symbols")) EXPECT_EQ(first, id);
}

TEST(a_stream_stays_on_its_connection) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string first = f.account().id();
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return f.s.count("OnQuotes") == 1; }));
    f.account().connect("2002");
    EXPECT(mini::until([&] { return f.s.count("OnQuotes") >= 3; }));
    for (const auto& id : f.s.idsOf("OnQuotes")) EXPECT_EQ(first, id);
}

TEST(a_call_can_name_its_connection) {
    Fake f;
    f.account().connect("42", "grant-1");
    f.account().accountSummary("other-connection");
    EXPECT_EQ("other-connection", f.s.headersOf("AccountSummary").id);
    f.account().getCommand("OrderSend", "request-1", "other-connection");
    EXPECT_EQ("other-connection", f.s.headersOf("GetCommand").id);
    sdk::TradeOptions options;
    options.connectionId = "other-connection";
    f.sugar().close("p1", 5, options);
    EXPECT_EQ("other-connection", f.s.headersOf("PositionClose").id);
    THROWN(std::invalid_argument, f.account().accountSummary("a\nb"));
}

TEST(symbol_names_must_be_clear) {
    Fake f;
    f.s.symbols = {{"16", "Dup"}, {"17", "DUP"}, {"1", "US30"}, {"2", "US30"}, {"EURUSD", "other"}, {"7", "EURUSD"}, {"3", "Eur.Chf"}};
    EXPECT_EQ("16", f.service().symbol("Dup").id());
    EXPECT_EQ("17", f.service().symbol("DUP").id());
    const auto e = THROWN(ApiException, f.sugar().buyMarket("dup", 1));
    EXPECT_EQ("SYMBOL_AMBIGUOUS", e.code());
    EXPECT_EQ(std::size_t(32), e.clientRequestId().size());
    EXPECT_EQ("SYMBOL_AMBIGUOUS", THROWN(ApiException, f.service().symbol("US30")).code());
    EXPECT_EQ("7", f.service().symbol("EURUSD").id());  // a name wins over an id
    EXPECT_EQ("other", f.service().symbolById("EURUSD").name());
    EXPECT_EQ("3", f.service().symbol("eur.chf").id());
    EXPECT_EQ("17", f.service().symbol("17").id());
    EXPECT_EQ("SYMBOL_NOT_FOUND", THROWN(ApiException, f.service().symbolById("Dup")).code());
    EXPECT_EQ(0, f.s.count("OrderSend"));
}

TEST(a_missing_symbol_is_looked_up_once_more_and_an_empty_list_is_not_kept) {
    Fake f;
    f.s.emptySymbols = 1;
    EXPECT_EQ("SYMBOL_NOT_FOUND", THROWN(ApiException, f.service().symbol("EURUSD")).code());
    EXPECT_EQ("7", f.service().symbol("EURUSD").id());
    EXPECT_EQ(2, f.s.count("Symbols"));
    f.s.symbols.push_back({"9", "NEWONE"});
    EXPECT_EQ("9", f.service().symbol("NEWONE").id());  // the kept list is older than the symbol
    EXPECT_EQ(3, f.s.count("Symbols"));
    EXPECT_EQ("SYMBOL_NOT_FOUND", THROWN(ApiException, f.service().symbol("NOPE")).code());
    EXPECT_EQ(4, f.s.count("Symbols"));
}

// ---------------------------------------------------------------- waiting for the result of a trade

TEST(wait_for_result_asks_until_the_state_is_final) {
    Fake f;
    f.s.commandStates = {api::ACCEPTED, api::DISPATCHING, api::SUBMITTED, api::EXECUTION_UNKNOWN, api::COMPLETED};
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    EXPECT_EQ(api::SUBMITTED, command.state());
    EXPECT_EQ(api::COMPLETED, f.service().waitForResult(command).state());
    EXPECT_EQ(5, f.s.count("GetCommand"));
    EXPECT_EQ(1, f.s.count("OrderSend"));
    for (const auto state : {api::COMPLETED, api::REJECTED, api::EXPIRED_BEFORE_DISPATCH}) {
        f.s.reset();
        f.s.tradeState = state;
        EXPECT_EQ(state, f.service().waitForResult(f.sugar().buyMarket("EURUSD", 1)).state());
        EXPECT_EQ(0, f.s.count("GetCommand"));
    }
}

TEST(wait_for_result_goes_on_through_a_busy_or_absent_service) {
    Fake f;
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    struct Trouble {
        int code;
        const char* detail;
    };
    for (const Trouble trouble : {Trouble{grpc::StatusCode::UNAVAILABLE, ""}, Trouble{grpc::StatusCode::DEADLINE_EXCEEDED, ""}, Trouble{grpc::StatusCode::FAILED_PRECONDITION, "RATE_LIMITED"}}) {
        f.s.failCommands = 2;
        f.s.failCommandsCode = trouble.code;
        f.s.failCommandsDetail = trouble.detail;
        EXPECT_EQ(api::COMPLETED, f.service().waitForResult(command).state());
    }
    f.s.failCommands = 1;
    f.s.failCommandsCode = grpc::StatusCode::PERMISSION_DENIED;
    f.s.failCommandsDetail = "API_KEY_INVALID: no";
    const auto e = THROWN(TradeOutcomeUnknown, f.service().waitForResult(command));  // the question was refused, not the order
    EXPECT_EQ("API_KEY_INVALID: API_KEY_INVALID: no", e.cause());
    EXPECT_EQ(StatusCode::PERMISSION_DENIED, e.statusCode());
    EXPECT_EQ(std::string(command.client_request_id()), e.clientRequestId());
}

TEST(wait_for_result_never_claims_success_when_the_time_is_over) {
    Fake f;
    f.s.commandState = api::SUBMITTED;
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    EXPECT_EQ(api::SUBMITTED, f.service().waitForResult(command, within(700)).state());
    f.s.commandState = api::EXECUTION_UNKNOWN;
    EXPECT_EQ(api::EXECUTION_UNKNOWN, f.service().waitForResult(command, within(700)).state());
    f.s.failCommands = 1000;
    f.s.failCommandsCode = grpc::StatusCode::UNAVAILABLE;
    EXPECT_EQ(api::SUBMITTED, f.service().waitForResult(command, within(700)).state());  // nobody could be asked: the state it had
    THROWN(ApiException, f.service().waitForResult("OrderSend", "request-1", within(700)));
}

TEST(wait_for_result_does_not_wait_for_a_resting_order) {
    Fake f;
    f.s.commandState = api::SUBMITTED;
    f.s.commandOrderId = "o7";
    const auto before = std::chrono::steady_clock::now();
    EXPECT_EQ("o7", f.service().waitForResult(f.sugar().buyLimit("EURUSD", 1, "1.1")).order_id());
    EXPECT_EQ("o7", f.service().waitForResult(f.sugar().sellStop("EURUSD", 1, "1.1")).order_id());
    EXPECT(std::chrono::steady_clock::now() - before < milliseconds(5000));
    EXPECT_EQ(api::SUBMITTED, f.service().waitForResult(f.sugar().buyMarket("EURUSD", 1), within(600)).state());
    EXPECT(f.s.count("GetCommand") >= 4);  // a market order is asked about again
}

TEST(wait_and_resolve_ask_on_the_connection_of_the_trade) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string first = f.account().id();
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    const auto lost = THROWN(TradeOutcomeUnknown, f.sugar().buyMarket("EURUSD", 1));
    EXPECT_EQ(first, lost.connectionId());
    EXPECT(std::string(lost.what()).find(first) == std::string::npos);  // the id is private
    f.account().connect("42");  // a new id
    EXPECT(f.account().id() != first);
    f.service().waitForResult(command);
    f.service().waitForResult("OrderSend", std::string(command.client_request_id()));
    f.service().resolveOutcome(lost);
    f.service().resolveOutcome(command);
    EXPECT_EQ(std::size_t(4), f.s.idsOf("GetCommand").size());
    for (const auto& id : f.s.idsOf("GetCommand")) EXPECT_EQ(first, id);
    EXPECT_EQ(first, *f.account().connectionOf("OrderSend", lost.clientRequestId()));
    EXPECT(!f.account().connectionOf("OrderSend", "unknown-request"));
}

TEST(resolve_outcome_throws_the_lost_trade_again_when_the_service_cannot_be_reached) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    const auto lost = THROWN(TradeOutcomeUnknown, f.sugar().buyMarket("EURUSD", 1));
    f.s.failCommands = 1000;
    f.s.failCommandsCode = grpc::StatusCode::UNAVAILABLE;
    const auto again = THROWN(TradeOutcomeUnknown, f.service().resolveOutcome(lost, within(800)));
    EXPECT_EQ(lost.clientRequestId(), again.clientRequestId());
    EXPECT_EQ("OrderSend", again.operation());
    f.s.failCommands = 2;  // away for a moment only
    EXPECT_EQ(api::COMPLETED, f.service().resolveOutcome(lost)->state());
    f.s.failCommands = 1;
    f.s.failCommandsCode = grpc::StatusCode::NOT_FOUND;
    f.s.failCommandsDetail = "TERMINAL_INSTANCE_NOT_FOUND: gone";  // not "no record": the connection is unknown
    const auto refused = THROWN(TradeOutcomeUnknown, f.service().resolveOutcome(lost));
    EXPECT_EQ(lost.clientRequestId(), refused.clientRequestId());
    EXPECT(refused.cause().find("TERMINAL_INSTANCE_NOT_FOUND") == 0);
}

TEST(resolve_outcome_takes_a_command_too) {
    Fake f;
    f.s.tradeState = api::EXECUTION_UNKNOWN;
    f.s.commandStates = {api::EXECUTION_UNKNOWN, api::COMPLETED};
    EXPECT_EQ(api::COMPLETED, f.service().resolveOutcome(f.sugar().buyMarket("EURUSD", 1))->state());
    THROWN(std::invalid_argument, f.service().resolveOutcome(api::Command()));
    THROWN(std::invalid_argument, f.service().waitForResult(api::Command()));
}

TEST(market_and_wait_finds_the_position_and_its_real_size) {
    Fake f;
    f.s.positions.clear();
    f.s.commandStates = {api::SUBMITTED, api::COMPLETED};
    f.s.commandPositionId = "p77";  // only half was filled
    f.s.onTrade = [&](const std::string&, int, api::Command* reply) {
        reply->clear_position_id();
        std::lock_guard<std::mutex> lock(f.s.mutex);
        f.s.positions.push_back(position("p77", "7", "500"));
        f.s.positions.push_back(position("p78", "8", "3"));          // another symbol
        f.s.positions.push_back(position("p79", "7", "4", "sell"));  // the other side
        return grpc::Status::OK;
    };
    const auto bought = f.sugar().buyMarketAndWait("EURUSD", 1000);
    EXPECT_EQ(api::COMPLETED, bought.command.state());
    EXPECT(bought.position.has_value());
    EXPECT_EQ("p77", bought.position->id());
    EXPECT_EQ("500", bought.position->quantity().value());
    EXPECT_EQ("", bought.note);
    EXPECT_EQ(1, f.s.count("OrderSend"));
}

TEST(market_and_wait_uses_the_position_id_when_there_is_one) {
    Fake f;
    f.s.tradeState = api::COMPLETED;
    EXPECT_EQ("1000.50", f.sugar().sellMarketAndWait("EURUSD", 1000).position->quantity().value());  // p9
    EXPECT_EQ("sell", f.s.last<api::PlaceOrderRequest>("OrderSend").side());
}

TEST(market_and_wait_says_so_when_there_is_no_position) {
    Fake f;
    f.s.tradeState = api::COMPLETED;
    f.s.onTrade = [](const std::string&, int, api::Command* reply) {
        reply->clear_position_id();
        return grpc::Status::OK;
    };
    const auto nothing = f.sugar().buyMarketAndWait("EURUSD", 1000);
    EXPECT(!nothing.position);
    EXPECT(nothing.note.find("check") != std::string::npos);
    f.s.tradeState = api::REJECTED;
    EXPECT(f.sugar().buyMarketAndWait("EURUSD", 1000).note.find("REJECTED") != std::string::npos);
}

TEST(market_and_wait_asks_about_a_lost_answer_and_never_sends_twice) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    EXPECT_EQ(api::COMPLETED, f.sugar().buyMarketAndWait("EURUSD", 1000).command.state());
    EXPECT_EQ(1, f.s.count("OrderSend"));
    f.s.failCommands = 1000;
    f.s.failCommandsCode = grpc::StatusCode::PERMISSION_DENIED;  // an error while asking is not a refusal of the order
    f.s.failCommandsDetail = "API_KEY_INVALID: no";
    THROWN(TradeOutcomeUnknown, f.sugar().buyMarketAndWait("EURUSD", 1000));
    EXPECT_EQ(2, f.s.count("OrderSend"));
    f.s.tradeFailure = 0;  // the order was accepted; then the result cannot be read
    const auto accepted = THROWN(sdk::MarketStopped, f.sugar().buyMarketAndWait("EURUSD", 1000));
    EXPECT_EQ(api::SUBMITTED, accepted.result().command.state());
    EXPECT(accepted.cause().find("API_KEY_INVALID") != std::string::npos);
    EXPECT_EQ(3, f.s.count("OrderSend"));
}

TEST(close_all_keeps_every_result) {
    Fake f;
    f.s.onTrade = [](const std::string&, int nth, api::Command* reply) {
        if (nth == 1) reply->set_state(api::REJECTED);
        if (nth == 2) return failure(grpc::StatusCode::FAILED_PRECONDITION, "MARKET_CLOSED: later");
        return grpc::Status::OK;
    };
    auto results = f.sugar().closeAll();
    EXPECT_EQ(std::size_t(3), results.size());
    EXPECT_EQ(api::REJECTED, results[0].command->state());
    EXPECT_EQ("MARKET_CLOSED", results[1].error->code());
    EXPECT_EQ(results[1].clientRequestId, results[1].error->clientRequestId());
    EXPECT(results[2].attempted && results[2].command);  // a refusal does not stop the rest
    f.s.reset();
    f.s.onTrade = [](const std::string&, int nth, api::Command* reply) {
        if (nth == 2) reply->set_state(api::EXECUTION_UNKNOWN);
        return grpc::Status::OK;
    };
    results = f.sugar().closeAll();
    EXPECT(results[0].command && results[1].command && results[1].outcomeUnknown);
    EXPECT(!results[2].attempted && results[2].clientRequestId.empty());
    EXPECT_EQ("p9", results[2].positionId);
    EXPECT_EQ(2, f.s.count("PositionClose"));
}

TEST(every_exception_of_a_trade_carries_its_request_id_and_connection) {
    Fake f;
    f.account().connect("42", "grant-1");
    f.s.tradeFailure = grpc::StatusCode::FAILED_PRECONDITION;
    f.s.tradeDetail = "MARKET_CLOSED: later";
    for (const char* name : TRADES) {
        const auto e = THROWN(ApiException, trade(f.account(), name));
        EXPECT_EQ(std::size_t(32), e.clientRequestId().size());
        EXPECT_EQ(f.account().id(), e.connectionId());
    }
    sdk::TradeOptions options;
    options.clientRequestId = "my-request-1";
    EXPECT_EQ("my-request-1", THROWN(ApiException, f.sugar().buyMarket("NOPE", 1, options)).clientRequestId());
    EXPECT_EQ("my-request-1", THROWN(ApiException, f.sugar().close("gone", options)).clientRequestId());
    f.account().close();
    EXPECT_EQ("my-request-1", THROWN(ApiException, f.sugar().close("p1", 5, options)).clientRequestId());
}

// ---------------------------------------------------------------- connections

TEST(a_lost_connect_can_be_repeated_with_the_same_id) {
    Fake f;
    f.s.failAll = grpc::StatusCode::UNAVAILABLE;
    THROWN(ApiException, f.account().connect("42", "grant-1"));
    THROWN(ApiException, f.account().connect("43", "grant-1"));
    f.s.failAll = 0;
    f.account().connect("42", "grant-1");
    f.account().connect("43", "grant-1");
    f.account().connect("42", "grant-1");
    const auto ids = f.s.idsOf("Connect");
    EXPECT_EQ(std::size_t(5), ids.size());
    EXPECT_EQ(ids[0], ids[2]);
    EXPECT_EQ(ids[1], ids[3]);
    EXPECT(ids[0] != ids[1] && ids[4] != ids[0] && ids[4] != ids[1]);
    f.s.failAll = grpc::StatusCode::FAILED_PRECONDITION;  // a refusal opened nothing
    THROWN(ApiException, f.account().connect("44", "grant-1"));
    f.s.failAll = 0;
    f.account().connect("44", "grant-1");
    EXPECT(f.s.idsOf("Connect")[5] != f.s.idsOf("Connect")[6]);
}

TEST(a_connection_can_be_closed_by_its_id) {
    Fake f;
    f.account().connect("42", "grant-1");
    f.account().connect("43");
    const auto ids = f.account().connectionIds();
    f.account().disconnect(ids[0]);
    EXPECT_EQ(ids[0], f.s.headersOf("Disconnect").id);
    f.s.disconnectFailures["unknown-id"] = grpc::Status(grpc::StatusCode::NOT_FOUND, "TERMINAL_INSTANCE_NOT_FOUND: gone");
    EXPECT_EQ("TERMINAL_INSTANCE_NOT_FOUND", THROWN(ApiException, f.account().disconnect("unknown-id")).code());
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
    f.account().disconnect();
    EXPECT_EQ(ids[1], f.s.headersOf("Disconnect").id);
    EXPECT(f.account().connectionIds().empty());
    f.account().connect("42");
    f.s.failAll = grpc::StatusCode::UNAVAILABLE;
    THROWN(ApiException, f.account().disconnect());
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());  // still open
}

TEST(disconnect_at_end_closes_every_connection_also_after_an_exception) {
    Fake f;
    try {
        sdk::DisconnectAtEnd guard(f.account());
        f.account().connect("42", "grant-1");
        f.account().connect("43");
        throw std::runtime_error("mine");
    } catch (const std::runtime_error&) {
    }
    EXPECT_EQ(2, f.s.count("Disconnect"));
    EXPECT(f.account().connectionIds().empty());
}

TEST(a_trial_key_is_known_and_its_id_comes_from_the_service) {
    Fake f;
    sdk::Options options;
    options.apiKey = "TRIAL";
    const auto trial = f.client(MY_ID, sdk::TestAccess::channelArguments(), options);
    EXPECT(trial->isTrial());
    EXPECT(!f.account().isTrial());
    trial->connect("42", "grant-1");
    EXPECT_EQ(std::string(CONNECTION_ID), trial->id());  // the returned id, not the one we asked for
}

TEST(rows_have_a_limit_of_1_to_1000) {
    Fake f;
    f.account().history(api::HistoryRequest());
    EXPECT_EQ(1000, f.s.last<api::HistoryRequest>("History").limit());
    api::BarsRequest bars;
    bars.set_limit(5);
    f.account().bars(bars);
    EXPECT_EQ(5, f.s.last<api::BarsRequest>("Bars").limit());
    for (const int bad : {-1, 1001}) {
        bars.set_limit(bad);
        THROWN(std::invalid_argument, f.account().bars(bars));
    }
}

TEST(a_detail_of_one_token_is_the_code) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::FAILED_PRECONDITION;
    for (const char* code : {"REAUTHENTICATION_REQUIRED", "HTTP_401", "RATE_LIMITED"}) {
        f.s.tradeDetail = code;
        EXPECT_EQ(std::string(code), THROWN(ApiException, trade(f.account(), "OrderSend")).code());
    }
    for (const char* text : {"TWO WORDS", "AB", "Lower_CASE", "ABC-DEF"}) {
        f.s.tradeDetail = text;
        EXPECT_EQ("FAILED_PRECONDITION", THROWN(ApiException, trade(f.account(), "OrderSend")).code());
    }
}

TEST(a_read_can_be_cancelled) {
    Fake f;
    f.s.symbolsDelayMs = 5000;
    sdk::CancellationToken cancel;
    auto read = std::async(std::launch::async, [&] { return THROWN(ApiException, f.account().symbols(cancel)).statusCode(); });
    EXPECT(mini::until([&] { return f.s.count("Symbols") == 1; }));
    cancel.cancel();
    EXPECT_EQ(StatusCode::CANCELLED, read.get());
}

// ---------------------------------------------------------------- streams: when to subscribe again

TEST(a_stream_subscribes_again_after_network_errors_and_a_busy_service) {
    struct Trouble {
        int code;
        const char* detail;
    };
    for (const Trouble trouble : {Trouble{grpc::StatusCode::INTERNAL, "Received RST_STREAM"}, Trouble{grpc::StatusCode::UNKNOWN, ""}, Trouble{grpc::StatusCode::CANCELLED, ""},
                                  Trouble{grpc::StatusCode::RESOURCE_EXHAUSTED, "Trade consumer is too slow; resynchronize."}, Trouble{grpc::StatusCode::FAILED_PRECONDITION, "RATE_LIMITED"},
                                  Trouble{grpc::StatusCode::FAILED_PRECONDITION, "AUTHORITY_BUSY: later"}, Trouble{grpc::StatusCode::FAILED_PRECONDITION, "TRADE_HISTORY_OVERFLOW_RESYNCHRONIZE"},
                                  Trouble{grpc::StatusCode::FAILED_PRECONDITION, "ACCOUNT_RESYNCHRONIZATION_REQUIRED"}}) {
        Fake f;
        f.s.failStreams = 1;
        f.s.streamCode = trouble.code;
        f.s.streamDetail = trouble.detail;
        std::atomic<int> told{0};
        sdk::StreamHandlers handlers;
        handlers.onEvent = [](const api::StreamEvent&) {};
        handlers.onReconnect = [&](const sdk::StreamReconnect&) { ++told; };
        auto stream = f.account().onQuotes({"7"}, handlers);
        EXPECT(mini::until([&] { return f.s.count("OnQuotes") >= 2; }));
        EXPECT(told >= 1);
    }
}

TEST(a_stream_ends_on_every_other_reason) {
    struct Trouble {
        int code;
        const char* detail;
        const char* expected;
    };
    for (const Trouble trouble : {Trouble{grpc::StatusCode::INTERNAL, "SOMETHING_BROKE: details", "SOMETHING_BROKE"}, Trouble{grpc::StatusCode::UNKNOWN, "SOMETHING_BROKE", "SOMETHING_BROKE"},
                                  Trouble{grpc::StatusCode::NOT_FOUND, "TERMINAL_INSTANCE_NOT_FOUND: gone", "TERMINAL_INSTANCE_NOT_FOUND"},
                                  Trouble{grpc::StatusCode::FAILED_PRECONDITION, "REAUTHENTICATION_REQUIRED", "REAUTHENTICATION_REQUIRED"},
                                  Trouble{grpc::StatusCode::INVALID_ARGUMENT, "", "INVALID_ARGUMENT"}}) {
        Fake f;
        f.s.failStreams = 1;
        f.s.streamCode = trouble.code;
        f.s.streamDetail = trouble.detail;
        sdk::StreamHandlers handlers;
        handlers.onEvent = [](const api::StreamEvent&) {};
        auto stream = f.account().onQuotes({"7"}, handlers);
        EXPECT_EQ(std::string(trouble.expected), THROWN(ApiException, stream.wait()).code());
        EXPECT_EQ(1, f.s.count("OnQuotes"));
    }
}

TEST(the_wait_before_subscribing_again_grows_until_an_event_comes) {
    Fake f;
    f.s.failAll = grpc::StatusCode::UNAVAILABLE;  // refused before any event
    std::mutex mutex;
    std::vector<long long> waits;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    handlers.onReconnect = [&](const sdk::StreamReconnect& r) {
        std::lock_guard<std::mutex> lock(mutex);
        waits.push_back(r.wait.count());
        if (waits.size() == 3) f.s.failAll = 0;
    };
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return waits.size() >= 4;
    }));
    stream.cancel();
    stream.wait();
    EXPECT_EQ(500, waits[0]);
    EXPECT_EQ(1000, waits[1]);
    EXPECT_EQ(2000, waits[2]);
    EXPECT_EQ(500, waits[3]);  // an event came in between
}

TEST(a_failing_reconnect_handler_does_not_end_the_stream) {
    Fake f;
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    handlers.onReconnect = [](const sdk::StreamReconnect&) { throw std::runtime_error("mine"); };
    auto stream = f.account().onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return events >= 2; }));
}

TEST(a_silent_stream_is_dropped_and_subscribed_again) {
    Fake f;
    f.s.quietAfter = 1;
    sdk::Options options;
    options.streamSilence = milliseconds(200);
    const auto account = f.client("", sdk::TestAccess::channelArguments(), options);
    std::atomic<int> events{0}, told{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    handlers.onReconnect = [&](const sdk::StreamReconnect& r) {
        if (r.reason.code() == "STREAM_SILENT" && r.stream == "OnAccount") ++told;
    };
    auto stream = account->onAccount(handlers);
    EXPECT(mini::until([&] { return events >= 2 && told >= 1; }));
    stream.cancel();
    stream.wait();
}

TEST(a_slow_handler_is_not_silence) {
    Fake f;
    sdk::Options options;
    options.streamSilence = milliseconds(200);
    const auto account = f.client("", sdk::TestAccess::channelArguments(), options);
    std::atomic<int> events{0}, told{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) {
        ++events;
        std::this_thread::sleep_for(milliseconds(450));
    };
    handlers.onReconnect = [&](const sdk::StreamReconnect&) { ++told; };
    auto stream = account->onAccount(handlers);
    EXPECT(mini::until([&] { return events >= 3; }));
    EXPECT_EQ(0, told.load());
}

// ---------------------------------------------------------------- version 3: the same id for another account

TEST(symbols_are_dropped_on_every_connect_and_disconnect) {
    Fake f;
    const auto a = f.client(MY_ID);
    sdk::TradeLockerService s(*a);
    sdk::TradeLockerSugar g(s);
    a->connect("42", "grant-1");
    g.buyMarket("EURUSD", 1);
    EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
    a->disconnect();
    a->connect("2002");
    EXPECT_EQ(std::string(MY_ID), a->id());
    g.buyMarket("EURUSD", 1);
    EXPECT_EQ("41", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());  // 7 is gold on this account
    const int before = f.s.count("Symbols");
    s.symbol("EURUSD");
    EXPECT_EQ(before, f.s.count("Symbols"));
    a->disconnect();
    s.symbol("EURUSD");
    EXPECT_EQ(before + 1, f.s.count("Symbols"));
}

TEST(an_order_started_before_the_id_was_used_for_another_account_is_not_sent) {
    Fake f;
    const auto a = f.client(MY_ID);
    sdk::TradeLockerService s(*a);
    sdk::TradeLockerSugar g(s);
    a->connect("42", "grant-1");
    f.s.symbolsDelayMs = 400;
    auto order = std::async(std::launch::async, [&] { return THROWN(ApiException, g.buyMarket("EURUSD", 1)); });
    EXPECT(mini::until([&] { return f.s.count("Symbols") == 1; }));
    a->disconnect();
    a->connect("2002");
    const auto e = order.get();
    EXPECT_EQ("CONNECTION_CHANGED", e.code());
    EXPECT_EQ(std::size_t(32), e.clientRequestId().size());
    EXPECT_EQ(0, f.s.count("OrderSend"));
    f.s.symbolsDelayMs = 0;
    g.buyMarket("EURUSD", 1);  // a new operation belongs to the new account
    EXPECT_EQ("41", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
}

TEST(close_all_stops_when_the_id_is_used_for_another_account) {
    Fake f;
    const auto a = f.client(MY_ID);
    sdk::TradeLockerSugar g(*a);
    a->connect("42", "grant-1");
    f.s.onTrade = [&](const std::string&, int, api::Command*) {
        a->disconnect();
        a->connect("2002");
        return grpc::Status::OK;
    };
    const auto results = g.closeAll();
    EXPECT_EQ(1, f.s.count("PositionClose"));
    EXPECT(results[0].command.has_value());
    EXPECT_EQ("CONNECTION_CHANGED", results[1].error->code());
    EXPECT_EQ("CONNECTION_CHANGED", results[2].error->code());
}

TEST(a_stream_ends_when_its_id_is_used_for_another_account) {
    Fake f;
    const auto a = f.client(MY_ID);
    a->connect("42", "grant-1");
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    auto quotes = a->onQuotes({"7"}, handlers);
    auto account = a->onAccount(handlers);
    EXPECT(mini::until([&] { return events >= 3; }));
    a->disconnect();
    a->connect("2002");
    EXPECT_EQ("CONNECTION_CHANGED", THROWN(ApiException, quotes.wait()).code());   // it subscribes again and again
    EXPECT_EQ("CONNECTION_CHANGED", THROWN(ApiException, account.wait()).code());  // it never had to
}

TEST(a_stream_goes_on_when_the_same_account_is_connected_again) {
    Fake f;
    const auto a = f.client(MY_ID);
    a->connect("42", "grant-1");
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    auto stream = a->onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return events >= 1; }));
    a->disconnect();
    a->connect("42");
    const int before = events;
    EXPECT(mini::until([&] { return events >= before + 2; }));
}

// ---------------------------------------------------------------- version 3: where a trade was sent

TEST(a_command_knows_its_connection_and_an_ambiguous_request_id_is_never_guessed) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string first = f.account().id();
    sdk::TradeOptions options;
    options.clientRequestId = "signal-20261202";
    const auto one = f.sugar().buyMarket("EURUSD", 1, options);
    EXPECT_EQ(first, *f.account().connectionOf("OrderSend", "signal-20261202"));
    f.account().connect("43");
    const std::string second = f.account().id();
    const auto two = f.sugar().buyMarket("EURUSD", 1, options);
    EXPECT_EQ(first, one.connectionId());
    EXPECT_EQ(second, two.connectionId());
    EXPECT_EQ(first, f.service().waitForResult(one).connectionId());
    EXPECT_EQ(first, f.s.headersOf("GetCommand").id);
    f.service().resolveOutcome(one);
    EXPECT_EQ(first, f.s.headersOf("GetCommand").id);
    EXPECT_EQ(second, f.service().waitForResult(two).connectionId());
    EXPECT_EQ(second, f.s.headersOf("GetCommand").id);
    // Without the connection nobody can tell which of the two is meant.
    const int asked = f.s.count("GetCommand");
    const api::Command raw = one.message();
    EXPECT_EQ("AMBIGUOUS_REQUEST_ID", THROWN(ApiException, f.service().waitForResult(raw)).code());
    EXPECT_EQ("AMBIGUOUS_REQUEST_ID", THROWN(ApiException, f.service().resolveOutcome(raw)).code());
    EXPECT_EQ("AMBIGUOUS_REQUEST_ID", THROWN(ApiException, f.service().waitForResult("OrderSend", "signal-20261202")).code());
    EXPECT_EQ("AMBIGUOUS_REQUEST_ID", THROWN(ApiException, f.account().connectionOf("OrderSend", "signal-20261202")).code());
    EXPECT_EQ(asked, f.s.count("GetCommand"));
    sdk::WaitOptions on;
    on.connectionId = first;
    f.service().waitForResult(raw, on);
    EXPECT_EQ(first, f.s.headersOf("GetCommand").id);
}

// ---------------------------------------------------------------- version 3: stopping wins

TEST(stopping_a_wait_is_never_a_normal_return) {
    Fake f;
    f.s.commandState = api::SUBMITTED;
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    sdk::WaitOptions options;
    auto waiting = std::async(std::launch::async, [&] { return THROWN(sdk::WaitStopped, f.service().waitForResult(command, options)); });
    EXPECT(mini::until([&] { return f.s.count("GetCommand") >= 1; }));
    options.cancel.cancel();
    const auto stopped = waiting.get();
    EXPECT_EQ("OrderSend", stopped.operation());
    EXPECT_EQ(command.client_request_id(), stopped.clientRequestId());
    EXPECT_EQ(api::SUBMITTED, stopped.last()->state());
    // also when the state is final already: a loop "trade, wait, trade" must not go on
    f.s.tradeState = api::COMPLETED;
    const auto final = f.sugar().buyMarket("EURUSD", 1);
    EXPECT_EQ(api::COMPLETED, THROWN(sdk::WaitStopped, f.service().waitForResult(final, options)).last()->state());
    THROWN(sdk::WaitStopped, f.service().resolveOutcome(TradeOutcomeUnknown("OrderSend", "request-1", StatusCode::UNAVAILABLE), options));
}

TEST(stopping_a_market_order_after_it_was_sent_keeps_everything) {
    Fake f;
    f.s.commandState = api::SUBMITTED;
    for (const bool closing : {false, true}) {
        sdk::TradeOptions options;
        options.clientRequestId = closing ? "my-request-2" : "my-request-1";
        f.s.reset();
        auto buying = std::async(std::launch::async, [&] { return THROWN(sdk::MarketStopped, f.sugar().buyMarketAndWait("EURUSD", 1, options)); });
        EXPECT(mini::until([&] { return f.s.count("GetCommand") >= 1; }));
        if (closing) {
            f.account().close();
        } else {
            options.cancel.cancel();
        }
        const auto stopped = buying.get();
        EXPECT_EQ(options.clientRequestId, stopped.clientRequestId());
        EXPECT_EQ(api::SUBMITTED, stopped.result().command.state());
        EXPECT_EQ(1, f.s.count("OrderSend"));
    }
}

TEST(stopping_a_market_order_while_it_is_sent_keeps_everything) {
    Fake f;
    f.s.tradeDelayMs = 5000;
    sdk::TradeOptions options;
    auto buying = std::async(std::launch::async, [&] { return THROWN(sdk::MarketStopped, f.sugar().buyMarketAndWait("EURUSD", 1, options)); });
    EXPECT(mini::until([&] { return f.s.count("OrderSend") == 1; }));
    options.cancel.cancel();
    EXPECT_EQ(std::string(f.s.last<api::PlaceOrderRequest>("OrderSend").client_request_id()), buying.get().clientRequestId());
}

TEST(stopping_a_market_order_together_with_its_answer_keeps_everything) {
    Fake f;
    f.s.tradeState = api::COMPLETED;
    sdk::TradeOptions late;
    f.s.onTrade = [&](const std::string&, int, api::Command*) {
        late.cancel.cancel();  // the stop arrives together with the answer
        return grpc::Status::OK;
    };
    try {
        f.sugar().buyMarketAndWait("EURUSD", 1, late);
        EXPECT(false);
    } catch (const TradeOutcomeUnknown& e) {
        EXPECT(!e.clientRequestId().empty());
    }
    EXPECT_EQ(1, f.s.count("OrderSend"));
    EXPECT_EQ("CANCELLED", THROWN(ApiException, f.sugar().buyMarketAndWait("EURUSD", 1, late)).code());  // and the next one is not sent at all
    EXPECT_EQ(1, f.s.count("OrderSend"));
}

TEST(an_internal_error_after_the_order_was_sent_keeps_the_request_id) {
    Fake f;
    f.s.tradeState = api::COMPLETED;
    f.s.onTrade = [&](const std::string&, int, api::Command* reply) {
        reply->clear_position_id();
        std::lock_guard<std::mutex> lock(f.s.mutex);
        f.s.positions.push_back(position("p77", "7", "not a number"));  // the provider sends something unreadable
        return grpc::Status::OK;
    };
    f.s.commandPositionId = "p77";
    f.s.tradeState = api::SUBMITTED;
    const auto bought = f.sugar().buyMarketAndWait("EURUSD", 1);
    EXPECT_EQ("p77", bought.position->id());
    EXPECT(!bought.filled && !bought.note.empty());
    EXPECT_EQ(std::size_t(32), bought.command.client_request_id().size());
}

TEST(stopping_close_all_keeps_every_result_and_sends_nothing_more) {
    Fake f;
    sdk::CancellationToken cancel;
    f.s.onTrade = [&](const std::string&, int nth, api::Command*) {
        if (nth == 2) cancel.cancel();
        return grpc::Status::OK;
    };
    const auto stopped = THROWN(sdk::CloseAllStopped, f.sugar().closeAll(std::nullopt, cancel));
    EXPECT_EQ(std::size_t(3), stopped.results().size());
    EXPECT(stopped.results()[0].command && stopped.results()[1].attempted && !stopped.results()[2].attempted);
    EXPECT_EQ(stopped.results()[1].clientRequestId, stopped.clientRequestId());
    EXPECT_EQ(2, f.s.count("PositionClose"));
    EXPECT_EQ("CANCELLED", THROWN(ApiException, f.sugar().closeAll(std::nullopt, cancel)).code());  // nothing was sent
    // a stop that arrives with the very last answer
    f.s.reset();
    sdk::CancellationToken late;
    f.s.onTrade = [&](const std::string&, int nth, api::Command*) {
        if (nth == 3) late.cancel();
        return grpc::Status::OK;
    };
    EXPECT_EQ(std::size_t(3), THROWN(sdk::CloseAllStopped, f.sugar().closeAll(std::nullopt, late)).results().size());
    // closing the account object
    f.s.reset();
    f.s.onTrade = [&](const std::string&, int nth, api::Command*) {
        if (nth == 1) f.account().close();
        return grpc::Status::OK;
    };
    EXPECT(THROWN(sdk::CloseAllStopped, f.sugar().closeAll()).results()[0].attempted);
    EXPECT_EQ(1, f.s.count("PositionClose"));
}

// ---------------------------------------------------------------- a stop after an unclear answer is "unknown". No timers: the stop comes at an exact moment

namespace {

/// Every kind of answer to a trade.
struct Kind {
    const char* name;
    int state;     ///< of the command
    int code;      ///< a gRPC status instead of a command
    bool settled;  ///< nothing about this trade is open any more
    bool ends;     ///< closeAll() stops after it by itself
};
const Kind KINDS[] = {{"accepted", api::ACCEPTED, 0, false, false},       {"dispatching", api::DISPATCHING, 0, false, false},
                      {"submitted", api::SUBMITTED, 0, false, false},     {"execution unknown", api::EXECUTION_UNKNOWN, 0, false, true},
                      {"lost", 0, grpc::StatusCode::UNAVAILABLE, false, true}, {"completed", api::COMPLETED, 0, true, false},
                      {"rejected", api::REJECTED, 0, true, false},        {"expired", api::EXPIRED_BEFORE_DISPATCH, 0, true, false},
                      {"refused", 0, grpc::StatusCode::FAILED_PRECONDITION, true, false}};

grpc::Status answerOf(const Kind& kind, api::Command* reply) {
    if (kind.code != 0) return failure(kind.code, kind.code == grpc::StatusCode::UNAVAILABLE ? "" : "MARKET_CLOSED: later");
    reply->set_state(static_cast<api::CommandState>(kind.state));
    return grpc::Status::OK;
}

}  // namespace

TEST(close_all_stopped_after_an_unclear_answer_names_that_close) {
    for (const bool closing : {false, true}) {
        for (const Kind& kind : KINDS) {
            Fake f;
            f.s.onTrade = [&kind](const std::string&, int nth, api::Command* reply) {  // the first close gets this answer, the others are completed
                if (nth == 1) return answerOf(kind, reply);
                reply->set_state(api::COMPLETED);
                return grpc::Status::OK;
            };
            sdk::CancellationToken cancel;
            sdk::TradeLockerAccount* account = nullptr;
            const int stopAfter = kind.ends ? 1 : 2;
            int answers = 0;
            const auto a = f.watched([&](const std::string& method, const std::string& when) {
                if (method != "PositionClose" || when != "after" || ++answers != stopAfter) return;
                if (closing) {
                    account->close();
                } else {
                    cancel.cancel();
                }
            });
            account = a.get();
            sdk::TradeLockerSugar sugar(*a);
            const auto e = THROWN(sdk::CloseAllStopped, sugar.closeAll(std::nullopt, cancel));
            EXPECT_EQ(std::string("TRADE_OUTCOME_UNKNOWN"), e.code());
            EXPECT_EQ(std::size_t(3), e.results().size());
            EXPECT_EQ(stopAfter, f.s.count("PositionClose"));
            for (std::size_t i = 0; i < 3; ++i) {
                const auto& one = e.results()[i];
                const bool wasSent = static_cast<int>(i) < stopAfter;
                EXPECT(one.attempted == wasSent && one.clientRequestId.empty() != wasSent && !one.positionId.empty());
                EXPECT((one.command || one.error) == wasSent);
            }
            if (!kind.settled) {
                EXPECT_EQ(e.results()[0].clientRequestId, e.clientRequestId());  // not the last one: that one is done
            } else {
                EXPECT_EQ(e.results()[1].clientRequestId, e.clientRequestId());
            }
        }
    }
}

TEST(close_all_prefers_an_unknown_close_to_one_that_is_only_not_final) {
    Fake f;
    f.s.onTrade = [](const std::string&, int nth, api::Command* reply) {
        reply->set_state(api::SUBMITTED);
        return nth == 1 ? grpc::Status::OK : grpc::Status(grpc::StatusCode::UNAVAILABLE, "");  // the answer of the second one is lost
    };
    sdk::CancellationToken cancel;
    int answers = 0;
    const auto a = f.watched([&](const std::string& method, const std::string& when) {
        if (method == "PositionClose" && when == "after" && ++answers == 2) cancel.cancel();
    });
    sdk::TradeLockerSugar sugar(*a);
    const auto e = THROWN(sdk::CloseAllStopped, sugar.closeAll(std::nullopt, cancel));
    EXPECT_EQ(e.results()[1].clientRequestId, e.clientRequestId());
    EXPECT(e.results()[1].outcomeUnknown);
}

TEST(close_all_stopped_before_anything_was_sent_is_a_plain_error) {
    for (const bool closing : {false, true}) {
        for (const std::string moment : {"before the list", "while the list is read", "after the list"}) {
            Fake f;
            sdk::CancellationToken cancel;
            sdk::TradeLockerAccount* account = nullptr;
            const auto stop = [&] {
                if (closing) {
                    account->close();
                } else {
                    cancel.cancel();
                }
            };
            const auto a = f.watched([&](const std::string& method, const std::string& when) {
                if (method != "OpenedOrders") return;
                if (moment == "while the list is read" && when == "before") stop();
                if (moment == "after the list" && when == "after") stop();
            });
            account = a.get();
            sdk::TradeLockerSugar sugar(*a);
            if (moment == "before the list") stop();
            const auto e = THROWN(ApiException, sugar.closeAll(std::nullopt, cancel));
            EXPECT_EQ(closing ? "CLIENT_CLOSED" : "CANCELLED", e.code());  // never TRADE_OUTCOME_UNKNOWN
            EXPECT_EQ("", e.clientRequestId());
            EXPECT_EQ(0, f.s.count("PositionClose"));
        }
    }
}

TEST(close_all_cut_by_the_stop_during_a_close_is_unknown) {
    for (const bool closing : {false, true}) {
        for (const std::string moment : {"before it leaves", "at the server"}) {
            for (const int which : {1, 2, 3}) {
                Fake f;
                sdk::CancellationToken cancel;
                sdk::TradeLockerAccount* account = nullptr;
                const auto stop = [&] {
                    if (closing) {
                        account->close();
                    } else {
                        cancel.cancel();
                    }
                };
                f.s.onTrade = [&](const std::string&, int nth, api::Command* reply) {
                    if (moment == "at the server" && nth == which) stop();  // the answer is on its way
                    reply->set_state(api::COMPLETED);
                    return grpc::Status::OK;
                };
                int begun = 0;
                const auto a = f.watched([&](const std::string& method, const std::string& when) {
                    if (method == "PositionClose" && when == "before" && ++begun == which && moment == "before it leaves") stop();
                });
                account = a.get();
                sdk::TradeLockerSugar sugar(*a);
                const auto e = THROWN(sdk::CloseAllStopped, sugar.closeAll(std::nullopt, cancel));
                const auto& cut = e.results()[static_cast<std::size_t>(which - 1)];
                EXPECT_EQ(cut.clientRequestId, e.clientRequestId());
                EXPECT(cut.attempted && (cut.outcomeUnknown || cut.command));
                if (moment == "before it leaves") EXPECT(cut.outcomeUnknown);
                for (std::size_t i = 0; i < 3; ++i) EXPECT(e.results()[i].attempted == (static_cast<int>(i) < which));
                EXPECT(f.s.count("PositionClose") <= which);
            }
        }
    }
}

TEST(close_all_stopped_after_the_last_close_keeps_every_result) {
    for (const bool settled : {true, false}) {
        Fake f;
        f.s.onTrade = [settled](const std::string&, int nth, api::Command* reply) {
            reply->set_state(settled || nth != 2 ? api::COMPLETED : api::SUBMITTED);
            return grpc::Status::OK;
        };
        sdk::CancellationToken cancel;
        int answers = 0;
        const auto a = f.watched([&](const std::string& method, const std::string& when) {
            if (method == "PositionClose" && when == "after" && ++answers == 3) cancel.cancel();
        });
        sdk::TradeLockerSugar sugar(*a);
        const auto e = THROWN(sdk::CloseAllStopped, sugar.closeAll(std::nullopt, cancel));
        for (const auto& one : e.results()) EXPECT(one.command.has_value());
        EXPECT_EQ(e.results()[settled ? 2 : 1].clientRequestId, e.clientRequestId());
        EXPECT_EQ(3, f.s.count("PositionClose"));
    }
}

TEST(a_market_order_stopped_after_any_answer_is_unknown) {
    for (const bool closing : {false, true}) {
        for (const Kind& kind : KINDS) {
            Fake f;
            f.s.onTrade = [&kind](const std::string&, int, api::Command* reply) { return answerOf(kind, reply); };
            sdk::TradeOptions options;
            options.clientRequestId = "my-request-1";
            sdk::TradeLockerAccount* account = nullptr;
            const auto a = f.watched([&](const std::string& method, const std::string& when) {
                if (method != "OrderSend" || when != "after") return;
                if (closing) {
                    account->close();
                } else {
                    options.cancel.cancel();
                }
            });
            account = a.get();
            sdk::TradeLockerSugar sugar(*a);
            if (std::string(kind.name) == "refused") {  // final: the plain refusal
                EXPECT_EQ("MARKET_CLOSED", THROWN(ApiException, sugar.buyMarketAndWait("EURUSD", 1, options)).code());
            } else {
                const auto e = THROWN(sdk::MarketStopped, sugar.buyMarketAndWait("EURUSD", 1, options));
                EXPECT_EQ("TRADE_OUTCOME_UNKNOWN", e.code());
                EXPECT_EQ("my-request-1", e.clientRequestId());
                EXPECT_EQ("OrderSend", e.operation());
                if (kind.code == 0) EXPECT_EQ(kind.state, static_cast<int>(e.result().command.state()));
                EXPECT(!e.result().position && !e.result().filled);
            }
            EXPECT_EQ(1, f.s.count("OrderSend"));
        }
    }
}

TEST(a_market_order_stopped_before_it_leaves) {
    for (const bool closing : {false, true}) {
        for (const std::string moment : {"symbols", "list", "order"}) {
            Fake f;
            sdk::TradeOptions options;
            options.clientRequestId = "my-request-1";
            sdk::TradeLockerAccount* account = nullptr;
            const auto a = f.watched([&](const std::string& method, const std::string& when) {
                const bool now = moment == "symbols" ? method == "Symbols" && when == "after" : moment == "list" ? method == "OpenedOrders" && when == "after" : method == "OrderSend" && when == "before";
                if (!now) return;
                if (closing) {
                    account->close();
                } else {
                    options.cancel.cancel();
                }
            });
            account = a.get();
            sdk::TradeLockerSugar sugar(*a);
            if (moment == "order") {  // it was on its way: nobody knows whether it arrived
                const auto e = THROWN(sdk::MarketStopped, sugar.buyMarketAndWait("EURUSD", 1, options));
                EXPECT_EQ("my-request-1", e.clientRequestId());
            } else {  // nothing was sent
                const auto e = THROWN(ApiException, sugar.buyMarketAndWait("EURUSD", 1, options));
                EXPECT_EQ(closing ? "CLIENT_CLOSED" : "CANCELLED", e.code());
                EXPECT_EQ(0, f.s.count("OrderSend"));
            }
        }
    }
}

// ---------------------------------------------------------------- version 3: accounts that add orders to one position

TEST(market_and_wait_tells_a_new_position_from_an_older_one) {
    Fake f;
    const auto buy = [&](const std::vector<api::Position>& before, const std::vector<api::Position>& after, bool sell = false, const char* own = "n1") {
        f.s.positions = before;
        f.s.tradeState = api::COMPLETED;
        f.s.onTrade = [&f, after, own](const std::string&, int, api::Command* reply) {
            reply->set_position_id(own);
            std::lock_guard<std::mutex> lock(f.s.mutex);
            f.s.positions = after;
            return grpc::Status::OK;
        };
        return sell ? f.sugar().sellMarketAndWait("EURUSD", 1000) : f.sugar().buyMarketAndWait("EURUSD", 1000);
    };
    auto r = buy({}, {position("n1", "7", "999.5")});
    EXPECT(!r.existedBefore && r.filled == Decimal("999.5") && r.note.empty() && r.candidates.empty() && r.olderChanged.empty());
    r = buy({position("n1", "7", "5000.25")}, {position("n1", "7", "6000.25")});
    EXPECT(r.existedBefore && r.filled == Decimal(1000) && !r.note.empty());
    r = buy({position("n1", "7", "1000")}, {position("n1", "7", "2000", "sell")}, true);  // 3000 were sold, but the sizes alone say something else
    EXPECT(r.existedBefore && !r.filled && r.olderChanged.size() == 1);
    r = buy({position("n1", "7", "5000")}, {position("n1", "7", "2000")}, true);  // the order went against an older position
    EXPECT_EQ("n1", r.position->id());
    EXPECT(r.existedBefore && !r.filled && !r.note.empty() && r.olderChanged.size() == 1);
    EXPECT(r.note.find("older position") != std::string::npos);
    r = buy({}, {position("n9", "7", "500", "sell")}, false, "n9");  // the service names a position on the other side: do not count it as bought
    EXPECT(r.position && !r.existedBefore && !r.filled && !r.note.empty());
    r = buy({position("n1", "7", "1000")}, {}, true, "n2");  // it closed an older position: that must not look as if nothing had happened
    EXPECT(!r.position && !r.filled && r.olderChanged.size() == 1);
    EXPECT_EQ("n1", r.olderChanged[0].id());
    EXPECT(r.note.find("older position") != std::string::npos && r.note.find("check") != std::string::npos);
    // More than was ordered, or nothing: other trades are in these numbers.
    r = buy({}, {position("n1", "7", "1000.00000001")});
    EXPECT(r.position && !r.filled && !r.note.empty());
    r = buy({position("n1", "7", "5000")}, {position("n1", "7", "11000")});
    EXPECT(r.position && r.existedBefore && !r.filled);
    r = buy({position("n1", "7", "5000")}, {position("n1", "7", "5000")});
    EXPECT(r.position && r.existedBefore && !r.filled && r.olderChanged.empty());
    // A position named by the confirmation of the broker counts as well.
    f.s.positions.clear();
    f.s.onTrade = [&f](const std::string&, int, api::Command* reply) {
        reply->clear_position_id();
        *reply->mutable_confirmed_position() = position("n4", "7", "1000");
        std::lock_guard<std::mutex> lock(f.s.mutex);
        f.s.positions = {position("n3", "7", "1000"), position("n4", "7", "1000")};
        return grpc::Status::OK;
    };
    r = f.sugar().buyMarketAndWait("EURUSD", 1000);
    EXPECT_EQ("n4", r.position->id());
    EXPECT(r.filled == Decimal(1000) && r.candidates.size() == 1);
}

TEST(market_and_wait_never_takes_the_position_of_another_trade) {
    // The order was cancelled by the broker, and another program opened a position at the same moment. Also one with exactly the same size.
    Fake f;
    for (const char* size : {"1000", "5000", "400"}) {
        f.s.positions = {position("old", "7", "5")};
        f.s.tradeState = api::COMPLETED;
        f.s.onTrade = [&f, size](const std::string&, int, api::Command* reply) {
            reply->clear_position_id();
            std::lock_guard<std::mutex> lock(f.s.mutex);
            f.s.positions = {position("old", "7", "5"), position("theirs", "7", size), position("other symbol", "8", size)};
            return grpc::Status::OK;
        };
        const auto r = f.sugar().buyMarketAndWait("EURUSD", 1000);
        EXPECT(!r.position && !r.filled && !r.existedBefore);
        EXPECT_EQ(std::size_t(1), r.candidates.size());
        EXPECT_EQ("theirs", r.candidates[0].id());
        EXPECT(r.note.find("check") != std::string::npos);
    }
    f.s.tradeState = api::REJECTED;  // refused: no position, and nothing to look at
    const auto refused = f.sugar().buyMarketAndWait("EURUSD", 1000);
    EXPECT(!refused.position && refused.candidates.empty());
}

// ---------------------------------------------------------------- version 3: billing

TEST(a_connect_with_an_unclear_result_stays_in_the_list) {
    Fake f;
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::UNAVAILABLE;
    const auto e = THROWN(ApiException, f.account().connect("42", "grant-1"));
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
    EXPECT_EQ(f.account().connectionIds()[0], e.connectionId());
    // a refusal of the second try says nothing about the first
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::RESOURCE_EXHAUSTED;
    f.s.connectDetail = "AUTHORITY_BUSY: later";
    EXPECT_EQ(e.connectionId(), THROWN(ApiException, f.account().connect("42", "grant-1")).connectionId());
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
    f.account().connect("42", "grant-1");  // and the same id is used again
    EXPECT_EQ(e.connectionId(), f.account().id());
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
    // a refused connect that created nothing leaves nothing
    f.s.failConnects = 1;
    THROWN(ApiException, f.account().connect("43"));
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::DEADLINE_EXCEEDED;
    THROWN(ApiException, f.account().connect("44"));
    EXPECT_EQ(std::size_t(2), f.account().connectionIds().size());
    EXPECT(f.account().disconnectAll().empty());
    EXPECT(f.account().connectionIds().empty());
    f.account().connect("44");  // it was disconnected, so its id is not used again
    EXPECT(f.s.idsOf("Connect").back() != f.s.idsOf("Connect")[f.s.idsOf("Connect").size() - 2]);
}

TEST(a_refused_connect_with_a_fixed_id_keeps_the_open_connection) {
    Fake f;
    const auto a = f.client(MY_ID);
    a->connect("42", "grant-1");
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::FAILED_PRECONDITION;
    f.s.connectDetail = "CONNECTION_ID_IN_USE: other account";
    EXPECT_EQ(std::string(MY_ID), THROWN(ApiException, a->connect("2002")).connectionId());
    EXPECT_EQ(std::size_t(1), a->connectionIds().size());
    sdk::TradeLockerSugar g(*a);
    g.buyMarket("EURUSD", 1);  // the first account still works, with its own symbols
    EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
    EXPECT(a->disconnectAll().empty());
    EXPECT_EQ(std::string(MY_ID), f.s.headersOf("Disconnect").id);
}

TEST(a_refused_connect_with_a_fixed_id_does_not_disturb_what_is_running) {
    Fake f;
    const auto a = f.client(MY_ID);
    sdk::TradeLockerSugar g(*a);
    a->connect("42", "grant-1");
    std::atomic<int> quotes{0}, figures{0};
    sdk::StreamHandlers onQuote, onFigures;
    onQuote.onEvent = [&](const api::StreamEvent&) { ++quotes; };
    onFigures.onEvent = [&](const api::StreamEvent&) { ++figures; };
    auto first = a->onQuotes({"7"}, onQuote);       // it subscribes again and again
    auto second = a->onAccount(onFigures);          // it never has to
    EXPECT(mini::until([&] { return quotes >= 1 && figures >= 1; }));
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::FAILED_PRECONDITION;
    f.s.connectDetail = "CONNECTION_ID_IN_USE: other account";
    f.s.connectDelayMs = 1500;
    auto connecting = std::async(std::launch::async, [&] { return THROWN(ApiException, a->connect("2002")).code(); });
    EXPECT(mini::until([&] { return f.s.count("Connect") == 2; }));
    EXPECT_EQ("CONNECTION_CHANGED", THROWN(ApiException, g.buyMarket("EURUSD", 1)).code());  // nobody knows yet which account this id will stand for
    EXPECT_EQ(0, f.s.count("OrderSend"));
    EXPECT_EQ("CONNECTION_ID_IN_USE", connecting.get());
    const int quotesBefore = quotes, figuresBefore = figures;
    EXPECT(mini::until([&] { return quotes >= quotesBefore + 2 && figures >= figuresBefore + 2; }));
    g.buyMarket("EURUSD", 1);
    EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
}

TEST(disconnect_has_a_short_limit_of_its_own) {
    Fake f;
    f.account().connect("42", "grant-1");
    f.s.disconnectDelayMs = 20000;
    const auto before = std::chrono::steady_clock::now();
    EXPECT_EQ("DEADLINE_EXCEEDED", THROWN(ApiException, f.account().disconnect()).code());
    EXPECT(std::chrono::steady_clock::now() - before < std::chrono::seconds(14));  // the limit of ordinary calls is 30
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
}

TEST(disconnect_all_tries_every_id) {
    Fake f;
    f.account().connect("42", "grant-1");
    f.account().connect("43");
    f.account().connect("44");
    const auto ids = f.account().connectionIds();
    f.s.disconnectFailures[ids[0]] = grpc::Status(grpc::StatusCode::NOT_FOUND, "TERMINAL_INSTANCE_NOT_FOUND: gone");
    f.s.disconnectFailures[ids[1]] = grpc::Status(grpc::StatusCode::UNAVAILABLE, "");
    const auto failed = f.account().disconnectAll();
    EXPECT_EQ(std::size_t(1), failed.size());
    EXPECT_EQ(ids[1], failed[0]);
    EXPECT_EQ(3, f.s.count("Disconnect"));
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
    f.account().close();  // also works after close()
    f.s.disconnectFailures.clear();
    EXPECT(f.account().disconnectAll().empty());
    EXPECT_EQ(4, f.s.count("Disconnect"));
}

TEST(the_guard_also_closes_a_connection_whose_answer_was_lost) {
    Fake f;
    std::vector<std::string> told;
    try {
        sdk::DisconnectAtEnd guard(f.account(), [&](const std::vector<std::string>& ids) { told = ids; });
        f.s.failConnects = 1;
        f.s.connectCode = grpc::StatusCode::UNAVAILABLE;
        f.account().connect("42", "grant-1");
        EXPECT(false);
    } catch (const ApiException&) {
    }
    EXPECT_EQ(1, f.s.count("Disconnect"));
    EXPECT_EQ(f.s.idsOf("Connect")[0], f.s.headersOf("Disconnect").id);
    EXPECT(told.empty());
    {
        sdk::DisconnectAtEnd guard(f.account(), [&](const std::vector<std::string>& ids) { told = ids; });
        f.account().connect("42", "grant-1");
        f.s.failAll = grpc::StatusCode::UNAVAILABLE;
    }
    EXPECT_EQ(std::size_t(1), told.size());
}

// ---------------------------------------------------------------- version 3: secrets, limits, threads

TEST(no_error_text_shows_the_key_or_the_connection_id) {
    Fake f;
    f.account().connect("42", "grant-1");
    const std::string id = f.account().id();
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    std::vector<std::string> texts;
    const auto lost = THROWN(TradeOutcomeUnknown, f.sugar().buyMarket("EURUSD", 1));
    texts.push_back(lost.what());
    texts.push_back(lost.message() + lost.cause() + lost.code());
    f.s.tradeFailure = grpc::StatusCode::FAILED_PRECONDITION;
    f.s.tradeDetail = "MARKET_CLOSED: later";
    texts.push_back(THROWN(ApiException, f.sugar().buyMarket("EURUSD", 1)).what());
    sdk::CancellationToken cancel;
    f.s.tradeFailure = 0;
    f.s.onTrade = [&](const std::string&, int, api::Command*) {
        cancel.cancel();
        return grpc::Status::OK;
    };
    texts.push_back(THROWN(sdk::CloseAllStopped, f.sugar().closeAll(std::nullopt, cancel)).what());
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::UNAVAILABLE;
    texts.push_back(THROWN(ApiException, f.account().connect("42")).what());
    for (const auto& text : texts) EXPECT(text.find(id) == std::string::npos && text.find("key-1") == std::string::npos);
    // Copies of an exception keep every field.
    const TradeOutcomeUnknown copy = lost;
    EXPECT_EQ(lost.clientRequestId(), copy.clientRequestId());
    EXPECT_EQ(id, copy.connectionId());
    EXPECT_EQ("OrderSend", copy.operation());
    std::exception_ptr kept;
    try {
        throw sdk::MarketStopped(lost, sdk::MarketResult());
    } catch (...) {
        kept = std::current_exception();
    }
    EXPECT_EQ(id, THROWN(TradeOutcomeUnknown, std::rethrow_exception(kept)).connectionId());  // it stays a TradeOutcomeUnknown
}

TEST(times_must_be_positive_and_not_too_large) {
    Fake f;
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    for (const milliseconds bad : {milliseconds(0), milliseconds(-1), milliseconds::max(), milliseconds::min(), milliseconds(std::chrono::hours(25))}) {
        sdk::Options options;
        options.callTimeout = bad;
        THROWN(std::invalid_argument, sdk::TradeLockerAccount(options));
        sdk::Options silence;
        silence.streamSilence = bad;
        THROWN(std::invalid_argument, sdk::TradeLockerAccount(silence));
        THROWN(std::invalid_argument, f.account().setCallTimeout(bad));
        sdk::CallOptions call;
        call.timeout = bad;
        THROWN(std::invalid_argument, f.account().accountSummary(call));
        f.s.reset();
        THROWN(std::invalid_argument, trade(f.account(), "OrderSend", call));
        EXPECT_EQ(0, f.s.count("OrderSend"));
        sdk::WaitOptions wait;
        wait.timeout = bad;
        THROWN(std::invalid_argument, f.service().waitForResult(command, wait));
    }
    sdk::CancellationToken cancel;
    std::thread stopper([&] {
        std::this_thread::sleep_for(milliseconds(50));
        cancel.cancel();
    });
    EXPECT(cancel.waitFor(milliseconds::max()));  // no overflow: it really waits
    stopper.join();
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    auto stream = f.account().onTrade(handlers);
    EXPECT_EQ("INSUFFICIENT_FUNDS", THROWN(ApiException, stream.waitFor(milliseconds::max())).code());
}

TEST(a_slow_handler_gets_the_newest_list) {
    Fake f;
    std::atomic<int> events{0};
    std::mutex mutex;
    std::vector<long long> behind;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent& e) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            behind.push_back(f.s.lastSequence - static_cast<long long>(e.sequence()));
        }
        ++events;
        const long long from = f.s.lastSequence;
        mini::until([&] { return f.s.lastSequence >= from + 40; });  // 40 events come during each pause
        std::this_thread::sleep_for(milliseconds(100));
    };
    auto stream = f.account().onAccount(handlers);
    const auto enough = [&] { return events >= 4; };
    EXPECT(mini::until(enough) || mini::until(enough) || mini::until(enough) || mini::until(enough));  // 20 seconds on a busy machine
    stream.cancel();
    stream.wait();
    EXPECT(f.s.lastSequence > 100);
    for (std::size_t i = 2; i < behind.size(); ++i) EXPECT(behind[i] < 40);  // one event after the other would be 80 behind by now
}

TEST(a_slow_handler_gets_the_newest_price_of_every_symbol) {
    Fake f;
    f.s.quoteBurst = 60;
    std::mutex mutex;
    std::vector<std::string> seen;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent& e) {
        std::lock_guard<std::mutex> lock(mutex);
        seen.push_back(std::string(e.quote().symbol_id()) + " " + std::string(e.quote().bid().value()));
        if (seen.size() == 1) {  // all the others come meanwhile
            for (int i = 0; i < 6 && !mini::until([&] { return f.s.burstSent.load(); }); ++i) {
            }
            std::this_thread::sleep_for(milliseconds(1500));
        }
    };
    auto stream = f.account().onQuotes({"7", "8"}, handlers);
    EXPECT(mini::until([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return seen.size() >= 3;
    }));
    std::this_thread::sleep_for(milliseconds(100));
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(std::size_t(3), seen.size());  // the first event, then the newest of each symbol
    EXPECT_EQ("8 60", seen[1]);  // 8 waits longer: the first price of 7 was delivered at once
    EXPECT_EQ("7 60", seen[2]);
}

TEST(a_stream_object_that_was_moved_away_is_harmless) {
    Fake f;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    auto first = f.account().onAccount(handlers);
    auto second = std::move(first);
    first.cancel();
    first.wait();
    EXPECT_EQ(0, first.reconnects());
    EXPECT(!second.waitFor(milliseconds(50)));
}

TEST(a_stream_can_be_stopped_from_many_threads_at_any_moment) {
    Fake f;
    for (int round = 0; round < 100; ++round) {
        std::atomic<int> events{0};
        sdk::StreamHandlers handlers;
        handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
        auto stream = f.account().onAccount(handlers);
        std::vector<std::thread> stoppers;
        for (int i = 0; i < 3; ++i) {
            stoppers.emplace_back([&stream, round, i] {
                std::this_thread::sleep_for(std::chrono::microseconds(round * 60 * i));
                stream.cancel();
            });
        }
        stream.wait();  // a cancelled stream just ends
        for (auto& one : stoppers) one.join();
    }
}

TEST(the_account_may_be_destroyed_while_another_thread_waits_in_it) {
    Fake f;
    f.s.symbolsDelayMs = 3000;
    f.s.tradeDelayMs = 3000;
    auto account = f.client();
    sdk::TradeLockerAccount* const raw = account.get();
    auto reading = std::async(std::launch::async, [&] { return THROWN(ApiException, raw->symbols()).statusCode(); });
    auto trading = std::async(std::launch::async, [&] { return THROWN(TradeOutcomeUnknown, trade(*raw, "OrderSend")).clientRequestId(); });
    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const api::StreamEvent&) {};
    auto stream = raw->onAccount(handlers);
    EXPECT(mini::until([&] { return f.s.count("Symbols") == 1 && f.s.count("OrderSend") == 1; }));
    account.reset();
    EXPECT_EQ(StatusCode::CANCELLED, reading.get());
    EXPECT_EQ(std::string(f.s.last<api::PlaceOrderRequest>("OrderSend").client_request_id()), trading.get());
    stream.wait();
}

TEST(decimal_differences_are_exact) {
    const auto difference = [](const char* a, const char* b) {
        const auto d = Decimal::difference(a, b);
        return d ? d->str() : std::string("nothing");
    };
    EXPECT_EQ("1000", difference("6000.25", "5000.25"));
    EXPECT_EQ("0.00000001", difference("1.00000001", "1"));
    EXPECT_EQ("0.9", difference("1", "0.1"));
    EXPECT_EQ("99999999999999999999.99", difference("100000000000000000000", "0.01"));
    EXPECT_EQ("0", difference("5", "5.00"));
    EXPECT_EQ("nothing", difference("1", "2"));
    EXPECT_EQ("nothing", difference("-1", "-2"));
}

// ---------------------------------------------------------------- after the third review

TEST(a_trade_is_refused_after_a_disconnect_and_after_a_lost_connect_to_another_account) {
    Fake f;
    const auto a = f.client(MY_ID);
    sdk::TradeLockerSugar g(*a);
    a->connect("42", "grant-1");
    f.s.symbolsDelayMs = 600;
    auto order = std::async(std::launch::async, [&] { return THROWN(ApiException, g.buyMarket("EURUSD", 1)); });
    EXPECT(mini::until([&] { return f.s.count("Symbols") == 1; }));
    a->disconnect();
    EXPECT_EQ("TERMINAL_INSTANCE_NOT_FOUND", THROWN(ApiException, trade(*a, "PositionClose")).code());
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::UNAVAILABLE;  // the service may have switched the id to account 2002
    THROWN(ApiException, a->connect("2002"));
    EXPECT_EQ("CONNECTION_CHANGED", order.get().code());
    EXPECT_EQ(0, f.s.count("OrderSend"));
    EXPECT_EQ(0, f.s.count("PositionClose"));
    f.s.symbolsDelayMs = 0;
    a->connect("42");  // the old account again: everything works
    g.buyMarket("EURUSD", 1);
    EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
}

TEST(a_connection_of_an_earlier_run_is_known_after_connect_by_token) {
    Fake f;
    const auto a = f.client(MY_ID);
    EXPECT(a->connectionIds().empty());
    f.s.tokenAccount = "42";
    a->connectByToken();
    EXPECT_EQ(std::size_t(1), a->connectionIds().size());
    EXPECT_EQ(std::string(MY_ID), a->connectionIds()[0]);
    // what was started now goes on after connect() to the same account
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    auto stream = a->onQuotes({"7"}, handlers);
    EXPECT(mini::until([&] { return events >= 1; }));
    a->connect("42", "grant-1");
    const int before = events;
    EXPECT(mini::until([&] { return events >= before + 2; }));
    EXPECT_EQ(std::size_t(1), a->connectionIds().size());
    EXPECT(a->disconnectAll().empty());
    EXPECT_EQ(1, f.s.count("Disconnect"));
    EXPECT(a->disconnectAll().empty());
    EXPECT_EQ(1, f.s.count("Disconnect"));  // it is closed, so nothing is sent again
}

TEST(a_stream_started_before_the_account_was_known_goes_on) {
    Fake f;
    const auto a = f.client(MY_ID);
    std::atomic<int> events{0};
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent&) { ++events; };
    auto stream = a->onQuotes({"7"}, handlers);  // a fixed id of an earlier run, nothing was asked yet
    EXPECT(mini::until([&] { return events >= 1; }));
    a->connect("42", "grant-1");
    const int before = events;
    EXPECT(mini::until([&] { return events >= before + 2; }));
    a->disconnect();  // from here on the id can become another account
    a->connect("2002");
    EXPECT_EQ("CONNECTION_CHANGED", THROWN(ApiException, stream.wait()).code());
}

TEST(disconnect_all_also_closes_a_fixed_id_that_was_never_connected_here) {
    Fake f;
    const auto a = f.client(MY_ID);
    { sdk::DisconnectAtEnd guard(*a); }
    EXPECT_EQ(1, f.s.count("Disconnect"));
    EXPECT_EQ(std::string(MY_ID), f.s.headersOf("Disconnect").id);
    EXPECT(f.account().disconnectAll().empty());  // no id at all: nothing to do
    EXPECT_EQ(1, f.s.count("Disconnect"));
}

TEST(disconnect_all_closes_every_connection_at_the_same_time) {
    Fake f;
    for (const char* id : {"42", "43", "44", "45"}) f.account().connect(id, "grant-1");
    f.s.disconnectTogether = 4;  // the fake answers when all four are there
    EXPECT(f.account().disconnectAll().empty());
    EXPECT_EQ(4, f.s.disconnectsMost.load());
    EXPECT_EQ(4, f.s.count("Disconnect"));
}

std::size_t liveAt(Fake& f) {
    std::lock_guard<std::mutex> lock(f.s.mutex);
    return f.s.live.size();
}

TEST(a_connect_on_its_way_is_not_cut_off_and_disconnect_waits_for_it) {
    for (const bool trial : {false, true}) {  // a trial key learns its id only from the answer
        Fake f;
        sdk::Options options;
        options.apiKey = trial ? "TRIAL" : "key-1";
        const auto a = f.client("", sdk::TestAccess::channelArguments(), options);
        f.s.realConnections = true;
        f.s.connectDelayMs = 1500;
        auto connecting = std::async(std::launch::async, [&] { a->connect("42", "grant-1"); });
        EXPECT(mini::until([&] { return f.s.count("Connect") == 1; }));
        a->close();  // a stop
        EXPECT_EQ(std::size_t(1), a->connectionIds().size());
        EXPECT(a->disconnectAll().empty());
        EXPECT_EQ(std::size_t(0), liveAt(f));
        connecting.get();
        EXPECT_EQ(1, f.s.count("Disconnect"));
        EXPECT_EQ(0, f.s.connectsCutOff.load());
        EXPECT(a->connectionIds().empty());
        EXPECT_EQ("CLIENT_CLOSED", THROWN(ApiException, a->connect("42")).code());
        EXPECT_EQ(1, f.s.count("Connect"));
    }
}

TEST(disconnect_of_one_id_waits_for_its_connect) {
    Fake f;
    const auto a = f.client(MY_ID);
    f.s.realConnections = true;
    f.s.connectDelayMs = 1000;
    auto connecting = std::async(std::launch::async, [&] { a->connect("42", "grant-1"); });
    EXPECT(mini::until([&] { return f.s.count("Connect") == 1; }));
    a->disconnect();
    connecting.get();
    EXPECT_EQ(std::size_t(0), liveAt(f));
    EXPECT_EQ(1, f.s.count("Disconnect"));
}

TEST(a_connect_that_timed_out_and_opens_late_is_closed) {
    for (const bool guarded : {false, true}) {
        Fake f;
        f.s.realConnections = true;
        f.s.connectDelayMs = 3000;
        f.account().setCallTimeout(milliseconds(500));
        std::vector<std::string> failed{"not told"};
        {
            std::optional<sdk::DisconnectAtEnd> guard;
            if (guarded) guard.emplace(f.account(), [&](const std::vector<std::string>& ids) { failed = ids; });
            EXPECT_EQ("DEADLINE_EXCEEDED", THROWN(ApiException, f.account().connect("42", "grant-1")).code());
            if (!guarded) {
                auto closing = std::async(std::launch::async, [&] { return f.account().disconnectAll(); });
                EXPECT(mini::until([&] { return f.s.count("Disconnect") >= 3; }));
                EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());  // not found, but that is not believed yet
                failed = closing.get();
            }
        }
        EXPECT(mini::until([&] { return f.s.connectsCutOff == 1; }));  // the fake's Connect is over
        EXPECT_EQ(std::size_t(0), liveAt(f));
        EXPECT(guarded ? failed == std::vector<std::string>{"not told"} : failed.empty());
        EXPECT(f.account().connectionIds().empty());
    }
}

TEST(not_found_after_an_unclear_connect_is_believed_after_5_seconds) {
    Fake f;
    f.s.realConnections = true;
    f.s.failConnects = 1;
    f.s.connectCode = grpc::StatusCode::UNAVAILABLE;
    const std::string id = THROWN(ApiException, f.account().connect("42", "grant-1")).connectionId();
    auto before = std::chrono::steady_clock::now();
    EXPECT_EQ("TERMINAL_INSTANCE_NOT_FOUND", THROWN(ApiException, f.account().disconnect(id)).code());
    EXPECT(std::chrono::steady_clock::now() - before >= milliseconds(4900));
    EXPECT(f.account().connectionIds().empty());
    // after a clear answer it is believed at once
    f.account().connect("43", "grant-1");
    {
        std::lock_guard<std::mutex> lock(f.s.mutex);
        f.s.live.clear();
    }
    before = std::chrono::steady_clock::now();
    EXPECT(f.account().disconnectAll().empty());
    EXPECT(std::chrono::steady_clock::now() - before < milliseconds(3000));
    EXPECT(f.account().connectionIds().empty());
    // an error in between is no proof: the id stays
    f.s.failConnects = 1;
    THROWN(ApiException, f.account().connect("44"));
    f.s.reset();
    auto closing = std::async(std::launch::async, [&] { return f.account().disconnectAll(); });
    EXPECT(mini::until([&] { return f.s.count("Disconnect") >= 2; }));
    f.s.failAll = grpc::StatusCode::UNAVAILABLE;
    EXPECT_EQ(std::size_t(1), closing.get().size());
    EXPECT_EQ(std::size_t(1), f.account().connectionIds().size());
}

TEST(a_late_connect_is_closed_also_when_an_older_connection_had_the_same_id) {
    Fake f;
    const auto a = f.client(MY_ID);
    f.s.realConnections = true;
    a->connect("42", "grant-1");
    f.s.connectDelayMs = 2500;  // long after the first Disconnect
    a->setCallTimeout(milliseconds(500));
    THROWN(ApiException, a->connect("2002"));
    EXPECT(a->disconnectAll().empty());  // the first Disconnect closes the older connection
    EXPECT(mini::until([&] { return f.s.connectsCutOff == 1; }));
    EXPECT_EQ(std::size_t(0), liveAt(f));
    EXPECT(a->connectionIds().empty());
}

TEST(a_connect_begun_during_a_disconnect_stays_in_the_list) {
    Fake f;
    const auto a = f.client(MY_ID);
    a->connect("42", "grant-1");
    f.s.disconnectDelayMs = 800;
    auto closing = std::async(std::launch::async, [&] { return a->disconnectAll(); });
    EXPECT(mini::until([&] { return f.s.count("Disconnect") == 1; }));
    a->connect("42");
    EXPECT_EQ(std::size_t(1), closing.get().size());  // nobody knows which of the two came last
    EXPECT_EQ(std::size_t(1), a->connectionIds().size());
    EXPECT(a->disconnectAll().empty());
    EXPECT(a->connectionIds().empty());
}

TEST(every_spelling_of_an_id_is_the_same_id) {
    const std::string lower = "0f8fad5b-d9cb-469f-a165-70867728950e";
    for (const std::string given : {"0F8FAD5B-D9CB-469F-A165-70867728950E", "0f8fad5bd9cb469fa16570867728950e", "0F8FAD5Bd9cb469fa16570867728950E"}) {
        Fake f;
        f.s.realConnections = true;
        const auto a = f.client(given);
        EXPECT_EQ(lower, a->id());
        sdk::TradeLockerSugar g(*a);
        // S51: the same id for another account. Every order goes out with the symbol of its own account.
        a->connect("42", "grant-1");
        g.buyMarket("EURUSD", 1);
        EXPECT_EQ("7", f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id());
        a->disconnect(given);
        EXPECT(a->connectionIds().empty());
        a->connect("2002");
        sdk::TradeOptions on;
        on.connectionId = given;
        on.clientRequestId = "request-" + given.substr(0, 4);
        const auto sent = g.buyMarket("EURUSD", 1, on);
        EXPECT(f.s.last<api::PlaceOrderRequest>("OrderSend").symbol_id() != "7");
        EXPECT_EQ(lower, f.s.headersOf("OrderSend").id);
        EXPECT_EQ(lower, sent.connectionId());
        EXPECT_EQ(on.clientRequestId, f.s.last<api::PlaceOrderRequest>("OrderSend").client_request_id());  // a request id is sent as it is
        // asking about it
        sdk::TradeLockerService service(*a);
        sdk::WaitOptions wait;
        wait.connectionId = given;
        service.waitForResult("OrderSend", on.clientRequestId, wait);
        EXPECT_EQ(lower, f.s.headersOf("GetCommand").id);
        service.waitForResult(sent.message(), wait);
        EXPECT_EQ(lower, f.s.headersOf("GetCommand").id);
        EXPECT_EQ(lower, service.resolveOutcome(TradeOutcomeUnknown("OrderSend", on.clientRequestId, sdk::StatusCode::UNAVAILABLE, "", given))->connectionId());
        EXPECT_EQ(lower, f.s.headersOf("GetCommand").id);
        EXPECT_EQ(lower, *a->connectionOf("OrderSend", on.clientRequestId));
        // An order that began on the old account, and a Connect to another one that is late or lost: nothing may reach the other account.
        f.s.reset();
        f.s.connectDelayMs = 1500;
        auto connecting = std::async(std::launch::async, [&] { a->connect("42"); });
        EXPECT(mini::until([&] { return f.s.count("Connect") == 1; }));
        EXPECT_EQ("CONNECTION_CHANGED", THROWN(ApiException, g.buyMarket("EURUSD", 1)).code());
        EXPECT_EQ("CONNECTION_CHANGED", THROWN(ApiException, g.buyMarket("EURUSD", 1, on)).code());
        connecting.get();
        f.s.connectDelayMs = 0;
        f.s.symbolsDelayMs = 800;
        auto order = std::async(std::launch::async, [&] { return THROWN(ApiException, g.buyMarket("EURUSD", 1, on)).code(); });
        EXPECT(mini::until([&] { return f.s.count("Symbols") >= 1; }));
        f.s.failConnects = 1;
        f.s.connectCode = grpc::StatusCode::UNAVAILABLE;
        THROWN(ApiException, a->connect("2002"));
        EXPECT_EQ("CONNECTION_CHANGED", order.get());
        EXPECT_EQ(0, f.s.count("OrderSend"));
        EXPECT_EQ(std::size_t(1), a->connectionIds().size());
        EXPECT(a->disconnectAll().empty());
    }
}

TEST(a_fixed_id_of_an_earlier_run_is_closed_after_any_use) {
    for (const std::string use : {"trade", "stream", "failed read", "lost answer", "lost trade", "read", "nothing"}) {
        Fake f;
        f.s.realConnections = true;
        f.s.live[MY_ID] = "42";  // an earlier run left it open
        const auto a = f.client(MY_ID);
        sdk::StreamHandlers handlers;
        handlers.onEvent = [](const api::StreamEvent&) {};
        if (use == "trade") trade(*a, "PositionClose");
        if (use == "stream") {
            auto stream = a->onAccount(handlers);
            EXPECT(mini::until([&] { return f.s.count("OnAccount") == 1; }));
        }
        if (use == "failed read" || use == "lost answer") {
            f.s.failAll = use == "failed read" ? grpc::StatusCode::PERMISSION_DENIED : grpc::StatusCode::DEADLINE_EXCEEDED;
            THROWN(ApiException, a->accountSummary());
        }
        if (use == "lost trade") {
            f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
            THROWN(TradeOutcomeUnknown, trade(*a, "PositionClose"));
        }
        if (use == "read") a->accountSummary();
        f.s.failAll = 0;
        EXPECT(a->disconnectAll().empty());
        EXPECT_EQ(std::size_t(0), liveAt(f));
        // It is closed. When another program opens it again and it is used here, it counts again.
        const int before = f.s.count("Disconnect");
        EXPECT(a->disconnectAll().empty());
        EXPECT_EQ(before, f.s.count("Disconnect"));
        {
            std::lock_guard<std::mutex> lock(f.s.mutex);
            f.s.live[MY_ID] = "42";
        }
        a->accountSummary();
        EXPECT(a->disconnectAll().empty());
        EXPECT_EQ(std::size_t(0), liveAt(f));
    }
}

TEST(the_json_text_of_a_message_with_a_quote_does_not_fail) {
    api::ConnectRequest request;
    request.set_account_id("a\"b\\c\n");
    std::string json;
    EXPECT(google::protobuf::util::MessageToJsonString(request, &json).ok());
    EXPECT(json.find("a\\\"b") != std::string::npos);
    EXPECT(!request.DebugString().empty());
}

// Nothing of the SDK that holds a secret can be printed by mistake.
template <class T, class = void>
struct CanPrint : std::false_type {};
template <class T>
struct CanPrint<T, std::void_t<decltype(std::declval<std::ostream&>() << std::declval<const T&>())>> : std::true_type {};
static_assert(!CanPrint<sdk::TradeLockerAccount>::value && !CanPrint<sdk::TradeLockerService>::value && !CanPrint<sdk::TradeLockerSugar>::value && !CanPrint<sdk::Options>::value);
static_assert(!CanPrint<sdk::ApiException>::value && !CanPrint<sdk::TradeCommand>::value && !CanPrint<sdk::CallOptions>::value && !CanPrint<sdk::MarketResult>::value);

TEST(a_connection_id_with_a_line_break_is_refused_at_once) {
    Fake f;
    const auto command = f.sugar().buyMarket("EURUSD", 1);
    const api::Command raw = command.message();
    for (const std::string bad : {"0f8fad5b\n", "0f8fad5b\r", "caf\xc3\xa9"}) {
        sdk::WaitOptions wait;
        wait.connectionId = bad;
        THROWN(std::invalid_argument, f.service().waitForResult(command, wait));
        THROWN(std::invalid_argument, f.service().waitForResult(raw, wait));
        THROWN(std::invalid_argument, f.service().waitForResult("OrderSend", "request-1", wait));
        THROWN(std::invalid_argument, f.service().resolveOutcome(TradeOutcomeUnknown("OrderSend", "request-1", StatusCode::UNAVAILABLE, "", bad)));
        THROWN(std::invalid_argument, f.account().disconnect(bad));
    }
    EXPECT_EQ(0, f.s.count("GetCommand"));
    EXPECT_EQ(0, f.s.count("Disconnect"));
}

TEST(a_busy_symbol_does_not_push_itself_back_for_ever) {
    Fake f;
    f.s.busySymbols = true;  // 7 comes every 5 ms, 8 every 60 ms
    std::mutex mutex;
    std::map<std::string, int> seen;
    int total = 0;
    sdk::StreamHandlers handlers;
    handlers.onEvent = [&](const api::StreamEvent& e) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++seen[std::string(e.quote().symbol_id())];
            ++total;
        }
        std::this_thread::sleep_for(milliseconds(100));
    };
    auto stream = f.account().onQuotes({"7", "8"}, handlers);
    EXPECT(mini::until([&] {
        std::lock_guard<std::mutex> lock(mutex);
        return total >= 16;
    }));
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT(seen["7"] >= 5);
    EXPECT(seen["8"] >= 5);
}

// Units that may be unknown do not compile: "not known" must never mean "everything".
template <class T, class = void>
struct CanClose : std::false_type {};
template <class T>
struct CanClose<T, std::void_t<decltype(std::declval<sdk::TradeLockerSugar&>().close(std::string(), std::declval<T>()))>> : std::true_type {};
static_assert(CanClose<Decimal>::value && CanClose<int>::value && CanClose<const char*>::value && CanClose<sdk::TradeOptions>::value);
static_assert(!CanClose<std::optional<Decimal>>::value && !CanClose<double>::value);

// ---------------------------------------------------------------- values

// Binary floating point, bool, characters and null do not compile.
static_assert(!std::is_constructible_v<Decimal, double>);
static_assert(!std::is_constructible_v<Decimal, float>);
static_assert(!std::is_constructible_v<Decimal, long double>);
static_assert(!std::is_constructible_v<Decimal, bool>);
static_assert(!std::is_constructible_v<Decimal, char>);
static_assert(!std::is_constructible_v<Decimal, std::nullptr_t>);
static_assert(!std::is_constructible_v<std::optional<Decimal>, double>);
static_assert(std::is_constructible_v<Decimal, int> && std::is_constructible_v<Decimal, unsigned long long> && std::is_constructible_v<Decimal, const char*>);

TEST(decimals_are_exact) {
    EXPECT_EQ("1000.50", sdk::dec("1000.50").value());
    EXPECT_EQ("0.00001", sdk::dec("0.00001").value());
    EXPECT_EQ("1000", sdk::dec(1000).value());
    EXPECT_EQ("-9223372036854775808", sdk::dec(std::numeric_limits<long long>::min()).value());
    EXPECT_EQ("18446744073709551615", sdk::dec(std::numeric_limits<unsigned long long>::max()).value());
    EXPECT_EQ("1234567890123456789012345678901.23", sdk::dec("1234567890123456789012345678901.23").value());
    EXPECT(Decimal("1000.50") == Decimal("1000.5"));
    EXPECT(Decimal("007.10") == Decimal("7.1"));
    EXPECT(Decimal("-0.0") == Decimal(0));
    EXPECT(Decimal("100") != Decimal("10"));
    EXPECT(Decimal("-1") != Decimal("1"));
    EXPECT_EQ(0, Decimal("-0.00").sign());
    EXPECT_EQ(-1, Decimal("-0.01").sign());
    EXPECT_EQ(1, Decimal("0.01").sign());
    THROWN(std::invalid_argument, Decimal(static_cast<const char*>(nullptr)));
    THROWN(std::invalid_argument, Decimal(std::string("1\0", 2)));
}

TEST(a_missing_value_is_nothing_not_zero) {
    EXPECT(!sdk::toDecimal(api::DecimalValue()));
    EXPECT(!sdk::toDecimal(api::AccountSummaryReply().equity()));
    api::DecimalValue value;
    value.set_value("0");
    EXPECT(sdk::toDecimal(value) == Decimal(0));
    for (const char* bad : {"abc", "NaN"}) {
        value.set_value(bad);
        THROWN(std::invalid_argument, sdk::toDecimal(value));
    }
}

TEST(errors_without_a_reason_use_the_status_name) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::FAILED_PRECONDITION;
    for (const char* detail : {"", "no reason here", "AB: too short", "lower: no"}) {
        f.s.tradeDetail = detail;
        const auto e = THROWN(ApiException, trade(f.account(), "OrderSend"));
        EXPECT_EQ("FAILED_PRECONDITION", e.code());
        EXPECT_EQ(std::string(detail), e.message());
        EXPECT(std::string(e.what()).size() > 0);
    }
}

int main(int argc, char** argv) { return mini::runAll(argc, argv); }
