// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <mutex>
#include <string>

namespace helix {

/**
 * @brief One debug bundle send at a time, spaced apart, however it was asked for
 *
 * The app, Web Setup and the printer's console all send through
 * DebugBundleCollector, and share this. Any thread; no lock is held while a
 * bundle is made.
 */
class BundleSendLimiter {
  public:
    /// The least time between a bundle that was sent and the next.
    static constexpr int kCooldownS = 180;
    /// After a failed send: short, so a person can fix the network and try again.
    static constexpr int kFailedCooldownS = 20;
    /// A send still running after this long is stuck, and holds nobody else up.
    static constexpr int kStuckAfterS = 600;

    enum class Verdict { Go, Busy, Cooldown };
    struct Answer {
        Verdict verdict = Verdict::Go;
        uint64_t ticket = 0;   ///< Go: hand back to end()
        int wait_s = 0;        ///< Cooldown: seconds until the next send may start
        std::string last_code; ///< Cooldown: the share code of the bundle just sent, if any
    };

    static BundleSendLimiter& instance();

    /// Asks to send at @p now_s, seconds on a steady clock. Go claims the send.
    Answer begin(int64_t now_s);

    /// The send holding @p ticket is over. A stuck send's late answer is ignored.
    void end(uint64_t ticket, bool sent, const std::string& share_code, int64_t now_s);

    /// Seconds on the steady clock begin() and end() are given in the app.
    static int64_t now_s();

    void reset_for_test();

  private:
    std::mutex mutex_;
    uint64_t ticket_ = 0;
    bool running_ = false;
    int64_t started_s_ = 0;
    int64_t free_at_s_ = 0;
    std::string last_code_;
};

} // namespace helix
