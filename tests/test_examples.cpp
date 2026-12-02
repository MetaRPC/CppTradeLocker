// The examples run from start to end against the fake service.
#include "fake_service.hpp"
#include "mini_test.hpp"
#include "sign_in.hpp"

#include <iostream>
#include <sstream>
#include <stdexcept>

void quickstart(sdk::TradeLockerAccount& account);
void streaming(sdk::TradeLockerAccount& account);
extern int streamingSeconds;
void trading(sdk::TradeLockerAccount& account);
void lowLevel(sdk::TradeLockerAccount& account);

namespace {

/// What the example printed.
std::string run(Fake& fake, void (*example)(sdk::TradeLockerAccount&)) {
    fake.signIn();
    std::ostringstream text;
    std::streambuf* const before = std::cout.rdbuf(text.rdbuf());
    try {
        example(fake.account());
    } catch (...) {
        std::cout.rdbuf(before);
        throw;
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

TEST(example_trading_closes_what_it_opened) {
    Fake f;
    f.s.tradeState = api::COMPLETED;
    const auto text = run(f, trading);
    EXPECT(has(text, "buy: COMPLETED") && has(text, "protect: COMPLETED") && has(text, "close: COMPLETED"));
    EXPECT(has(text, "still open"));  // the fake never removes it, and the example notices
    EXPECT_EQ("1.07800", f.s.last<api::ModifyPositionRequest>("PositionModify").stop_loss().value().value());
    EXPECT_EQ("p9", f.s.last<api::ClosePositionRequest>("PositionClose").position_id());
    EXPECT_EQ("1000.50", f.s.last<api::ClosePositionRequest>("PositionClose").quantity().value());
    EXPECT_EQ("1000", f.s.last<api::PlaceOrderRequest>("OrderSend").quantity().value());
}

TEST(example_trading_does_not_send_a_lost_order_again) {
    Fake f;
    f.s.tradeFailure = grpc::StatusCode::UNAVAILABLE;
    f.s.commandMissing = 1000;
    EXPECT(has(run(f, trading), "WARNING: outcome of OrderSend: no record"));
    EXPECT_EQ(1, f.s.count("OrderSend"));
    EXPECT_EQ(0, f.s.count("PositionClose"));
}

TEST(example_trading_warns_when_it_fails_with_an_open_position) {
    Fake f;
    f.s.tradeState = api::COMPLETED;
    f.s.onTrade = [](const std::string& operation, int, api::Command*) {
        return operation == "PositionModify" ? failure(grpc::StatusCode::FAILED_PRECONDITION, "MARKET_CLOSED: later") : grpc::Status::OK;
    };
    std::ostringstream text;
    std::streambuf* const before = std::cout.rdbuf(text.rdbuf());
    bool threw = false;
    try {
        trading(f.account());
    } catch (const sdk::ApiException& e) {
        threw = e.code() == "MARKET_CLOSED";
    }
    std::cout.rdbuf(before);
    EXPECT(threw && has(text.str(), "WARNING: position p9 may still be open"));
}

TEST(example_trading_warns_when_no_position_is_found) {
    Fake f;
    f.s.positions.clear();
    f.s.tradeState = api::COMPLETED;
    EXPECT(has(run(f, trading), "WARNING: No position was found"));
    EXPECT_EQ(0, f.s.count("PositionClose"));
}

namespace {

void setEnv(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

/// Runs the whole example, sign-in included, and returns its exit code.
int whole(Fake& f, void (*example)(sdk::TradeLockerAccount&), const char* number) {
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
    for (const char* name : {"MRPC_API_KEY", "TRADELOCKER_GRPC_SERVER", "TRADELOCKER_ACCOUNT_NUMBER"}) setEnv(name, "");
    return code;
}

void failing(sdk::TradeLockerAccount&) { throw std::runtime_error("mine"); }

}  // namespace

TEST(examples_always_disconnect) {
    Fake f;
    EXPECT_EQ(0, whole(f, quickstart, "1001"));
    EXPECT_EQ(1, f.s.count("Disconnect"));
    EXPECT_EQ(1, whole(f, failing, "1001"));
    EXPECT_EQ(2, f.s.count("Disconnect"));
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
