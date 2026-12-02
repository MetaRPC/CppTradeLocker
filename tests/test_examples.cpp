// The examples run from start to end against the fake service.
#include "fake_service.hpp"
#include "mini_test.hpp"
#include "sign_in.hpp"

#include <csignal>
#include <functional>
#include <future>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>

void quickstart(sdk::TradeLockerAccount& account, const sdk::CancellationToken& stop);
void streaming(sdk::TradeLockerAccount& account, const sdk::CancellationToken& stop);
extern int streamingSeconds;
void trading(sdk::TradeLockerAccount& account, const sdk::CancellationToken& stop);
void lowLevel(sdk::TradeLockerAccount& account, const sdk::CancellationToken& stop);

namespace {

/// What the example printed.
std::string run(Fake& fake, void (*example)(sdk::TradeLockerAccount&, const sdk::CancellationToken&), const sdk::CancellationToken& stop = {}) {
    fake.signIn();
    std::ostringstream text;
    std::streambuf* const before = std::cout.rdbuf(text.rdbuf());
    try {
        example(fake.account(), stop);
    } catch (const std::exception& error) {
        text << "threw " << error.what();
    }
    std::cout.rdbuf(before);
    return text.str();
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

}  // namespace

TEST(example_quickstart) {
    Fake f;
    const auto text = run(f, quickstart);
    EXPECT(has(text, "balance 10000.12345678 USD, equity not available"));
    EXPECT(has(text, "EURUSD 1.10001 / not available"));
}

TEST(example_streaming) {
    Fake f;
    streamingSeconds = 1;
    const auto text = run(f, streaming);
    EXPECT(has(text, "1.10001 / "));
    EXPECT(has(text, "stream ended"));
}

TEST(example_low_level) {
    Fake f;
    const auto text = run(f, lowLevel);
    EXPECT(has(text, "fake"));
    EXPECT(has(text, "1 bars of EURUSD"));
}

namespace {

/// A broker for the trading example: an order opens p9, a close removes it.
void simpleBroker(Fake& f) {
    f.s.positions.clear();
    f.s.tradeState = api::COMPLETED;
    f.s.onTrade = [&f](const std::string& operation, int, api::Command*) {
        std::lock_guard<std::mutex> lock(f.s.mutex);
        if (operation == "OrderSend") {
            f.s.positions.push_back(position("p9", "7", "1000"));
            f.s.commandPositionId = "p9";
        }
        if (operation == "PositionClose") f.s.positions.clear();
        return grpc::Status::OK;
    };
}

/// The simple broker, with something special for one operation.
void brokerBut(Fake& f, const std::string& special, std::function<grpc::Status()> answer) {
    simpleBroker(f);
    const auto simple = f.s.onTrade;
    f.s.onTrade = [simple, special, answer](const std::string& operation, int nth, api::Command* reply) { return operation == special ? answer() : simple(operation, nth, reply); };
}

const char* const STILL_OPEN = "WARNING: position p9 may still be open";

}  // namespace

namespace {

void setEnv(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

/// Runs the whole example, sign-in included, and returns its exit code.
std::string wholeText;

int whole(Fake& f, void (*example)(sdk::TradeLockerAccount&, const sdk::CancellationToken&), const char* number) {
    setEnv("MRPC_API_KEY", "key-1");
    setEnv("TRADELOCKER_GRPC_SERVER", "http://" + f.address());
    setEnv("TRADELOCKER_ACCOUNT_NUMBER", number);
    setEnv("TRADELOCKER_EMAIL", "a@example.com");
    setEnv("TRADELOCKER_PASSWORD", "secret");
    setEnv("TRADELOCKER_SERVER", "DEMO");
    std::ostringstream out, err;
    std::streambuf* const before = std::cout.rdbuf(out.rdbuf());
    std::streambuf* const beforeErr = std::cerr.rdbuf(err.rdbuf());
    const int code = examples::runSignedIn(example);
    std::cout.rdbuf(before);
    std::cerr.rdbuf(beforeErr);
    wholeText = out.str() + err.str();
    for (const char* name : {"MRPC_API_KEY", "TRADELOCKER_GRPC_SERVER", "TRADELOCKER_ACCOUNT_NUMBER"}) setEnv(name, "");
    return code;
}

void failing(sdk::TradeLockerAccount&, const sdk::CancellationToken&) { throw std::runtime_error("mine"); }


}  // namespace

TEST(example_trading_protects_and_closes_what_it_opened) {
    Fake f;
    simpleBroker(f);
    const auto text = run(f, trading);
    EXPECT(has(text, "buy: COMPLETED") && has(text, "protect: COMPLETED") && has(text, "close: COMPLETED") && has(text, "is closed"));
    EXPECT(!has(text, "WARNING"));
    EXPECT_EQ("p9", f.s.last<api::ClosePositionRequest>("PositionClose").position_id());
    EXPECT_EQ("1000", f.s.last<api::ClosePositionRequest>("PositionClose").quantity().value());
    EXPECT_EQ("1000", f.s.last<api::PlaceOrderRequest>("OrderSend").quantity().value());
    EXPECT_EQ("1.07800", f.s.last<api::ModifyPositionRequest>("PositionModify").stop_loss().value().value());
}

TEST(example_trading_does_nothing_when_there_is_a_position_already) {
    Fake f;  // has positions in EURUSD
    const auto text = run(f, trading);
    EXPECT(has(text, "already have a EURUSD position") && !has(text, "WARNING"));
    for (const char* name : TRADES) EXPECT_EQ(0, f.s.count(name));
}

TEST(example_trading_still_closes_when_protecting_is_refused) {
    Fake f;
    brokerBut(f, "PositionModify", [] { return failure(grpc::StatusCode::FAILED_PRECONDITION, "MARKET_CLOSED: later"); });
    const auto text = run(f, trading);
    EXPECT(has(text, "protect: MARKET_CLOSED") && has(text, "close: COMPLETED") && !has(text, "WARNING"));
    EXPECT_EQ(1, f.s.count("PositionClose"));
}

TEST(example_trading_warns_when_the_close_is_refused_or_unknown_and_never_sends_it_again) {
    for (const auto code : {grpc::StatusCode::FAILED_PRECONDITION, grpc::StatusCode::UNAVAILABLE}) {
        Fake f;
        brokerBut(f, "PositionClose", [code] { return failure(code, code == grpc::StatusCode::UNAVAILABLE ? "" : "MARKET_CLOSED: later"); });
        EXPECT(has(run(f, trading), STILL_OPEN));
        EXPECT_EQ(1, f.s.count("PositionClose"));
    }
}

TEST(example_trading_warns_when_the_service_goes_away_after_the_buy) {
    Fake f;
    brokerBut(f, "PositionModify", [&f] {
        f.s.failAll = grpc::StatusCode::PERMISSION_DENIED;  // from now on everything else is refused
        return failure(grpc::StatusCode::PERMISSION_DENIED, "API_KEY_INVALID: no");
    });
    EXPECT(has(run(f, trading), STILL_OPEN));
}

TEST(example_trading_does_not_send_a_lost_order_again) {
    Fake f;
    f.s.positions.clear();
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    f.s.commandMissing = 1000;
    EXPECT(has(run(f, trading), "WARNING: a position may be open"));
    EXPECT_EQ(1, f.s.count("OrderSend"));
    EXPECT_EQ(0, f.s.count("PositionClose"));
}

TEST(example_trading_warns_when_no_position_is_found) {
    Fake f;
    f.s.positions.clear();
    f.s.tradeState = api::COMPLETED;
    EXPECT(has(run(f, trading), "WARNING: a position may be open"));
    EXPECT_EQ(0, f.s.count("PositionClose"));
}

TEST(example_trading_a_refused_order_gives_no_warning) {
    Fake f;
    f.s.positions.clear();
    f.s.tradeFailure = grpc::StatusCode::PERMISSION_DENIED;
    f.s.tradeDetail = "API_KEY_READ_ONLY: no trading";
    EXPECT(!has(run(f, trading), "WARNING"));
    f.s.tradeFailure = 0;
    f.s.tradeState = api::REJECTED;
    EXPECT(!has(run(f, trading), "WARNING"));
}

TEST(example_trading_closes_only_its_own_units_of_an_older_position) {
    Fake f;
    f.s.positions.clear();
    f.s.tradeState = api::COMPLETED;
    f.s.onTrade = [&f](const std::string& operation, int, api::Command* reply) {
        std::lock_guard<std::mutex> lock(f.s.mutex);
        if (operation == "OrderSend") {
            reply->set_position_id("p9");
            f.s.positions = {position("p9", "7", "6000")};
        }
        if (operation == "PositionClose") f.s.positions = {position("p9", "7", "5000")};
        return grpc::Status::OK;
    };
    // Somebody else opened 5000 units after the example looked and before it bought.
    f.s.onOpenedOrders = [](int nth, api::Snapshot* reply) {
        if (nth == 2) *reply->add_positions() = position("p9", "7", "5000");
    };
    const auto text = run(f, trading);
    EXPECT_EQ(0, f.s.count("PositionModify"));  // the stop of the older position is not touched
    EXPECT_EQ(1, f.s.count("PositionClose"));
    EXPECT_EQ("1000", f.s.last<api::ClosePositionRequest>("PositionClose").quantity().value());
    EXPECT(has(text, "open before the order"));
}

TEST(example_trading_never_touches_a_position_that_is_not_its_own) {
    // Somebody else buys at the same moment. The size proves nothing: it can be the same.
    for (const char* size : {"1000", "5000"}) {
        for (const std::string how : {"no position id", "lost answer", "stopped", "stopped, and the order was killed", "more than ordered"}) {
            Fake f;
            f.s.positions.clear();
            f.s.tradeState = api::COMPLETED;
            sdk::CancellationToken stop;
            f.s.onTrade = [&](const std::string& operation, int, api::Command* reply) {
                if (operation != "OrderSend") return grpc::Status::OK;
                std::lock_guard<std::mutex> lock(f.s.mutex);
                f.s.positions = {position("p5", "7", how == "more than ordered" ? "5000" : size)};
                reply->clear_position_id();
                if (how == "more than ordered") reply->set_position_id("p5");
                if (how.compare(0, 7, "stopped") == 0) stop.cancel();
                if (how == "lost answer") return grpc::Status(grpc::StatusCode::UNAVAILABLE, "");
                return grpc::Status::OK;
            };
            if (how == "stopped, and the order was killed") f.s.commandPositionId = "p6";
            const auto text = run(f, trading, stop);
            EXPECT(has(text, how == "more than ordered" ? "WARNING: position p5 may still be open" : "WARNING: a position may be open"));
            EXPECT_EQ(1, f.s.count("OrderSend"));
            EXPECT_EQ(0, f.s.count("PositionModify"));
            EXPECT_EQ(0, f.s.count("PositionClose"));
        }
    }
}

TEST(example_trading_prints_its_warnings_first_when_the_window_is_closed) {
    Fake f;
    simpleBroker(f);
    const auto simple = f.s.onTrade;
    f.s.onTrade = [&, simple](const std::string& operation, int nth, api::Command* reply) {
        if (operation == "PositionModify") {
            std::thread([] { examples::StopOnSignal::windowClosed(); }).detach();
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));  // a slow broker
        }
        if (operation == "PositionClose") std::this_thread::sleep_for(std::chrono::milliseconds(6000));  // longer than Windows waits
        return simple(operation, nth, reply);
    };
    auto after = std::async(std::launch::async, [&] {  // how long after the close the Disconnect came
        mini::until([&] { return f.s.count("PositionClose") == 1; });
        const auto from = std::chrono::steady_clock::now();
        mini::until([&] { return f.s.count("Disconnect") >= 1; });
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
    });
    whole(f, trading, "1001");
    const auto waited = after.get();
    EXPECT(waited >= 1700 && waited < 3500);  // 2 seconds after the close was sent, although it was not answered
    const auto window = wholeText.find("The window was closed"), position = wholeText.find(STILL_OPEN), connection = wholeText.find("may stay open and billed");
    EXPECT(position != std::string::npos && window != std::string::npos && connection != std::string::npos);
    EXPECT_EQ(1, f.s.count("PositionClose"));
}

