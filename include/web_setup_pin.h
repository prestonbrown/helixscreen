// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lock_manager.h"
#include "remote_screen_http_server.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>

/// Web Setup asks for the screen-lock PIN when one is set
/// (docs/devel/plans/2026-11-30-web-setup-design.md, "The lock PIN").
namespace helix {
class PairingStore;
}

namespace helix::web_setup {

/// How long an unlock lasts with no request, and at most.
inline constexpr std::chrono::minutes kUnlockIdle{15};
inline constexpr std::chrono::hours kUnlockMax{2};
/// Wrong PINs from one pair token, however spread out, before that browser is unpaired
/// and has to pair again at the screen. A right PIN starts the count over.
inline constexpr int kMaxWrongPinsBeforeUnpair = 10;
/// The longest `pin` a request may carry; LockManager's PINs have 4 to 6 digits.
inline constexpr size_t kMaxPinChars = 16;

/**
 * @brief The PIN check in front of every Web Setup API route
 *
 * With a lock PIN set, a paired browser reaches the API only while its pair token holds
 * a live unlock: granted by `POST setup/api/unlock` with the right PIN, ended by
 * kUnlockIdle without a request, kUnlockMax after it was granted, a changed or removed
 * PIN (LockManager::pin_epoch()), forget(), or a request made after either limit. No
 * PIN set: everything passes. Each PIN goes to LockManager::attempt_pin() as a remote
 * try, so a wrong one counts toward the device's remote wait (never the touchscreen's),
 * and while that wait runs the unlock answers 429 with the PIN unchecked. Apart from
 * that, the gate counts each token's wrong PINs only to unpair a token that keeps
 * guessing. The PIN is never logged
 * or answered. UI thread only (LockManager is).
 */
class PinGate {
  public:
    struct Env {
        std::function<bool()> has_pin;
        /// LockManager::attempt_pin
        std::function<PinAttempt(const std::string& pin)> attempt_pin;
        std::function<uint32_t()> pin_epoch;
        std::function<std::chrono::steady_clock::time_point()> now;
        /// Whether a pair token is still paired; what the gate holds for one that is
        /// not is dropped.
        std::function<bool(const std::string& token)> still_paired;
        /// Unpairs a token (PairingStore::revoke).
        std::function<void(const std::string& token)> unpair;
    };

    explicit PinGate(Env env);

    /// Nothing when the request may go on; otherwise the 401 {"reason":"pin_required"}.
    std::optional<SetupReply> check(const std::string& token);

    /// `POST setup/api/unlock` {"pin": "<digits>"}: 200 {"unlocked": true}, also when no
    /// PIN is set; 400 for a body that is not one; 401 {"reason":"wrong_pin"}, or
    /// {"reason":"unpaired"} for the kMaxWrongPinsBeforeUnpair-th, which unpairs the
    /// token; 429 {"reason":"too_many_tries","retry_after":<seconds>} while the device's
    /// wait after too many misses runs, the PIN unchecked.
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
    /// Drops what the gate holds for tokens no longer paired.
    void prune();

    Env env_;
    std::map<std::string, Unlock> unlocks_;
    std::map<std::string, int> wrong_by_token_; ///< Since each token's last right PIN
};

/// The gate's Env in the app: LockManager, the steady clock, and @p pairing for whether
/// a token is still paired and to unpair one.
PinGate::Env app_pin_env(std::shared_ptr<PairingStore> pairing);

} // namespace helix::web_setup
