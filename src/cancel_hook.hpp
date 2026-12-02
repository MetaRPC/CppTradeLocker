#pragma once
// Internal.

#include "metarpc/tradelocker_common.hpp"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace metarpc {
namespace tradelocker {

struct CancellationToken::State {
    std::mutex mutex;
    std::condition_variable changed;
    bool cancelled = false;
    std::uint64_t next = 0;
    std::map<std::uint64_t, std::function<void()>> hooks;
};

/// Runs `action` once when the token is cancelled, also when it already is. After the destructor the action does not run any more.
class CancelHook {
public:
    CancelHook(const CancellationToken& token, std::function<void()> action) : state_(token.state_) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->cancelled) {
            action();
            return;
        }
        key_ = ++state_->next;
        state_->hooks.emplace(key_, std::move(action));
    }
    ~CancelHook() {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->hooks.erase(key_);
    }
    CancelHook(const CancelHook&) = delete;
    CancelHook& operator=(const CancelHook&) = delete;

private:
    std::shared_ptr<CancellationToken::State> state_;
    std::uint64_t key_ = 0;
};

}  // namespace tradelocker
}  // namespace metarpc
