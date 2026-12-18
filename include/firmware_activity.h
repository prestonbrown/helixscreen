// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "json_fwd.h"

#include <optional>

namespace helix {
class PrinterDiscovery;
} // namespace helix

/**
 * @file firmware_activity.h
 * @brief What a firmware says the printer is busy doing outside a print.
 *
 * Some firmwares keep a machine state of their own beside Klipper's: a
 * calibration, a firmware update, a leveling routine. Started from another
 * client (a web UI, a macro, the vendor's app), it runs with no print job, so
 * nothing else tells the screen the printer is taken.
 *
 * This is the one module that knows which firmwares report such a state and
 * what each value means. Generic code asks the questions below and never names
 * a firmware. Adding one is a row in the provider table.
 */
namespace helix::firmware_activity {

/// One thing the printer is busy with.
struct Activity {
    /// What the printer is doing, untranslated (pass it through lv_tr()).
    /// nullptr: idle, or a state the screen already shows elsewhere.
    const char* label = nullptr;
    /// The firmware moves the machine by itself until it ends, so nothing
    /// else may. False for routines a screen steps through, which keep
    /// sending their own moves.
    bool holds_motion = false;

    [[nodiscard]] bool busy() const {
        return label != nullptr;
    }
};

/// Status objects to subscribe, as a Moonraker `objects` map (object name to
/// the fields read). Empty when the firmware reports no such state.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);

/// The activity one Moonraker status frame reports.
///
/// nullopt is "this frame says nothing": the firmware reports no such state,
/// or the field is absent, as it is from a delta where it did not change.
/// Callers keep their last answer on nullopt.
[[nodiscard]] std::optional<Activity> from_status(const PrinterDiscovery& hw,
                                                  const nlohmann::json& status);

} // namespace helix::firmware_activity
