// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/bundle_send_limiter.h"

#include <chrono>

namespace helix {

BundleSendLimiter& BundleSendLimiter::instance() {
    static BundleSendLimiter limiter;
    return limiter;
}

int64_t BundleSendLimiter::now_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

BundleSendLimiter::Answer BundleSendLimiter::begin(int64_t now_s) {
    std::lock_guard<std::mutex> lock(mutex_);
    Answer answer;
    if (running_ && now_s - started_s_ < kStuckAfterS) {
        answer.verdict = Verdict::Busy;
        return answer;
    }
    if (!running_ && now_s < free_at_s_) {
        answer.verdict = Verdict::Cooldown;
        answer.wait_s = static_cast<int>(free_at_s_ - now_s);
        answer.last_code = last_code_;
        return answer;
    }
    running_ = true;
    started_s_ = now_s;
    answer.ticket = ++ticket_;
    return answer;
}

void BundleSendLimiter::end(uint64_t ticket, bool sent, const std::string& share_code,
                            int64_t now_s) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || ticket != ticket_) {
        return;
    }
    running_ = false;
    free_at_s_ = now_s + (sent ? kCooldownS : kFailedCooldownS);
    last_code_ = sent ? share_code : std::string();
}

void BundleSendLimiter::reset_for_test() {
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    free_at_s_ = 0;
    last_code_.clear();
}

} // namespace helix
