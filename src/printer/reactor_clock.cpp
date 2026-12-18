// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "reactor_clock.h"

namespace helix {

namespace {
double seconds_of(ReactorClock::LocalClock::time_point t) {
    return std::chrono::duration<double>(t.time_since_epoch()).count();
}
} // namespace

void ReactorClock::observe(double eventtime, LocalClock::time_point arrived) {
    if (eventtime <= 0.0) {
        return;
    }
    const double offset = seconds_of(arrived) - eventtime;
    const bool rebase =
        !offset_s_ || eventtime < last_eventtime_ || offset > *offset_s_ + kRebaseAfterS;
    if (rebase || offset < *offset_s_) {
        offset_s_ = offset;
    }
    last_eventtime_ = eventtime;
}

void ReactorClock::reset() {
    offset_s_.reset();
    last_eventtime_ = 0.0;
}

std::optional<double> ReactorClock::reactor_now(LocalClock::time_point local) const {
    if (!offset_s_) {
        return std::nullopt;
    }
    return seconds_of(local) - *offset_s_;
}

std::optional<double> ReactorClock::seconds_until(std::optional<double> deadline,
                                                  LocalClock::time_point local) const {
    const auto now = reactor_now(local);
    if (!deadline || !now) {
        return std::nullopt;
    }
    return *deadline - *now;
}

} // namespace helix
