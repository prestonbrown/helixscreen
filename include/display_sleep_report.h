// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Telling the printer's firmware that the display slept or woke.
//
// Some firmware acts on the screen state itself: it switches its chamber light and
// status LEDs off when the screen goes dark and back on when it wakes. That firmware
// expects the screen to report the change with a G-code. The provider table in
// display_sleep_report.cpp is the ONLY place that knows which firmware wants this and
// what to send; generic code asks sleep_gcode() / wake_gcode() and never names a
// firmware. Adding a firmware means adding one row there.

#include <functional>
#include <string>

namespace helix {
class PrinterDiscovery;
} // namespace helix

namespace helix::display_report {

/// G-code reporting that the display went to sleep, or empty when the printer's
/// firmware does not listen for it.
[[nodiscard]] std::string sleep_gcode(const PrinterDiscovery& hw);

/// G-code reporting that the display woke, or empty. It may switch lights on.
[[nodiscard]] std::string wake_gcode(const PrinterDiscovery& hw);

/// Name of the matched firmware, for logging. Empty when none matches.
[[nodiscard]] std::string provider_name(const PrinterDiscovery& hw);

/// Sends the sleep and wake reports as the display changes. Main thread only.
///
/// The firmware switches the light off on a sleep report, so a sleep is reported only
/// while the printer is idle and the light is on: mid-print it would darken the print
/// (and its camera), and a light the user switched off would come back on at the wake.
/// A wake is reported only to answer a sleep that reached the printer, since the wake
/// command can switch the light on. A wake that could not go out stays owed and goes
/// out when the printer can next run G-code with the display awake, once
/// discovery has named its firmware.
class SleepReporter {
  public:
    struct Ports {
        /// The report for @p sleeping on the current printer; empty when it wants none.
        std::function<std::string(bool sleeping)> gcode;
        /// A print is preparing, running or paused, or Klipper reports itself busy.
        std::function<bool()> printer_busy;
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

} // namespace helix::display_report
