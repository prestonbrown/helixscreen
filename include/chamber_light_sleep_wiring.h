// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "led/light_hold.h"

class DisplayManager; // NAMESPACE_OK: declared in the global namespace

namespace helix {

class PrinterState;

/// Makes the chamber light follow the display's sleep when Settings > Display asks for it
/// (#2255). Once per process, after the display exists.
void wire_chamber_light_sleep(DisplayManager& display);

/// Points the firmware's sleep reports at the session's printer. Every printer session,
/// after its PrinterState subjects exist: a wake owed to the previous printer is dropped.
void bind_chamber_light_sleep(PrinterState& state);

/// The printer can run G-code: the socket is up and Klipper is ready. A drop leaves
/// Klipper's last state in place, so READY alone can be stale.
[[nodiscard]] bool printer_takes_gcode(PrinterState& state);

/// Tells @p reporter when @p state's printer can take G-code again, which pays a wake
/// owed across a Klipper restart or a socket drop. Constructed per printer session, so
/// constructing one drops a wake owed to an earlier printer.
class SleepReportFeed {
  public:
    SleepReportFeed(light_hold::SleepReporter& reporter, PrinterState& state);

  private:
    void on_change();

    light_hold::SleepReporter& reporter_;
    PrinterState& state_;
    ObserverGuard klippy_observer_;
    ObserverGuard connection_observer_;
};

} // namespace helix
