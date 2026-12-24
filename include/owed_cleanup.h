// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

#include <string>

namespace helix {

class PrinterState;

/**
 * @brief A cleanup script a paused job is owed after a guided load ends.
 *
 * Klipper reports a job paused until its resume macro ends, so a cleanup sent while a
 * command still runs queues behind it: `M104 S0` behind a resume's reheat ends the print
 * in a cold-extrude error. Instead the script is owed here, outlives the dialog that
 * owed it, and goes out once the raw idle_timeout Printing flag has stayed clear for a
 * quiet spell and the job is still Paused (the flag also clears for a moment between two
 * commands, and a resume that starts then must win). It is dropped, never sent, when the
 * job leaves Paused, the connection is lost, a new load starts or it is replaced.
 *
 * Every transition logs one line: owed, sent, dropped with the reason. Main thread only.
 */
class OwedCleanup {
  public:
    static OwedCleanup& instance();

    /// The flag must read clear for this many consecutive polls before the script is sent.
    static constexpr int kQuietPolls = 4;
    static constexpr uint32_t kPollMs = 250;

    /// Owe @p script (gcode); replaces one already owed. @p why is logged.
    void owe(PrinterState& state, std::string script, const char* why);
    /// Forget what is owed; @p reason is logged. Silent when nothing is owed.
    void drop(const char* reason);
    /// One poll: drop, wait or send. The timer calls it; tests call it directly.
    void poll();
    /// Stop polling and forget what is owed. App teardown.
    void shutdown();

    [[nodiscard]] bool owed() const noexcept {
        return !script_.empty();
    }
    [[nodiscard]] const std::string& script() const noexcept {
        return script_;
    }

  private:
    OwedCleanup() = default;

    // TIMER_DTOR_OK: the callback reaches the owner through OwedCleanup::instance(),
    // and shutdown() deletes the timer.
    lv_timer_t* timer_ = nullptr;
    PrinterState* state_ = nullptr; ///< the printer the script is owed to
    std::string script_;
    int quiet_polls_ = 0;
};

} // namespace helix
