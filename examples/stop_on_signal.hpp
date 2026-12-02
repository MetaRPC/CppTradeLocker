#pragma once
// Ctrl+C (and SIGTERM) without losing the clean-up. Without this, C++ ends the program at once and runs no destructor: the connection stays open and billed,
// and a position may stay open. Copy it into your project.
//
// A signal handler may do almost nothing, so it only sets a flag. A small thread sees the flag and cancels the token.

#include <metarpc/tradelocker_common.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace examples {

/// Thrown where the program stops because of Ctrl+C.
struct Stopped : std::runtime_error {
    Stopped() : std::runtime_error("Stopped.") {}
};

class StopOnSignal {
public:
    StopOnSignal() {
        received() = 0;
        for (const int signal : signals()) before_.emplace_back(signal, std::signal(signal, handler));
#ifdef SIGPIPE
        // Writing to a closed pipe (program | head, or Ctrl+C with program | tee) would end the program at once, with everything left open.
        before_.emplace_back(SIGPIPE, std::signal(SIGPIPE, SIG_IGN));
#endif
        watcher_ = std::thread([this] {
            while (!ending_) {
                if (received() != 0 && !token_.cancelled()) {
                    std::cerr << "Stopping. Please wait until everything is closed." << std::endl;
                    token_.cancel();
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
    }
    ~StopOnSignal() {
        ending_ = true;
        watcher_.join();
        for (const auto& one : before_) std::signal(one.first, one.second == SIG_ERR ? SIG_DFL : one.second);
    }
    StopOnSignal(const StopOnSignal&) = delete;
    StopOnSignal& operator=(const StopOnSignal&) = delete;

    /// Give it to the calls that should stop.
    const metarpc::tradelocker::CancellationToken& token() const { return token_; }
    bool stopped() const { return received() != 0 || token_.cancelled(); }
    void throwIfStopped() const {
        if (stopped()) throw Stopped();
    }

private:
    static volatile std::sig_atomic_t& received() {
        static volatile std::sig_atomic_t flag = 0;
        return flag;
    }
    static std::vector<int> signals() {
        std::vector<int> all{SIGINT, SIGTERM};
#ifdef SIGBREAK
        all.push_back(SIGBREAK);
#endif
#ifdef SIGHUP
        all.push_back(SIGHUP);
#endif
        return all;
    }
    static void handler(int signal) {
        received() = 1;
        std::signal(signal, handler);  // some systems forget the handler after each signal
    }

    metarpc::tradelocker::CancellationToken token_;
    std::atomic<bool> ending_{false};
    std::vector<std::pair<int, void (*)(int)>> before_;
    std::thread watcher_;
};

}  // namespace examples
