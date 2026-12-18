// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lock_manager.h"

#include <chrono>
#include <string>

// [L065] Use friend class pattern instead of public test-only methods
class LockManagerTestAccess {
  public:
    using Clock = std::chrono::steady_clock;

    /// No PIN, unlocked, no misses, the real clock.
    static void reset(helix::LockManager& mgr) {
        mgr.pin_hash_.clear();
        mgr.locked_ = false;
        mgr.auto_lock_ = false;
        mgr.misses_ = {};
        mgr.retry_at_ = {};
        use_real_clock(mgr);
    }
    static const std::string& pin_hash(const helix::LockManager& mgr) {
        return mgr.pin_hash_;
    }
    /// Stores @p hash as it would be read from settings.json, unsaved.
    static void set_pin_hash(helix::LockManager& mgr, const std::string& hash) {
        mgr.pin_hash_ = hash;
    }
    /// Reads the saved state again, as the app does when it starts.
    static void restart(helix::LockManager& mgr) {
        mgr.load_from_config();
    }
    static void use_clock(helix::LockManager& mgr, const Clock::time_point* at) {
        mgr.now_ = [at] { return *at; };
    }
    static void use_real_clock(helix::LockManager& mgr) {
        mgr.now_ = [] { return Clock::now(); };
    }
};

/// A clock a case moves by hand, lent to LockManager for the case's lifetime. Starts with
/// no PIN, unlocked and no misses; leaves the same, on the real clock.
struct LockManagerFakeClock {
    LockManagerTestAccess::Clock::time_point at{std::chrono::hours(1000)};

    LockManagerFakeClock() {
        auto& mgr = helix::LockManager::instance();
        mgr.remove_pin();
        LockManagerTestAccess::reset(mgr);
        LockManagerTestAccess::use_clock(mgr, &at);
    }
    ~LockManagerFakeClock() {
        auto& mgr = helix::LockManager::instance();
        mgr.remove_pin();
        LockManagerTestAccess::reset(mgr);
    }
    LockManagerFakeClock(const LockManagerFakeClock&) = delete;
    LockManagerFakeClock& operator=(const LockManagerFakeClock&) = delete;
};
