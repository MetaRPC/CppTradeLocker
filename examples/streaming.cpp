// Prints live EURUSD prices for 30 seconds. Sends no orders.
#include "sign_in.hpp"

#include <chrono>

namespace sdk = metarpc::tradelocker;

int streamingSeconds = 30;

void streaming(sdk::TradeLockerAccount& account, const sdk::CancellationToken& stop) {
    sdk::TradeLockerService service(account);
    const std::string symbolId(service.symbol("EURUSD").id());

    sdk::StreamHandlers handlers;
    handlers.onEvent = [](const sdk::api::StreamEvent& event) {
        if (event.has_quote()) std::cout << event.quote().bid().value() << " / " << event.quote().ask().value() << std::endl;
    };
    handlers.onReconnect = [](const sdk::StreamReconnect& again) { std::cout << again.stream << " subscribes again after " << again.reason.code() << std::endl; };

    sdk::Stream stream = account.onQuotes({symbolId}, handlers);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(streamingSeconds);
    while (!stop.cancelled() && std::chrono::steady_clock::now() < until) stream.waitFor(std::chrono::milliseconds(50));  // throws when the stream ended with an error
    stream.cancel();
    stream.wait();
    std::cout << "stream ended" << std::endl;
}

#ifndef METARPC_EXAMPLES_NO_MAIN
int main() { return examples::runSignedIn(streaming); }
#endif
