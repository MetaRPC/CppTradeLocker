#pragma once
// Ctrl+C (and SIGTERM) without losing the clean-up. Without this, C++ ends the program at once and runs no destructor: the connection stays open and billed,
// and a position may stay open. Copy it into your project.
//
// A signal handler may do almost nothing, so it only sets a flag. A small thread sees the flag and cancels the token.
//
// Windows: when the console window is closed, Windows ends the program after about 5 seconds, whatever it does. So AtWindowClose first prints its warnings,
// then the position is closed, and Disconnect follows when the close is answered, or 2 seconds after it was sent. What takes longer than about 4 seconds may stay open.
// Nothing can be done when the program is ended by the Task Manager or by a power cut.

#include <metarpc/tradelocker_common.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <functional>
#include <iostream>
#include <list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
extern "C" __declspec(dllimport) int __stdcall SetConsoleCtrlHandler(int(__stdcall* handler)(unsigned long), int add);
#endif

namespace examples {

/// What to do when the console window is closed, while this object lives. `warn` prints at once. `act` runs after that, at the same time as the normal clean-up.
class AtWindowClose {
public:
    explicit AtWindowClose(std::function<void()> warn, std::function<void()> act = nullptr) : entry_(std::make_shared<Entry>()) {
        entry_->warn = std::move(warn);
        entry_->act = std::move(act);
        std::lock_guard<std::mutex> lock(all().mutex);
        all().entries.push_back(entry_);
    }
    ~AtWindowClose() {
        {
            std::lock_guard<std::mutex> lock(all().mutex);
            all().entries.remove(entry_);
        }
        std::lock_guard<std::mutex> lock(entry_->mutex);  // waits when it is running now
        entry_->warn = entry_->act = nullptr;
    }
    AtWindowClose(const AtWindowClose&) = delete;
    AtWindowClose& operator=(const AtWindowClose&) = delete;

    static void run(bool warnings) {
        std::list<std::shared_ptr<Entry>> entries;
        {
            std::lock_guard<std::mutex> lock(all().mutex);
            entries = all().entries;
        }
        for (auto one = entries.rbegin(); one != entries.rend(); ++one) {  // the newest first: an open position comes before an open connection
            std::lock_guard<std::mutex> lock((*one)->mutex);
            const auto& what = warnings ? (*one)->warn : (*one)->act;
            if (what) what();
        }
    }

private:
    struct Entry {
        std::mutex mutex;
        std::function<void()> warn, act;
    };
    struct All {
        std::mutex mutex;
        std::list<std::shared_ptr<Entry>> entries;
    };
    static All& all() {
        static All one;
        return one;
    }
    std::shared_ptr<Entry> entry_;
};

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
#ifdef _WIN32
        SetConsoleCtrlHandler(onWindows, 1);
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
#ifdef _WIN32
        SetConsoleCtrlHandler(onWindows, 0);
#endif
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

    /// The window was closed: about 5 seconds are left. First the warnings, then the normal clean-up and `act` at the same time.
    static void windowClosed() {
        try {
            AtWindowClose::run(true);
            received() = 1;  // the normal clean-up begins
            AtWindowClose::run(false);
        } catch (...) {
        }
    }

private:
#ifdef _WIN32
    /// Windows calls this on a thread of its own. When it returns, Windows ends the program at once.
    static int __stdcall onWindows(unsigned long event) {
        if (event < 2) return 0;  // Ctrl+C and Ctrl+Break come as signals
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(4700);
        windowClosed();
        std::this_thread::sleep_until(until);  // main() ends the program earlier when it is ready
        return 1;
    }
#endif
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
