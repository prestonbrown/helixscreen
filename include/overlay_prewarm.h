// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/timer_guard.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace helix::ui {

/// Quiet time on the touchscreen before a prewarm step may run.
inline constexpr uint32_t kPrewarmIdleMs = 5000;
/// How often the prewarm looks for a quiet moment.
inline constexpr uint32_t kPrewarmPollMs = 1000;

/// What the prewarm asks before each step.
struct PrewarmConditions {
    bool klippy_ready = false;
    /// The printer holds a job, or the UI's print start is running.
    bool printing = false;
    /// An overlay or modal is open: the user is in the middle of something.
    bool screen_busy = false;
    /// The touchscreen's inactive time.
    uint32_t idle_ms = 0;
    /// OverlayRetention would keep a tree now: good RAM tier, no low memory,
    /// no warning pressure.
    bool memory_allows = false;
};

/// Whether a prewarm step may run under @p c.
bool prewarm_may_run(const PrewarmConditions& c);

/**
 * @brief Builds the screens a user opens most, one per quiet moment after boot
 *
 * Each step builds one screen's tree hidden, so its first open skips the
 * build. A step is one build: it runs only after kPrewarmIdleMs without a
 * touch, on a root panel with no modal, with Klipper ready, no print running
 * or starting, and memory OverlayRetention would keep the tree in. A touch
 * that lands during a step is read when the step returns. Main thread only.
 */
class OverlayPrewarm {
  public:
    using ConditionSource = PrewarmConditions (*)();

    static OverlayPrewarm& instance();

    /// Queue a step; steps run in the order added.
    void add(std::string name, std::function<void()> step);
    /// Start polling for quiet moments (idempotent). Where OverlayRetention can
    /// never keep a tree, drops the steps and polls nothing.
    void start();
    /// Stop polling and drop the steps left.
    void stop();

    /// Run the next step when @p conditions allow it. True when one ran.
    bool tick(const PrewarmConditions& conditions);

    std::size_t pending() const {
        return steps_.size();
    }
    bool polling() const {
        return timer_.get() != nullptr;
    }

    /// nullptr restores the app's own conditions.
    void set_condition_source(ConditionSource source);

  private:
    OverlayPrewarm() = default;
    static void on_timer(lv_timer_t* timer);

    struct Step {
        std::string name;
        std::function<void()> run;
    };
    std::deque<Step> steps_;
    LvglTimerGuard timer_;
    ConditionSource condition_source_ = nullptr;
};

} // namespace helix::ui
