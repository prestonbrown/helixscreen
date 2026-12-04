// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Firmware calibration routines: the calibrations a printer's own firmware
// runs (motor calibration, motorized belt tensioning, the cutter's position,
// ...), each written down as data that ScriptedStep runs.
//
// This module is the ONLY place that knows which firmwares offer which
// routines and how each one runs. The calibration catalog and the Calibration
// screen ask it and never name a firmware. A firmware's version of a routine
// is one row in the provider table in calibration_routines.cpp; a new kind of
// routine is one RoutineInfo row there and one tile on the Calibration screen.
// No LVGL.

#include "calibration_catalog.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::calibration {

/// One thing a routine does, in order.
enum class RoutineOp : uint8_t {
    Gcode,      ///< send a command and wait for Klipper to answer it
    Prompt,     ///< ask the owner to do something by hand, then wait for their tap
    PowerCycle, ///< ask for a power cycle and pick up again once the printer is back
};

/// What a Gcode action leaves in the firmware's memory.
enum class FirmwareHold : uint8_t {
    None,
    /// The firmware now waits for a later command and keeps waiting until
    /// Klipper restarts; stopping before that command leaves it waiting.
    Arms,
    /// The command the firmware was waiting for; it waits no more.
    Releases,
};

/// The picture beside a routine's instruction. The values are
/// calibration_routine_overlay.xml's cal_routine_art.
enum class RoutineArt : uint8_t {
    None = 0,
    Hands = 1, ///< the owner moves something by hand
    Power = 2, ///< the printer's power switch
};

/// One action of a routine. Every string is untranslated English; the screen
/// passes it through lv_tr().
struct RoutineAction {
    RoutineOp op = RoutineOp::Gcode;
    /// Gcode: the command. Prompt: what the owner does. PowerCycle: what the
    /// owner does to cycle the power, shown while the routine waits.
    const char* text = "";
    /// Gcode: the step line while the command runs.
    const char* phase = "";
    /// Prompt and PowerCycle: the picture beside the instruction.
    RoutineArt art = RoutineArt::None;
    /// Prompt: the button the owner taps when done.
    const char* button = "";
    /// Gcode: how long Klipper may take to answer before the routine starts
    /// asking whether it is still busy; 0 is IMoonrakerAPI::kMacroTimeoutMs.
    uint32_t timeout_ms = 0;
    /// Gcode: what the command leaves in the firmware's memory.
    FirmwareHold hold = FirmwareHold::None;
};

[[nodiscard]] constexpr RoutineAction routine_gcode(const char* command, const char* phase,
                                                    uint32_t timeout_ms = 0,
                                                    FirmwareHold hold = FirmwareHold::None) {
    return {RoutineOp::Gcode, command, phase, RoutineArt::None, "", timeout_ms, hold};
}
[[nodiscard]] constexpr RoutineAction routine_prompt(RoutineArt art, const char* text,
                                                     const char* button) {
    return {RoutineOp::Prompt, text, "", art, button, 0, FirmwareHold::None};
}
[[nodiscard]] constexpr RoutineAction routine_power_cycle(const char* resume_hint) {
    return {RoutineOp::PowerCycle, resume_hint, "", RoutineArt::Power, "", 0, FirmwareHold::None};
}

/// One way to run a routine, picked on its intro ("X belt", "Y belt").
struct RoutineVariant {
    /// Untranslated; empty when the routine has only one way.
    const char* label = "";
    std::vector<RoutineAction> actions;
};

/// One firmware's version of a routine, as this printer offers it.
struct Routine {
    /// The calibration step id (calibration_catalog.h), also the history key.
    std::string id;
    /// Which provider row matched, for logs.
    std::string provider;
    /// At least one; the first is the default.
    std::vector<RoutineVariant> variants;
};

/// The most numbered lines a routine's intro shows.
inline constexpr size_t kRoutineIntroSteps = 4;

/// What every firmware's version of a routine shares: the facts the catalog
/// and the Calibration screen show. Strings are untranslated English.
struct RoutineInfo {
    const char* id;
    const char* name;
    /// One line on what it does.
    const char* description;
    /// What the owner must know before starting; empty for nothing.
    const char* warning;
    /// What happens, in order, for the intro's numbered lines; unused slots are nullptr.
    std::array<const char*, kRoutineIntroSteps> steps;
    Tier tier;
    int minutes;
    bool loud;
    bool needs_hands;
    bool power_cycle;
    PrereqSet prereqs;
};

/// Every routine, in run order. The catalog runs them ahead of its own steps.
[[nodiscard]] const std::array<RoutineInfo, kRoutineCount>& routine_infos();

/// The routine @p id, or nullptr for an id that is not a routine.
[[nodiscard]] const RoutineInfo* routine_info(std::string_view id);

/// The routines this printer's firmware offers, in routine_infos() order.
[[nodiscard]] std::vector<Routine> available_routines(const PrinterDiscovery& hw);

/// The ids of available_routines(), for CatalogInputs::routines.
[[nodiscard]] std::vector<std::string> available_routine_ids(const PrinterDiscovery& hw);

/// This printer's version of routine @p id, or nullopt where it has none.
[[nodiscard]] std::optional<Routine> find_routine(const PrinterDiscovery& hw, std::string_view id);

} // namespace helix::calibration
