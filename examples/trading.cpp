// Opens the smallest EURUSD position on a DEMO account, protects it, and closes it again.
#include "sign_in.hpp"

namespace sdk = metarpc::tradelocker;

namespace {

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

void print(const char* what, const sdk::api::Command& command) {
    std::cout << what << ": " << sdk::api::CommandState_Name(command.state()) << " " << command.error_code() << "\n";
}

}  // namespace

void trading(sdk::TradeLockerAccount& account) {
    sdk::TradeLockerService service(account);
    sdk::TradeLockerSugar sugar(service);
    const sdk::Decimal units = sdk::toDecimal(service.symbol("EURUSD").min_quantity()).value_or(1000);
    std::string openId;
    try {
        // Sends the order once, waits for the result and finds the position.
        const sdk::MarketResult bought = sugar.buyMarketAndWait("EURUSD", units);
        print("buy", bought.command);
        if (!bought.position) {
            std::cout << "WARNING: " << bought.note << "\n";
            return;
        }
        const std::string id(bought.position->id());
        openId = id;
        std::cout << "position " << id << " size " << bought.position->quantity().value() << "\n";

        const auto price = sdk::toDecimal(bought.position->price());
        if (price) print("protect", service.waitForResult(sugar.protect(id, twoPercentBelow(*price))));

        print("close", service.waitForResult(sugar.close(id)));
        for (const auto& position : service.positions("EURUSD")) {
            if (position.id() == id) std::cout << "WARNING: position " << id << " is still open with size " << position.quantity().value() << "\n";
        }
    } catch (const sdk::TradeOutcomeUnknown& lost) {
        if (!openId.empty()) std::cout << "WARNING: position " << openId << " may still be open.\n";
        // The answer was lost. Ask what happened. Never send the order again blindly.
        const auto found = service.resolveOutcome(lost);
        std::cout << "WARNING: outcome of " << lost.operation() << ": " << (found ? std::string(sdk::api::CommandState_Name(found->state())) : std::string("no record"))
                  << ". A position may be open: check your positions.\n";
    } catch (const sdk::ApiException&) {
        if (!openId.empty()) std::cout << "WARNING: position " << openId << " may still be open.\n";
        throw;
    }
}

#ifndef METARPC_EXAMPLES_NO_MAIN
int main() { return examples::runSignedIn(trading); }
#endif
