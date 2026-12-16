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
/// A wake is reported only to answer a sleep that reached the printer: the wake
/// command can switch the light on, so a wake from dim, the first wake after
/// startup, or a wake after a sleep that never went out sends nothing.
class SleepReporter {
  public:
    struct Ports {
        /// The report for @p sleeping on the current printer; empty when it wants none.
        std::function<std::string(bool sleeping)> gcode;
        /// Hands @p gcode to the printer. False when it could not go out.
        std::function<bool(const std::string& gcode)> send;
    };

    explicit SleepReporter(Ports ports);

    /// The display went to sleep (true) or woke (false).
    void on_display_sleep(bool sleeping);

  private:
    Ports ports_;
    bool sleep_reported_ = false;
};

} // namespace helix::display_report
