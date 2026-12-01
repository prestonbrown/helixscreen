// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

/// Web Setup asks for the screen-lock PIN when one is set
/// (docs/devel/plans/2026-11-30-web-setup-design.md, "The lock PIN").
namespace helix::web_setup {

/// How long an unlock lasts with no request, and at most.
inline constexpr std::chrono::minutes kUnlockIdle{15};
inline constexpr std::chrono::hours kUnlockMax{2};
/// Wrong PINs per pair token, and from every browser together, per window.
inline constexpr int kMaxWrongPinsPerToken = 5;
inline constexpr int kMaxWrongPinsTotal = 20;
inline constexpr std::chrono::minutes kWrongPinWindow{1};
/// The longest `pin` a request may carry; LockManager's PINs have 4 to 6 digits.
inline constexpr size_t kMaxPinChars = 16;

/**
 * @brief The PIN check in front of every Web Setup API route
 *
 * With a lock PIN set, a paired browser reaches the API only while its pair token holds
 * a live unlock: granted by `POST setup/api/unlock` with the right PIN, ended by
 * kUnlockIdle without a request, kUnlockMax after it was granted, a changed or removed
 * PIN (LockManager::pin_epoch()), forget(), or a request made after either limit. No
 * PIN set: everything passes. Wrong PINs are counted here, apart from the lock screen,
 * so a browser guessing never slows the owner at the touchscreen. The PIN is never
 * logged or answered. UI thread only (LockManager is).
 */
class PinGate {
  public:
    struct Env {
        std::function<bool()> has_pin;
        std::function<bool(const std::string& pin)> verify_pin;
        std::function<uint32_t()> pin_epoch;
        std::function<std::chrono::steady_clock::time_point()> now;
    };

    explicit PinGate(Env env);

    /// Nothing when the request may go on; otherwise the 401 {"reason":"pin_required"}.
    std::optional<SetupReply> check(const std::string& token);

    /// `POST setup/api/unlock` {"pin": "<digits>"}: 200 {"unlocked": true}, also when no
    /// PIN is set; 400 for a body that is not one; 401 {"reason":"wrong_pin"}; 429
    /// {"reason":"too_many_tries","retry_after":<seconds>} past a limit, the PIN unchecked.
    SetupReply unlock(const std::string& token, const std::string& body);

    /// Ends every unlock and resets the counts: the server stopped, or every paired
    /// browser was forgotten.
    void forget();

  private:
    using Clock = std::chrono::steady_clock;
    struct Unlock {
        uint32_t epoch;
        Clock::time_point granted;
        Clock::time_point last_used;
    };
    struct Count {
        int wrong = 0;
        Clock::time_point since;
    };
    /// Seconds until @p c's window ends, when it has used up @p limit; 0 otherwise.
    int64_t blocked_for(Count& c, int limit, Clock::time_point now) const;

    Env env_;
    std::map<std::string, Unlock> unlocks_;
    std::map<std::string, Count> wrong_by_token_;
    Count wrong_total_;
};

/// The gate's Env in the app: LockManager and the steady clock.
PinGate::Env app_pin_env();

} // namespace helix::web_setup
