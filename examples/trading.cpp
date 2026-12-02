// Opens the smallest EURUSD position on a DEMO account, protects it, and closes it again.
// It does not start when you already have a EURUSD position, and it closes only the units its own order bought.
#include "sign_in.hpp"

#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace sdk = metarpc::tradelocker;

namespace {

/// Prints a warning at the end of the example, whatever the way out is, unless the position is known to be closed.
/// When the window is closed it prints it at once, before anything else.
class OpenWarning {
public:
    ~OpenWarning() {
        examples::CloseBeforeDisconnect::get().expect(false);
        print();
    }
    void print() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!mayBeOpen_) return;
        const std::string text = id_.empty() ? "WARNING: a position may be open. Check your account." : "WARNING: position " + id_ + " may still be open. Check your account.";
        std::cout << text << std::endl;
        if (!std::cout) std::cerr << text << std::endl;  // the output was closed, for example by a pipe
    }
    void mayBeOpen(bool open) {
        std::lock_guard<std::mutex> lock(mutex_);
        mayBeOpen_ = open;
        examples::CloseBeforeDisconnect::get().expect(open);
    }
    void position(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        id_ = id;
    }
    std::string id() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return id_;
    }

private:
    mutable std::mutex mutex_;
    bool mayBeOpen_ = false;
    std::string id_;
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

/// Sends the close once. When the window was closed, Disconnect waits for its answer.
sdk::TradeCommand sendClose(sdk::TradeLockerSugar& sugar, const std::string& id, const sdk::Decimal& units) {
    struct Answered {  // also after an error
        ~Answered() { examples::CloseBeforeDisconnect::get().answered(); }
    } answered;
    examples::CloseBeforeDisconnect::get().sent();
    return sugar.close(id, units);
}

/// Sends the close of exactly these units once, waits for the result and looks whether the position is gone. It is not stopped by Ctrl+C.
void closeOnce(sdk::TradeLockerSugar& sugar, OpenWarning& warning, const sdk::Decimal& units) {
    sdk::TradeLockerService& service = sugar.service();
    const std::string id = warning.id();
    try {
        print("close", service.waitForResult(sendClose(sugar, id, units)));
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
            for (const auto& position : service.positions()) open = open || position.id() == id;
            if (open) continue;
            warning.mayBeOpen(false);
            std::cout << "position " << id << " is closed" << std::endl;
            return;
        } catch (const sdk::ApiException& error) {
            print("reading the positions", error);
            if (error.code() == "TERMINAL_INSTANCE_NOT_FOUND") return;  // disconnected, because the window was closed
        }
    }
}

/// After a stop: asks what became of the order (it only reads) and returns the position that the order itself names. Any other position may be somebody else's.
std::optional<sdk::api::Position> ownPosition(sdk::TradeLockerService& service, const sdk::TradeOutcomeUnknown& lost) {
    try {
        sdk::WaitOptions wait;
        wait.timeout = std::chrono::seconds(10);
        const auto command = service.resolveOutcome(lost, wait);
        if (!command) return std::nullopt;
        const std::string id = command->position_id().empty() ? std::string(command->confirmed_position().id()) : command->position_id();
        if (id.empty()) return std::nullopt;
        for (int attempt = 0; attempt < 5; ++attempt) {  // a new position can take a moment to appear
            if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(300));
            for (const auto& position : service.positions()) {
                if (position.id() == id) return position;
            }
        }
    } catch (const sdk::ApiException& error) {
        print("asking about the order", error);
    }
    return std::nullopt;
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
    const examples::AtWindowClose closed([&warning] { warning.print(); });
    sdk::MarketResult bought;
    bool stopped = false;
    try {
        warning.mayBeOpen(true);
        sdk::TradeOptions options;
        options.cancel = stop;
        bought = sugar.buyMarketAndWait("EURUSD", units, options);  // sends the order once, waits for the result and reads its position
    } catch (const sdk::TradeOutcomeUnknown& lost) {
        print("buy", lost);  // stopped, or nobody knows what happened. Never send it again blindly
        if (!stop.cancelled()) return;
        stopped = true;
        bought.position = ownPosition(service, lost);
        if (bought.position) {
            const auto size = sdk::toDecimal(bought.position->quantity());
            const auto rest = size ? sdk::Decimal::difference(units, *size) : std::nullopt;
            if (bought.position->side() == "buy" && rest && rest->sign() >= 0) bought.filled = size;  // more than we ordered is not only ours
        }
    } catch (...) {
        warning.mayBeOpen(false);  // refused, or never sent
        if (stop.cancelled()) throw examples::Stopped();
        throw;
    }
    if (!stopped) {
        print("buy", bought.command);
        if (!bought.note.empty()) std::cout << bought.note << std::endl;
        if (bought.command.state() == sdk::api::REJECTED || bought.command.state() == sdk::api::EXPIRED_BEFORE_DISPATCH) {
            warning.mayBeOpen(false);
            return;
        }
    }
    if (!bought.position) return;  // not known which position is ours: the warning says so, and nothing is closed or changed
    warning.position(std::string(bought.position->id()));
    std::cout << "position " << warning.id() << " size " << bought.position->quantity().value() << std::endl;
    if (!bought.filled) return;  // not known how much of it is ours

    if (bought.existedBefore) {  // opened by somebody else in the meantime: its stop is not ours, and only our own units may be closed
        closeOnce(sugar, warning, *bought.filled);
        return;
    }
    const auto price = sdk::toDecimal(bought.position->price());
    if (!stopped && !stop.cancelled() && price) {
        try {
            sdk::TradeOptions options;
            options.cancel = stop;
            sdk::WaitOptions wait;
            wait.cancel = stop;
            print("protect", service.waitForResult(sugar.protect(warning.id(), twoPercentBelow(*price), std::nullopt, options), wait));
        } catch (const sdk::ApiException& error) {
            print("protect", error);  // refused, unknown or stopped: the position is closed next
        }
    }
    closeOnce(sugar, warning, *bought.filled);
}

#ifndef METARPC_EXAMPLES_NO_MAIN
int main() { return examples::runSignedIn(trading); }
#endif
