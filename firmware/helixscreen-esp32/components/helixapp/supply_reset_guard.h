// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A K-Touch on a supply that cannot carry the backlight at full resets each time the
// backlight reaches it, and every boot lights it again (prestonbrown/helixscreen#2356).
// After a run of such resets the boot caps the backlight so the board can stay up.
// Free of ESP-IDF so the host suite tests the decision; app_boot.cpp maps the reset
// reason and persists the streak.

namespace helix::esp {

/// What the last reset says about the board, sorted for the boot guards.
enum class ResetKind {
    PowerOn,   ///< Power applied: the streak of supply resets is over.
    SupplySag, ///< A brownout, or the RTC watchdog reset a supply sag shows up as.
    Crash,     ///< A panic or interrupt/task watchdog: the crash guard's to count.
    Other,     ///< A deliberate restart, deep-sleep wake and the like.
};

/// Supply resets in a row, with no healthy minute between them, that cap the backlight.
constexpr int kSupplyResetCapThreshold = 2;
/// The backlight ceiling, in percent, while the cap holds.
constexpr int kSupplyCapPercent = 40;
/// Uptime after which a boot counts as healthy and the streak clears.
constexpr long long kSupplyHealthyUptimeUs = 60LL * 1000 * 1000;
/// Config key: supply resets since the last healthy minute.
inline constexpr const char* kSupplyResetStreakKey = "/supply_reset_streak";

struct SupplyGuardChoice {
    int streak = 0;               ///< The streak to persist for the next boot.
    int max_brightness_pct = 100; ///< The backlight ceiling for this session.
    bool warn = false;            ///< Tell the user the supply is too weak.
};

/// How bright this boot may light the panel. A supply reset adds one to the streak and a
/// power-on clears it; a crash or deliberate restart leaves it alone. From the threshold
/// on, the session is capped and warns.
inline SupplyGuardChoice choose_supply_guard(ResetKind kind, int streak) {
    switch (kind) {
    case ResetKind::PowerOn:
        streak = 0;
        break;
    case ResetKind::SupplySag:
        streak += 1;
        break;
    case ResetKind::Crash:
    case ResetKind::Other:
        break;
    }
    const bool capped = streak >= kSupplyResetCapThreshold;
    return {streak, capped ? kSupplyCapPercent : 100, capped};
}

/// The streak to keep once a session has stayed up a healthy minute. An uncapped minute ends
/// the run. A capped one shows only that the cap holds, so the streak stays, and the next
/// boot that is not a power-on is capped too.
inline int supply_streak_after_healthy_minute(const SupplyGuardChoice& session) {
    return session.max_brightness_pct < 100 ? session.streak : 0;
}

/// The ceiling for a boot with no settings to keep a streak in (the asset-recovery screen):
/// it cannot count a run, so any supply reset caps it.
inline int supply_ceiling_without_streak(ResetKind kind) {
    return kind == ResetKind::SupplySag ? kSupplyCapPercent : 100;
}

} // namespace helix::esp