TEST(example_trading_a_closed_window_never_lets_disconnect_overtake_the_close) {
    for (const int slow : {0, 1200}) {  // the close waits behind a slow trade, as in the real service
        Fake f;
        simpleBroker(f);
        const auto simple = f.s.onTrade;
        std::mutex oneAtATime;
        std::atomic<bool> refused{false}, overtaken{false};
        f.s.onTrade = [&, simple](const std::string& operation, int nth, api::Command* reply) {
            if (operation == "PositionModify") {
                std::lock_guard<std::mutex> lock(oneAtATime);
                std::thread([] { examples::StopOnSignal::windowClosed(); }).detach();
                std::this_thread::sleep_for(std::chrono::milliseconds(300 + slow));  // goes on although the client has given up
                return simple(operation, nth, reply);
            }
            std::lock_guard<std::mutex> lock(oneAtATime);
            if (operation == "PositionClose") {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                overtaken = f.s.count("Disconnect") > 0;
                if (overtaken) {
                    refused = true;
                    return failure(grpc::StatusCode::NOT_FOUND, "TERMINAL_INSTANCE_NOT_FOUND: gone");
                }
            }
            return simple(operation, nth, reply);
        };
        const auto began = std::chrono::steady_clock::now();
        whole(f, trading, "1001");
        EXPECT(!overtaken && !refused);
        EXPECT(f.s.positions.empty());
        EXPECT_EQ(1, f.s.count("PositionClose"));
        EXPECT(f.s.count("Disconnect") >= 1);
        EXPECT(std::chrono::steady_clock::now() - began < std::chrono::seconds(15));
        EXPECT(wholeText.find(STILL_OPEN) < wholeText.find("close: "));
    }
}

