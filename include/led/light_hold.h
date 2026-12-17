// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Holding the chamber light on.
//
// After a print stops for a pause, an error or a cancel, someone usually walks over
// to look at the printer, and that is when idle timers switch the light off. The
// hold switches the light on and keeps it on until the next print starts or the
// user switches it off. Service mode holds it the same way.
//
// Some firmware switches the light off by itself: on an idle timer, or when the
// screen reports that it went dark. The provider table in light_hold.cpp is the ONLY
// place that knows which firmware does what, how to suspend its timer and what to
// report when the display sleeps or wakes; generic code asks hold_gcode() /
// release_gcode() / display_sleep_gcode() / display_wake_gcode() and never names a
// firmware. Adding a firmware means adding one row there.

#include "led/led_devices.h"
#include "print_lifecycle_state.h"

#include <functional>
#include <optional>
#include <string>

namespace helix {
class PrinterDiscovery;
enum class KlippyState;
} // namespace helix

namespace helix::light_hold {

/// G-code that stops the printer's own idle light timer, or empty when the
/// printer has none this table knows. Suspends it for the Klipper session only.
[[nodiscard]] std::string hold_gcode(const PrinterDiscovery& hw);

/// G-code that gives the printer's idle light timer back, or empty. It may switch
/// the light on, so it is sent only while the light is on or a print is starting.
[[nodiscard]] std::string release_gcode(const PrinterDiscovery& hw);

/// G-code reporting that the display went to sleep, or empty when the printer's
/// firmware does not listen for it. The firmware may switch the light off.
[[nodiscard]] std::string display_sleep_gcode(const PrinterDiscovery& hw);

/// G-code reporting that the display woke, or empty. It may switch the light on.
[[nodiscard]] std::string display_wake_gcode(const PrinterDiscovery& hw);

/// A firmware's own idle light timer as the Chamber Light picker drives it: one status
/// object publishing `enabled` (bool) and `timeout` (seconds), and the G-code that sets
/// them. Persistence is the firmware's business.
struct IdleTimer {
    std::string status_object;
    /// The G-code that sets the timeout, up to the seconds: append the number.
    std::string set_timeout_gcode_prefix;
    std::string enable_gcode;
    std::string disable_gcode;
};

/// The printer's idle light timer, or nullopt when the matched firmware has none this
/// table knows (or no firmware matches).
[[nodiscard]] std::optional<IdleTimer> idle_timer(const PrinterDiscovery& hw);

/// Name of the matched firmware, for logging. Empty when none matches.
[[nodiscard]] std::string provider_name(const PrinterDiscovery& hw);

/// Sends the display sleep and wake reports as the display changes. Main thread only.
///
/// The firmware switches the light off on a sleep report, so a sleep is reported only
/// while the printer is idle, the light is on and nothing holds it: mid-print it would
/// darken the print (and its camera), and a light the user switched off would come
/// back on at the wake. A wake is reported only to answer a sleep that reached the
/// printer, since the wake command can switch the light on. A wake that could not go
/// out stays owed and goes out when the printer can next run G-code with the display awake, once
/// discovery has named its firmware.
class SleepReporter {
  public:
    struct Ports {
        /// The report for @p sleeping on the current printer; empty when it wants none.
        std::function<std::string(bool sleeping)> gcode;
        /// A print is preparing, running or paused, or Klipper reports itself busy.
        std::function<bool()> printer_busy;
        /// Something holds the light on (LightHoldController::held()).
        std::function<bool()> light_held;
        /// The chamber light is known to be off.
        std::function<bool()> light_off;
        /// The printer can run G-code now: connected, with Klipper ready.
        std::function<bool()> klippy_ready;
        /// Hands @p gcode to the printer. False when it could not go out.
        std::function<bool(const std::string& gcode)> send;
    };

    explicit SleepReporter(Ports ports);

    /// The display went to sleep (true) or woke (false).
    void on_display_sleep(bool sleeping);

    /// The printer became able to run G-code: an owed wake goes out if the display is
    /// awake.
    void on_printer_ready();

    /// The session's printer is @p printer_id. A wake owed to another printer is
    /// dropped; one owed to this printer, as after a reconnect that rebuilt the
    /// session, is kept.
    void on_printer_changed(const std::string& printer_id);

  private:
    void report_wake();

    Ports ports_;
    bool display_asleep_ = false;
    /// A sleep report reached the printer and no wake has since.
    bool firmware_dark_ = false;
    /// The printer the reports go to (Config's printer id).
    std::string printer_id_;
};

/// What a print lifecycle transition does to the hold.
enum class Trigger {
    None,
    Hold,    ///< A job that held the machine stopped: paused, failed or canceled.
    Release, ///< A print is starting or resuming: preparing or printing.
};

[[nodiscard]] Trigger lifecycle_trigger(PrintState prev, PrintState now);

/// Why the light is held. Each reason is held and released on its own: a failure
/// hold follows the setting, a service hold follows service mode.
enum class Reason { Failure, Service };

/// Keeps the chamber light on while any reason holds it. Main thread only.
class LightHoldController {
  public:
    struct Ports {
        /// The "Keep light on after a failed print" setting.
        std::function<bool()> enabled;
        /// A job holds the machine (preparing, printing or paused).
        std::function<bool()> job_active;
        /// The chamber light's device id; empty when the printer has none.
        std::function<std::string()> light;
        std::function<led::PowerState(const std::string&)> power;
        std::function<void(const std::string&)> switch_on;
        std::function<void(const std::string&)> send_gcode;
        std::function<std::string()> hold_gcode;
        std::function<std::string()> release_gcode;
        /// The firmware's timer was suspended (true) or given back (false). Optional.
        std::function<void(bool suspended)> on_timer_suspended;
        /// The user set the firmware's idle timer to Never: giving the timer back must not
        /// re-enable it. Optional.
        std::function<bool()> timer_user_disabled;
    };

    explicit LightHoldController(Ports ports);

    /// The print lifecycle moved from @p prev to @p now. A print starting drops every
    /// hold; the firmware gets its timer back once the print reaches Printing, where
    /// the resume command cannot switch the light on.
    void on_lifecycle(PrintState prev, PrintState now);

    /// Klipper's state changed. A shutdown or error mid-job holds the light; Klipper
    /// coming back ready while held re-asserts the hold, since a restart forgets it.
    void on_klippy_state(KlippyState state);

    /// A device's state may have changed. A held light that was on and reads off
    /// was switched off by someone, which ends every hold.
    void on_light_state();

    /// The setting changed: turning it off ends a failure hold.
    void on_setting_changed();

    /// Switch the light on and hold it for @p reason.
    void hold(Reason reason);

    /// Drop @p reason. With no reason left, the firmware gets its timer back; the
    /// light stays as it is.
    void release(Reason reason);

    /// The session is ending while the printer can still be told: give the firmware
    /// its timer back if it is suspended. Sends nothing else.
    void before_disconnect();

    [[nodiscard]] bool held() const {
        return failure_held_ || service_held_;
    }

  private:
    void assert_hold();
    void release_firmware();
    void set_firmware_suspended(bool suspended);
    /// Sends the release G-code unless the user turned the timer off.
    void send_release();

    Ports ports_;
    bool failure_held_ = false;
    bool service_held_ = false;
    std::string held_light_;
    /// The held light has read on since the hold began, so an off reading is news.
    bool seen_on_ = false;
    /// The hold G-code went out and its release has not.
    bool firmware_suspended_ = false;
};

} // namespace helix::light_hold
