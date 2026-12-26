// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/http_executor.h"

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace helix {

/// A question to the kernel's network stack that must not hang its caller.
///
/// Listing interfaces and addresses takes the kernel's network lock, which a
/// hung WiFi driver can hold for as long as it hangs. ask() runs the question
/// on the kernel lane and waits at most kWait for it. While one is stuck,
/// callers get the last answer at once.
///
/// Give each question one static instance. Safe from any thread.
template <typename T> class KernelQuery {
  public:
    static constexpr std::chrono::milliseconds kWait{250};

    /// The answer, or the last one when the kernel is slow. nullopt when it is
    /// slow and has never answered.
    template <typename F> std::optional<T> ask(F question) {
        auto& lane = http::HttpExecutor::kernel();
        auto state = state_;
        if (!lane.running() || lane.on_thread()) {
            T answer = question();
            std::lock_guard<std::mutex> lock(state->mutex);
            state->last = std::move(answer);
            return state->last;
        }
        std::unique_lock<std::mutex> lock(state->mutex);
        if (!state->asking) {
            state->asking = true;
            state->give_up = std::chrono::steady_clock::now() + kWait;
            lock.unlock();
            // Ends the question even if the lane drops the work unrun.
            std::shared_ptr<void> done(nullptr, [state](void*) {
                std::lock_guard<std::mutex> l(state->mutex);
                state->asking = false;
                state->answered.notify_all();
            });
            lane.submit([state, done = std::move(done), question = std::move(question)]() {
                T answer = question();
                std::lock_guard<std::mutex> l(state->mutex);
                state->last = std::move(answer);
            });
            lock.lock();
        }
        state->answered.wait_until(lock, state->give_up, [&] { return !state->asking; });
        return state->last;
    }

  private:
    struct State {
        std::mutex mutex;
        std::condition_variable answered;
        bool asking = false;
        std::chrono::steady_clock::time_point give_up;
        std::optional<T> last;
    };
    // Shared with the worker, which can outlive this object while it is stuck.
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

} // namespace helix
