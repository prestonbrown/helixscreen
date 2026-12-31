// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "led/light_hold.h"

#include <functional>
#include <string>

class DisplayManager; // NAMESPACE_OK: declared in the global namespace

namespace helix {

class PrinterState;

/// Makes the chamber light follow the display's sleep when Settings > Display asks for it
/// (#2255). Once per process, after the display exists.
void wire_chamber_light_sleep(DisplayManager& display);

/// Points the firmware's sleep reports at the session's printer and pays a wake owed to
/// it. Runs at the end of every discovery (a discovery tail step), when the session's
/// subjects exist and the firmware is known.
void bind_chamber_light_sleep(PrinterState& state, const std::string& printer_id);

/// The firmware's sleep reports follow @p state's current subjects: bound since they
/// were last initialized.
[[nodiscard]] bool chamber_light_sleep_follows(PrinterState& state);

/// The printer can run G-code: the socket is up and Klipper is ready. Right after a
/// reconnect this reads Klipper's last known state until the fresh one arrives, so a
/// wake can go to a Klipper that restarted meanwhile. Klipper refuses it and the wake
/// counts as paid; the restart has reset SMART_STATUS's screen state, and the light
/// stays as the restart left it.
[[nodiscard]] bool printer_takes_gcode(PrinterState& state);

/// Tells @p reporter when @p state's printer can take G-code again, which pays a wake
/// owed across a Klipper restart or a socket drop. One per discovery: constructing it
/// names the printer (dropping a wake owed to another one) and pays a wake owed to
/// this one if it can. @p on_ready runs each time after the reporter was told.
class SleepReportFeed {
  public:
    SleepReportFeed(light_hold::SleepReporter& reporter, PrinterState& state,
                    const std::string& printer_id, std::function<void()> on_ready = {});

    /// Bound to @p state's current subjects.
    [[nodiscard]] bool follows(PrinterState& state) const;

  private:
    void on_change();

    light_hold::SleepReporter& reporter_;
    PrinterState& state_;
    std::function<void()> on_ready_;
    SubjectLifetime lifetime_;
    ObserverGuard klippy_observer_;
    ObserverGuard connection_observer_;
};

} // namespace helix