TEST(disconnect_waits_for_the_close_but_not_for_ever) {
    auto& order = examples::CloseBeforeDisconnect::get();
    const auto waited = [&order] {
        const auto from = std::chrono::steady_clock::now();
        order.wait();
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - from).count();
    };
    order.expect(false);
    EXPECT(waited() < 300);  // nothing to close
    order.expect(true);
    const auto notSent = waited();
    EXPECT(notSent >= 1400 && notSent < 2500);
    order.sent();
    const auto notAnswered = waited();
    EXPECT(notAnswered >= 1900 && notAnswered < 3000);
    order.sent();
    auto later = std::async(std::launch::async, [&order] {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        order.answered();
    });
    const auto answered = waited();
    EXPECT(answered >= 400 && answered < 1500);
    EXPECT(waited() < 300);
    order.expect(false);
}

TEST(at_window_close_prints_before_it_acts_and_forgets_what_is_over) {
    std::string order;
    {
        const examples::AtWindowClose connection([&] { order += "b"; }, [&] { order += "d"; });
        {
            const examples::AtWindowClose position([&] { order += "a"; });
            examples::StopOnSignal::windowClosed();
        }
        EXPECT_EQ("abd", order);
        examples::StopOnSignal::windowClosed();
        EXPECT_EQ("abdbd", order);
    }
    examples::StopOnSignal::windowClosed();
    EXPECT_EQ("abdbd", order);
}

