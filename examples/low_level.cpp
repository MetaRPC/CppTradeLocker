// Raw requests and replies, without the service layer. Sends no orders.
#include "sign_in.hpp"

#include <chrono>
#include <cstdint>

namespace sdk = metarpc::tradelocker;

void lowLevel(sdk::TradeLockerAccount& account, const sdk::CancellationToken&) {
    const std::int64_t day = 24LL * 60 * 60 * 1000;
    const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();

    const auto capabilities = account.getCapabilities();
    std::cout << capabilities.provider() << ": order types";
    for (const auto& type : capabilities.order_types()) std::cout << " " << type;
    std::cout << "\n";

    const auto symbols = account.symbols();
    std::cout << symbols.instruments_size() << " instruments\n";
    if (symbols.instruments_size() > 0) {
        sdk::api::BarsRequest bars;
        bars.set_symbol_id(symbols.instruments(0).id());
        bars.set_period("H1");
        bars.set_from_ms(now - day);
        bars.set_to_ms(now);
        bars.set_limit(10);
        std::cout << account.bars(bars).bars_size() << " bars of " << symbols.instruments(0).name() << "\n";
    }

    sdk::api::HistoryRequest week;
    week.set_from_ms(now - 7 * day);
    week.set_to_ms(now);
    week.set_limit(100);
    std::cout << account.history(week).deals_size() << " deals in the last 7 days\n";
    const auto journal = account.journal();
    for (const auto& entry : journal.entries()) std::cout << entry.timestamp_ms() << " " << entry.kind() << " " << entry.message() << "\n";
}

#ifndef METARPC_EXAMPLES_NO_MAIN
int main() { return examples::runSignedIn(lowLevel); }
#endif
