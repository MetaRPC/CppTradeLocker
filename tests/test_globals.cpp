// Global objects: a global account and a global DisconnectAtEnd must still disconnect while the program ends.
#include "fake_service.hpp"

#include <iostream>

namespace {

Fake& fake() {
    static Fake* const never_destroyed = new Fake();  // the service outlives everything
    return *never_destroyed;
}

int failed = -1;

/// Destroyed last: says how it went.
struct Verdict {
    ~Verdict() {
        const int disconnects = fake().s.count("Disconnect");
        const bool ok = disconnects == 3 && failed == -1 && fake().s.idsOf("Disconnect").size() == 3;
        std::cout << (ok ? "ok    " : "FAIL  ") << "global objects disconnect at the end of the program: " << disconnects << " disconnects, " << failed << " failed" << std::endl;
        std::_Exit(ok ? 0 : 1);
    }
} verdict;

std::unique_ptr<sdk::TradeLockerAccount> account = fake().client();
sdk::DisconnectAtEnd guard(*account, [](const std::vector<std::string>& ids) { failed = static_cast<int>(ids.size()); });

}  // namespace

int main() {
    account->connect("42", "grant-1");
    account->disconnect();  // the first call of this kind happens before main() ends
    account->connect("43");
    account->connect("44");
    return 0;
}
