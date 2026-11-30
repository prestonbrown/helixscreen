// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>
#include <string>

/**
 * @file upgrade_nudge.h
 * @brief In-app upgrade nudge coordinator
 *
 * Decides when (and how insistently) to surface an available update to the
 * user. The intensity is a persistent config setting under
 * `/upgrade_nudge/intensity` in settings.json. The shipped default is `OFF`; a settings change
 * to `AGGRESSIVE` turns it on with no code change.
 *
 * Gating:
 * - `Intensity::OFF`: this class effectively no-ops. The Settings > Updates
 *   panel still offers the update.
 * - `Intensity::NORMAL`: `should_show_settings_badge()` is true when an update
 *   is available and the printer is idle. UpgradeBanner publishes it as the
 *   `upgrade_settings_badge` subject, which the navbar binds to draw a red dot
 *   on the Settings icon.
 * - `Intensity::AGGRESSIVE`: persistent dismissible top-banner on every panel,
 *   plus the red dot. Dismissal is per-version and saved in the config, so the
 *   banner stays suppressed for that version across launches, until a *new*
 *   version is detected.
 *
 * Never fires while a job owns the machine: all visibility queries return
 * `false` when `job_holds_machine()` is true for the published print
 * lifecycle — Preparing and Paused included, not just Printing.
 *
 * This class is the DECISION layer only. It does not touch LVGL or create
 * widgets — the UI layer owns presentation. Consumers poll the query methods
 * (e.g. on panel show, or via an observer on update state) and render
 * accordingly.
 */

namespace helix {

class UpgradeNudge {
  public:
    enum class Intensity {
        Off = 0,        // No in-app nudge beyond Settings > Updates
        Normal = 1,     // Red dot on the Settings icon
        Aggressive = 2, // Persistent top-banner
    };

    static UpgradeNudge& instance();

    /// Read current intensity from Config. Cached; call `reload()` after
    /// a Config mutation to refresh.
    Intensity get_intensity() const;

    /// Returns true if the UI should show a red dot on the Settings icon.
    /// Requires: Intensity >= Normal, update available, not currently printing.
    bool should_show_settings_badge() const;

    /// Returns true if the UI should show the persistent top-banner.
    /// Requires: Intensity == Aggressive, update available, not currently
    /// printing, and the available version has not already been dismissed.
    bool should_show_banner() const;

    /// Current available version, or empty string if no update cached.
    /// Convenience wrapper over UpdateChecker::get_cached_update().
    std::string get_available_version() const;

    /// Record that the user dismissed the banner for the current available
    /// version. Persists to Config as `/upgrade_nudge/dismissed_version`.
    /// The banner will stay suppressed until UpdateChecker reports a
    /// *different* version than the dismissed one.
    void dismiss_current_version();

    /// Re-read Config values. Call after `Config::save()` if other code paths
    /// mutate the nudge settings directly.
    void reload();

    UpgradeNudge(const UpgradeNudge&) = delete;
    UpgradeNudge& operator=(const UpgradeNudge&) = delete;

  private:
    UpgradeNudge();
    ~UpgradeNudge() = default;

    /// Common gate used by both badge and banner queries.
    bool is_update_visible_now() const;

    mutable std::mutex mu_;
    Intensity intensity_ = Intensity::Off;
    std::string dismissed_version_;
};

} // namespace helix
