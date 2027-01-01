// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "banded_tuning.h"

#include <algorithm>
#include <cmath>

namespace helix::tuning {

bool same_value(float a, float b) {
    return std::fabs(a - b) < kSameValueEpsilon;
}

// BandLog

void BandLog::record(int position, float low, float high, float value) {
    if (position <= 0) {
        return;
    }
    auto it = std::lower_bound(entries_.begin(), entries_.end(), position,
                               [](const Entry& e, int p) { return e.position < p; });
    if (it != entries_.end() && it->position == position) {
        it->value = value;
        return;
    }
    entries_.insert(it, Entry{position, low, high, value});
}

void BandLog::clear() {
    entries_.clear();
}

std::optional<float> BandLog::value_at(int position) const {
    for (const Entry& e : entries_) {
        if (e.position == position) {
            return e.value;
        }
    }
    return std::nullopt;
}

// BandedSession

void BandedSession::start(BandPlan plan, std::optional<float> original) {
    plan_ = std::move(plan);
    log_.clear();
    state_ = State::Starting;
    mode_ = Mode::Ramp;
    position_ = 0;
    current_ = original.value_or(0.0f);
    original_ = original;
    last_sent_.reset();
    changed_ = false;
    plan_done_ = false;
    result_.reset();
}

void BandedSession::rebase_original(float value) {
    if (changed_ || state_ == State::Idle || state_ == State::Done) {
        return;
    }
    original_ = value;
    current_ = value;
}

float BandedSession::planned(int position) const {
    return plan_.planned ? plan_.planned(position) : current_;
}

void BandedSession::record(int position, float value) {
    std::pair<float, float> span{0.0f, 0.0f};
    if (plan_.extent) {
        span = plan_.extent(position);
    }
    log_.record(position, span.first, span.second, value);
}

void BandedSession::send(float value) {
    const float clamped = rules_.clamp ? rules_.clamp(value) : value;
    last_sent_ = clamped;
    changed_ = true;
    if (send_) {
        send_(clamped);
    }
}

void BandedSession::on_print_started() {
    if (state_ != State::Starting) {
        return;
    }
    state_ = State::Printing;
    if (rules_.send_on_print_start && mode_ == Mode::Ramp) {
        send(planned(std::max(1, position_)));
    }
}

void BandedSession::on_position(int position) {
    // A position past the plan's last, seen before this print has reported one,
    // is the end marker a previous run left behind: not this print's start.
    if (state_ == State::Starting && position > plan_.positions) {
        return;
    }
    if (state_ == State::Starting && position > 0) {
        on_print_started();
    }
    if (state_ != State::Printing || position <= 0 || position == position_) {
        return;
    }
    if (position > plan_.positions) {
        // The end of the test: what follows is not a band.
        plan_done_ = true;
        return;
    }
    position_ = position;
    if (mode_ == Mode::Ramp) {
        const float want = planned(position);
        if (!last_sent_ || !same_value(*last_sent_, want)) {
            send(want);
        }
    }
    record(position, current_);
}

void BandedSession::on_value_reported(float value) {
    if (plan_done_) {
        return;
    }
    const bool on_last_position = position_ >= plan_.positions;
    const bool asked_for = last_sent_ && same_value(*last_sent_, value);
    if (state_ == State::Printing && on_last_position && original_ &&
        same_value(*original_, value) && !asked_for) {
        plan_done_ = true;
        return;
    }
    current_ = value;
    if (state_ == State::Printing && position_ > 0) {
        record(position_, value);
    }
}

void BandedSession::on_print_ended() {
    if (state_ == State::Printing && !log_.empty()) {
        state_ = State::Picking;
        return;
    }
    if (state_ == State::Starting || state_ == State::Printing) {
        abandon();
    }
}

bool BandedSession::hold(float value) {
    if (state_ != State::Printing || plan_done_) {
        return false;
    }
    mode_ = Mode::Manual;
    send(value);
    return true;
}

bool BandedSession::pick_value(float value) {
    if (state_ != State::Picking) {
        return false;
    }
    result_ = value;
    send(*result_);
    state_ = State::Done;
    return true;
}

void BandedSession::abandon() {
    if (changed_ && !result_ && state_ != State::Done && original_) {
        send(*original_);
    }
    state_ = State::Idle;
}

} // namespace helix::tuning
