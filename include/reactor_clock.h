// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>
#include <optional>

namespace helix {

/// Reads Klipper's reactor clock (the clock of a status frame's eventtime, and of
/// the deadlines Klipper modules publish) from the local monotonic clock.
///
/// The offset is the smallest (local arrival - eventtime) seen: the frame that
/// travelled fastest bounds the true offset most tightly. It is measured afresh
/// when an eventtime runs backwards (Klipper restarted) or when a frame's offset
/// sits further above the smallest than any real delivery delay (a different
/// printer, or a clock that stepped).
class ReactorClock {
  public:
    using LocalClock = std::chrono::steady_clock;

    /// A frame offset this far above the smallest is a new clock base, not a slow frame.
    static constexpr double kRebaseAfterS = 10.0;

    /// Record a frame Klipper stamped @p eventtime that arrived at @p arrived.
    /// An eventtime of 0 or below carries no time (a synthesized frame) and is ignored.
    void observe(double eventtime, LocalClock::time_point arrived);
    void reset();

    [[nodiscard]] bool measured() const {
        return offset_s_.has_value();
    }

    /// Reactor time at @p local, or nullopt before any frame carried an eventtime.
    [[nodiscard]] std::optional<double> reactor_now(LocalClock::time_point local) const;

    /// Seconds from @p local until reactor time @p deadline, which is negative once it
    /// has passed; nullopt without a deadline or a measured offset.
    [[nodiscard]] std::optional<double> seconds_until(std::optional<double> deadline,
                                                      LocalClock::time_point local) const;

  private:
    std::optional<double> offset_s_;
    double last_eventtime_ = 0.0;
};

} // namespace helix
