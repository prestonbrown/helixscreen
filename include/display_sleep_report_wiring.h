// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_observer_guard.h"

#include "display_sleep_report.h"

#include <string>

class DisplayManager; // NAMESPACE_OK: DisplayManager is a global class

namespace helix {

class PrinterState;

/// Reports display sleep and wake to firmware that switches its lights with the
/// screen (display_report::SleepReporter). Once per process, after the display exists.
void wire_display_sleep_report(::DisplayManager& display);

/// Points the sleep reports at the session's printer and pays a wake owed to it. Runs
/// at the end of every discovery (a discovery tail step), when the session's subjects
/// exist and the firmware is known.
void bind_display_sleep_report(PrinterState& state, const std::string& printer_id);

/// The sleep reports follow @p state's current subjects: bound since they were last
/// initialized.
[[nodiscard]] bool display_sleep_report_follows(PrinterState& state);

/// The printer can run G-code: the socket is up and Klipper is ready. Right after a
/// reconnect this reads Klipper's last known state until the fresh one arrives, so a
/// wake can go to a Klipper that restarted meanwhile. Klipper refuses it and the wake
/// counts as paid; the restart has reset SMART_STATUS's screen state, and the light
/// stays as the restart left it.
[[nodiscard]] bool printer_takes_gcode(PrinterState& state);

/// Tells @p reporter when @p state's printer can take G-code again, which pays a wake
/// owed across a Klipper restart or a socket drop. One per discovery: constructing it
/// names the printer (dropping a wake owed to another one) and pays a wake owed to
/// this one if it can.
class SleepReportFeed {
  public:
    SleepReportFeed(display_report::SleepReporter& reporter, PrinterState& state,
                    const std::string& printer_id);

    /// Bound to @p state's current subjects.
    [[nodiscard]] bool follows(PrinterState& state) const;

  private:
    void on_change();

    display_report::SleepReporter& reporter_;
    PrinterState& state_;
    SubjectLifetime lifetime_;
    ObserverGuard klippy_observer_;
    ObserverGuard connection_observer_;
};

} // namespace helix
