// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_observer_guard.h"

#include "display_sleep_report.h"

class DisplayManager; // NAMESPACE_OK: DisplayManager is a global class

namespace helix {

class PrinterState;

/// Reports display sleep and wake to firmware that switches its lights with the
/// screen (display_report::SleepReporter). Once per process, after the display exists.
void wire_display_sleep_report(::DisplayManager& display);

/// Points the sleep reports at the session's printer. Every printer session, after its
/// PrinterState subjects exist: a wake owed to the previous printer is dropped.
void bind_display_sleep_report(PrinterState& state);

/// The printer can run G-code: the socket is up and Klipper is ready. A drop leaves
/// Klipper's last state in place, so READY alone can be stale.
[[nodiscard]] bool printer_takes_gcode(PrinterState& state);

/// Tells @p reporter when @p state's printer can take G-code again, which pays a wake
/// owed across a Klipper restart or a socket drop. Constructed per printer session, so
/// constructing one drops a wake owed to an earlier printer.
class SleepReportFeed {
  public:
    SleepReportFeed(display_report::SleepReporter& reporter, PrinterState& state);

  private:
    void on_change();

    display_report::SleepReporter& reporter_;
    PrinterState& state_;
    ObserverGuard klippy_observer_;
    ObserverGuard connection_observer_;
};

} // namespace helix
