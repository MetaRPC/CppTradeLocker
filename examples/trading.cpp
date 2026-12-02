// Opens the smallest EURUSD position on a DEMO account, protects it, and closes it again.
// It does not start when you already have a EURUSD position, and it closes only the units its own order bought.
#include "sign_in.hpp"

#include <chrono>
#include <optional>
#include <thread>

namespace sdk = metarpc::tradelocker;

namespace {

/// Prints a warning at the end of the example, whatever the way out is, unless the position is known to be closed.
class OpenWarning {
public:
    ~OpenWarning() {
        if (!mayBeOpen) return;
        const std::string text = id.empty() ? "WARNING: a position may be open. Check your account." : "WARNING: position " + id + " may still be open. Check your account.";
        std::cout << text << std::endl;
        if (!std::cout) std::cerr << text << std::endl;  // the output was closed, for example by a pipe
    }
    bool mayBeOpen = false;
    std::string id;
};

/// Two percent below a price, with the same number of decimals. Whole numbers only: no binary floating point.
sdk::Decimal twoPercentBelow(const sdk::Decimal& price) {
    std::string digits = price.str();
    const std::size_t point = digits.find('.');
    const std::size_t decimals = point == std::string::npos ? 0 : digits.size() - point - 1;
    if (point != std::string::npos) digits.erase(point, 1);
    std::string text = std::to_string(std::stoll(digits) * 98 / 100);
    if (decimals == 0) return text;
    while (text.size() <= decimals) text.insert(text.begin(), '0');
    return text.substr(0, text.size() - decimals) + "." + text.substr(text.size() - decimals);
}

void print(const char* what, const sdk::TradeCommand& command) {
    std::cout << what << ": " << sdk::api::CommandState_Name(command.state()) << " " << command.error_code() << std::endl;
}

void print(const char* what, const sdk::ApiException& error) { std::cout << what << ": " << error.code() << " " << error.message() << std::endl; }

/// Sends the close once, waits for the result and looks whether the position is gone. It is not stopped by Ctrl+C.
/// Without units it closes the whole position: only for one that this example opened.
void closeOnce(sdk::TradeLockerSugar& sugar, OpenWarning& warning, const std::optional<sdk::Decimal>& units) {
    sdk::TradeLockerService& service = sugar.service();
    try {
        print("close", service.waitForResult(units ? sugar.close(warning.id, *units) : sugar.close(warning.id)));
    } catch (const sdk::TradeOutcomeUnknown& lost) {
        print("close", lost);  // never sent again: first find out what happened
        try {
            const auto found = service.resolveOutcome(lost);
            std::cout << "outcome of the close: " << (found ? std::string(sdk::api::CommandState_Name(found->state())) : std::string("no record")) << std::endl;
        } catch (const sdk::ApiException& error) {
            print("outcome of the close", error);
        }
    } catch (const sdk::ApiException& error) {
        print("close", error);
    }
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(500));
        try {
            bool open = false;
            for (const auto& position : service.positions()) open = open || position.id() == warning.id;
            if (open) continue;
            warning.mayBeOpen = false;
            std::cout << "position " << warning.id << " is closed" << std::endl;
            return;
        } catch (const sdk::ApiException& error) {
            print("reading the positions", error);
        }
    }
}

}  // namespace

void trading(sdk::TradeLockerAccount& account, const sdk::CancellationToken& stop) {
    sdk::TradeLockerService service(account);
    sdk::TradeLockerSugar sugar(service);
    const sdk::Decimal units = sdk::toDecimal(service.symbol("EURUSD").min_quantity()).value_or(1000);
    if (!service.positions("EURUSD").empty()) {
        std::cout << "You already have a EURUSD position. This example needs an account without one, so it does nothing." << std::endl;
        return;
    }
    if (stop.cancelled()) throw examples::Stopped();  // nothing was sent yet

    OpenWarning warning;
    sdk::MarketResult bought;
    bool stopped = false;
    try {
        warning.mayBeOpen = true;
        sdk::TradeOptions options;
        options.cancel = stop;
        bought = sugar.buyMarketAndWait("EURUSD", units, options);  // sends the order once, waits for the result and finds the position
    } catch (const sdk::MarketStopped& stop_) {
        print("buy", stop_);
        bought = stop_.result();
        stopped = true;
    } catch (const sdk::TradeOutcomeUnknown& lost) {
        print("buy", lost);  // nobody knows. Never send it again blindly
        return;
    } catch (...) {
        warning.mayBeOpen = false;  // refused, or never sent
        if (stop.cancelled()) throw examples::Stopped();
        throw;
    }
    print("buy", bought.command);
    if (!bought.note.empty()) std::cout << bought.note << std::endl;
    if (bought.command.state() == sdk::api::REJECTED || bought.command.state() == sdk::api::EXPIRED_BEFORE_DISPATCH) {
        warning.mayBeOpen = false;
        return;
    }
    if (stopped && !bought.position) {  // there was no EURUSD position before, so a single one now is the one of this order
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const auto now = service.positions("EURUSD");
        if (now.size() == 1 && now[0].side() == "buy") {
            bought.position = now[0];
            bought.filled = sdk::toDecimal(now[0].quantity());
        }
    }
    if (!bought.position) return;
    warning.id = std::string(bought.position->id());
    std::cout << "position " << warning.id << " size " << bought.position->quantity().value() << std::endl;

    if (bought.existedBefore) {  // opened by somebody else in the meantime: its stop is not ours, and only our own units may be closed
        if (bought.filled && bought.filled->sign() > 0) closeOnce(sugar, warning, bought.filled);
        return;
    }
    const auto price = sdk::toDecimal(bought.position->price());
    if (!stopped && !stop.cancelled() && price) {
        try {
            sdk::TradeOptions options;
            options.cancel = stop;
            sdk::WaitOptions wait;
            wait.cancel = stop;
            print("protect", service.waitForResult(sugar.protect(warning.id, twoPercentBelow(*price), std::nullopt, options), wait));
        } catch (const sdk::ApiException& error) {
            print("protect", error);  // refused, unknown or stopped: the position is closed next
        }
    }
    if (!bought.filled && bought.position->side() != "buy") return;  // not clear whose position this is: the warning says so
    closeOnce(sugar, warning, bought.filled);
}

#ifndef METARPC_EXAMPLES_NO_MAIN
int main() { return examples::runSignedIn(trading); }
#endif