TEST(ctrl_c_ends_a_waiting_sign_in_at_once) {  // nothing is open yet, so the normal answer of the system is right
    Fake f;
    static void (*during)(int) = nullptr;
    during = SIG_ERR;
    const auto before = std::signal(SIGINT, SIG_DFL);
    f.s.onAuthenticate = [] {
        during = std::signal(SIGINT, SIG_DFL);
    };
    EXPECT_EQ(0, whole(f, quickstart, "1001"));
    EXPECT(during == SIG_DFL);
    std::signal(SIGINT, before == SIG_ERR ? SIG_DFL : before);
}

TEST(example_trading_stopped_before_the_buy_sends_nothing) {
    Fake f;
    simpleBroker(f);
    sdk::CancellationToken stop;
    stop.cancel();
    const auto text = run(f, trading, stop);
    EXPECT(has(text, "threw Stopped") && !has(text, "WARNING"));
    for (const char* name : TRADES) EXPECT_EQ(0, f.s.count(name));
}

TEST(example_trading_stopped_after_the_buy_closes_once) {
    for (const std::string when : {"OrderSend", "PositionModify"}) {
        Fake f;
        simpleBroker(f);
        const auto simple = f.s.onTrade;
        sdk::CancellationToken stop;
        f.s.onTrade = [&, simple](const std::string& operation, int nth, api::Command* reply) {
            if (operation == "OrderSend") f.s.commandState = api::DISPATCHING;  // as the real service: not completed before it has the position
            if (operation == when) {
                stop.cancel();
                std::this_thread::sleep_for(std::chrono::milliseconds(400));  // the example asks while the order is still on its way
            }
            const auto status = simple(operation, nth, reply);
            f.s.commandState = api::COMPLETED;
            return status;
        };
        const auto text = run(f, trading, stop);
        EXPECT(has(text, "is closed") && !has(text, "WARNING"));
        EXPECT_EQ(1, f.s.count("OrderSend"));
        EXPECT_EQ(1, f.s.count("PositionClose"));
        EXPECT(f.s.positions.empty());
    }
}

