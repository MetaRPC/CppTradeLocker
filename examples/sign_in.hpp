#pragma once
// Shared by the examples: signs in, lets you choose a DEMO account, connects it, runs one example, and always disconnects at the end, also on Ctrl+C.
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

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "stop_on_signal.hpp"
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

/// Says which connections could not be closed.
inline void warnAboutConnections(const std::vector<std::string>& ids) {
    for (const std::string& id : ids) std::cerr << "WARNING: connection " << id << " could not be closed. It may still be open and billed. Call disconnect with this id.\n";
}

/// The close of a position must not be overtaken by Disconnect: the service would refuse a close that still waits behind another trade, and the position stays open.
class CloseBeforeDisconnect {
public:
    static CloseBeforeDisconnect& get() {
        static CloseBeforeDisconnect one;
        return one;
    }
    /// A position may be open and has to be closed, or nothing is open (any more).
    void expect(bool close) { set(close ? State::Expected : State::Nothing); }
    void sent() { set(State::Sent); }
    void answered() { set(State::Answered); }

    /// Returns when the close is answered, or 2 seconds after it was sent. A close that is not sent within 1.5 seconds is not waited for: Windows gives 5 seconds in all.
    void wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait_for(lock, std::chrono::milliseconds(1500), [this] { return state_ != State::Expected; });
        if (state_ == State::Sent) changed_.wait_until(lock, sentAt_ + std::chrono::seconds(2), [this] { return state_ != State::Sent; });
    }

private:
    enum class State { Nothing, Expected, Sent, Answered };
    void set(State state) {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = state;
        if (state == State::Sent) sentAt_ = std::chrono::steady_clock::now();
        changed_.notify_all();
    }
    std::mutex mutex_;
    std::condition_variable changed_;
    State state_ = State::Nothing;
    std::chrono::steady_clock::time_point sentAt_;
};

/// The main() of every example. `stop` is cancelled on Ctrl+C.
inline int runSignedIn(void (*example)(sdk::TradeLockerAccount&, const sdk::CancellationToken& stop)) {
    bool stopped = false;
    try {
        sdk::Options options;
        options.grpcServer = setting("TRADELOCKER_GRPC_SERVER");
        sdk::TradeLockerAccount account(options);
        signIn(account);
        const std::string chosen(choose(account.accounts()).account_id());

        const StopOnSignal stop;  // from here on Ctrl+C does not end the program at once
        // Runs at the end of this block, also after an error or Ctrl+C. Made before connect(), so a connect() without an answer is covered too.
        const sdk::DisconnectAtEnd disconnect(account, warnAboutConnections);
        const AtWindowClose closed(
            [&account] {
                std::cerr << "The window was closed. Windows ends this program in about 5 seconds.\n";
                for (const std::string& id : account.connectionIds()) std::cerr << "WARNING: connection " << id << " may stay open and billed. Call disconnect with this id.\n";
                std::cerr.flush();
            },
            [&account] {
                CloseBeforeDisconnect::get().wait();
                static_cast<void>(account.disconnectAll());  // the warning is printed already
            });
        account.connect(chosen);
        stop.throwIfStopped();
        try {
            example(account, stop.token());
        } catch (...) {
            stopped = stop.stopped();
            throw;
        }
        return stop.stopped() ? 130 : 0;
    } catch (const Stopped& stopped) {
        std::cerr << stopped.what() << "\n";
        return 130;
    } catch (const sdk::ApiException& error) {
        std::cerr << error.code() << ": " << error.message() << "\n";
        if (!error.clientRequestId().empty()) std::cerr << "request id " << error.clientRequestId() << "\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
    }
    return stopped ? 130 : 1;
}

}  // namespace examples
