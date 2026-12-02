#pragma once
// Shared by the examples: signs in, lets you choose a DEMO account, connects it, runs one example, and always disconnects at the end.
// An open connection costs money until it is disconnected.
//
// Settings come from environment variables:
//   MRPC_API_KEY              your key from https://mrpc.pro/my (without it the key TRIAL is used)
//   TRADELOCKER_EMAIL         your TradeLocker sign-in
//   TRADELOCKER_PASSWORD
//   TRADELOCKER_SERVER        the broker server name
//   TRADELOCKER_ACCOUNT_NUMBER    the demo account to use; without it you are asked
//   TRADELOCKER_GRPC_SERVER       another endpoint, for tests only

#include <metarpc/tradelocker.hpp>

#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace examples {

namespace sdk = metarpc::tradelocker;

inline std::string setting(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}

inline void signIn(sdk::TradeLockerAccount& account) {
    const std::string email = setting("TRADELOCKER_EMAIL"), password = setting("TRADELOCKER_PASSWORD"), server = setting("TRADELOCKER_SERVER");
    if (email.empty() || password.empty() || server.empty()) {
        throw std::runtime_error("Set TRADELOCKER_EMAIL, TRADELOCKER_PASSWORD and TRADELOCKER_SERVER.");
    }
    account.authenticateWithPassword(email, password, server);
}

/// Shows the accounts and returns the demo account you choose.
inline sdk::api::ProviderAccount choose(const std::vector<sdk::api::ProviderAccount>& accounts) {
    if (accounts.empty()) throw std::runtime_error("This sign-in has no accounts.");
    for (const auto& a : accounts) std::cout << a.account_number() << "  " << a.name() << "  " << a.currency() << (a.live() ? "  LIVE" : "  demo") << "\n";
    std::string wanted = setting("TRADELOCKER_ACCOUNT_NUMBER");
    if (wanted.empty()) {
        std::cout << "Number of the demo account to use: " << std::flush;
        std::getline(std::cin, wanted);
    }
    for (const auto& a : accounts) {
        if (a.account_number() != wanted) continue;
        if (a.live()) throw std::runtime_error("That is a live account. The examples use demo accounts only.");
        return a;
    }
    throw std::runtime_error("That is not one of the accounts above.");
}

/// The main() of every example.
inline int runSignedIn(void (*example)(sdk::TradeLockerAccount&)) {
    try {
        sdk::Options options;
        options.grpcServer = setting("TRADELOCKER_GRPC_SERVER");
        sdk::TradeLockerAccount account(options);
        signIn(account);
        account.connect(std::string(choose(account.accounts()).account_id()));
        // Runs at the end of this block, also after an error.
        const sdk::DisconnectAtEnd disconnect(account, [&account](const std::exception& error) {
            std::cerr << "Could not disconnect: " << error.what() << "\nThe connection " << account.id() << " may still be open and billed. Call disconnect with this id.\n";
        });
        example(account);
        return 0;
    } catch (const sdk::ApiException& error) {
        std::cerr << error.code() << ": " << error.message() << "\n";
        if (!error.clientRequestId().empty()) std::cerr << "request id " << error.clientRequestId() << "\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
    }
    return 1;
}

}  // namespace examples