TEST(example_trading_stopped_while_it_reads_the_positions_does_not_buy) {
    Fake f;
    simpleBroker(f);
    f.s.onOpenedOrders = [](int nth, api::Snapshot*) {
        if (nth != 2) return;  // the last read before the order
        std::raise(SIGINT);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    };
    EXPECT_EQ(130, whole(f, trading, "1001"));
    for (const char* name : TRADES) EXPECT_EQ(0, f.s.count(name));
    EXPECT_EQ(1, f.s.count("Disconnect"));
}

TEST(example_a_second_ctrl_c_while_disconnecting_changes_nothing) {
    Fake f;
    simpleBroker(f);
    f.s.disconnectDelayMs = 400;
    const auto simple = f.s.onTrade;
    f.s.onTrade = [simple](const std::string& operation, int nth, api::Command* reply) {
        if (operation == "PositionModify") std::raise(SIGINT);  // the first one, while the stop loss is being set
        return simple(operation, nth, reply);
    };
    std::thread twice([&f] {
        mini::until([&f] { return f.s.count("Disconnect") == 1; });
        std::raise(SIGINT);
    });
    const int code = whole(f, trading, "1001");
    twice.join();
    if (code != 130 || !f.s.positions.empty()) mini::fail(__FILE__, __LINE__, std::to_string(code) + " " + wholeText);
    EXPECT_EQ(1, f.s.count("Disconnect"));
}

#ifdef SIGPIPE
TEST(stop_on_signal_survives_a_closed_pipe) {
    examples::StopOnSignal stop;
    std::raise(SIGPIPE);  // the usual answer would end this program
    EXPECT(!stop.stopped());
}
#endif

TEST(stop_on_signal_turns_ctrl_c_into_a_cancelled_token) {
    static volatile std::sig_atomic_t old = 0;
    const auto before = std::signal(SIGINT, [](int) { old = 1; });
    {
        examples::StopOnSignal stop;
        EXPECT(!stop.stopped());
        std::raise(SIGINT);
        EXPECT(stop.stopped());
        THROWN(examples::Stopped, stop.throwIfStopped());
        EXPECT(mini::until([&] { return stop.token().cancelled(); }));
        std::raise(SIGINT);  // a second Ctrl+C does not end the program either
        std::raise(SIGTERM);
        EXPECT_EQ(0, static_cast<int>(old));
    }
    std::raise(SIGINT);  // the earlier handler is back
    EXPECT_EQ(1, static_cast<int>(old));
    std::signal(SIGINT, before == SIG_ERR ? SIG_DFL : before);
    EXPECT(!examples::StopOnSignal().stopped());  // an earlier signal does not count
}

TEST(examples_always_disconnect) {
    Fake f;
    EXPECT_EQ(0, whole(f, quickstart, "1001"));
    EXPECT_EQ(1, f.s.count("Disconnect"));
    EXPECT_EQ(1, whole(f, failing, "1001"));
    EXPECT_EQ(2, f.s.count("Disconnect"));
    simpleBroker(f);
    const auto simple = f.s.onTrade;
    f.s.onTrade = [&, simple](const std::string& operation, int nth, api::Command* reply) {
        if (operation == "PositionModify") std::raise(SIGINT);  // Ctrl+C while the stop loss is being set
        return simple(operation, nth, reply);
    };
    EXPECT_EQ(130, whole(f, trading, "1001"));
    EXPECT_EQ(3, f.s.count("Disconnect"));
    EXPECT_EQ(1, f.s.count("PositionClose"));
    EXPECT(f.s.positions.empty());
    f.s.failConnects = 1;  // a connect without an answer is closed too
    f.s.connectCode = grpc::StatusCode::UNAVAILABLE;
    EXPECT_EQ(1, whole(f, quickstart, "1001"));
    EXPECT_EQ(4, f.s.count("Disconnect"));
    EXPECT_EQ(f.s.idsOf("Connect").back(), f.s.headersOf("Disconnect").id);
}

TEST(examples_refuse_live_accounts_and_unknown_numbers) {
    Fake f;
    f.s.accountLive = true;
    EXPECT_EQ(1, whole(f, quickstart, "1001"));
    f.s.accountLive = false;
    EXPECT_EQ(1, whole(f, quickstart, "9999"));
    f.s.noAccounts = true;
    EXPECT_EQ(1, whole(f, quickstart, "1001"));
    EXPECT_EQ(0, f.s.count("Connect"));
}
