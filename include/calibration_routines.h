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
#include "json_fwd.h"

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
    Gcode, ///< send a command and wait for Klipper to answer it
    /// Send a command whose firmware may first answer that it wants the
    /// machine positioned (`waits_reply`) and does nothing more. The routine
    /// has the owner position it beforehand, so on that reply it sends the
    /// command once more at once. Done only on the firmware's `done_reply`.
    PositionedGcode,
    Prompt,     ///< ask the owner to do something by hand, then wait for their tap
    PowerCycle, ///< ask for a power cycle and pick up again once the printer is back
    /// SAVE_CONFIG, done once Klipper is back from the restart it causes. Reached
    /// only when every action before it finished, so a failed run saves nothing.
    SaveConfig,
};

/// The picture beside a routine's instruction. The values are
/// calibration_routine_overlay.xml's cal_routine_art.
enum class RoutineArt : uint8_t {
    None = 0,
    Hands = 1, ///< the owner moves something by hand
    Power = 2, ///< the printer's power switch
};

/// How a command's own console lines say how far along it is: a line that
/// begins with `prefix` and a number places the command between `start` and
/// `end` on one axis, and a line that begins with `done_prefix` says it is
/// finished. The range is read from the printer's config when it is there.
struct ProgressSource {
    /// Without Klipper's "// " prefix. The number follows it directly.
    const char* prefix;
    const char* done_prefix;
    /// Where the printer's config keeps the range's two ends: a section and
    /// the keys in it. Their values are numbers on the same axis as the lines.
    const char* section;
    const char* start_key;
    const char* end_key;
    /// The ends when the config does not give them.
    double start_fallback;
    double end_fallback;
};

/// The two ends of a ProgressSource's range, as numbers on the lines' axis.
struct ProgressRange {
    double start = 0.0;
    double end = 0.0;
};

/// @p source's range from the printer's config (IMoonrakerAPI::query_configfile's
/// answer, section -> key -> value as text or number); each end the config
/// does not give is the source's fallback.
[[nodiscard]] ProgressRange progress_range(const ProgressSource& source,
                                           const nlohmann::json& config);

/// How far through its command @p line says the printer is, 0 to 1: a line
/// that begins with the source's prefix and a number is that number's place in
/// @p range, clamped; its done_prefix line is 1. nullopt for any other line,
/// or while the range has no length.
[[nodiscard]] std::optional<double>
progress_fraction(const ProgressSource& source, std::string_view line, const ProgressRange& range);

/// One action of a routine. Every string is untranslated English except
/// `waits_reply` and `done_reply`, the firmware's own words; the screen passes
/// the rest through lv_tr().
struct RoutineAction {
    RoutineOp op = RoutineOp::Gcode;
    /// Gcode and PositionedGcode: the command. Prompt: what the owner does.
    /// PowerCycle: what the owner does to cycle the power.
    const char* text = "";
    /// Gcode, PositionedGcode and SaveConfig: the step line while the command runs.
    const char* phase = "";
    /// Prompt and PowerCycle: the picture beside the instruction.
    RoutineArt art = RoutineArt::None;
    /// Prompt: the button the owner taps when done. PowerCycle: the button that
    /// goes on once the printer is back.
    const char* button = "";
    /// Gcode and PositionedGcode: how long Klipper may take to answer before
    /// the routine asks whether it is still busy; 0 is IMoonrakerAPI::kMacroTimeoutMs.
    uint32_t timeout_ms = 0;
    /// PositionedGcode: how the firmware's reply that it wants positioning
    /// begins, and its whole reply that it finished this command, both
    /// without Klipper's "// " prefix.
    const char* waits_reply = "";
    const char* done_reply = "";
    /// PowerCycle: what the screen says once the printer is back.
    const char* back_prompt = "";
    /// Gcode: the console lines that say how far the command has got; null
    /// when the screen can only count finished actions.
    const ProgressSource* progress = nullptr;
};

[[nodiscard]] constexpr RoutineAction routine_gcode(const char* command, const char* phase,
                                                    uint32_t timeout_ms = 0,
                                                    const ProgressSource* progress = nullptr) {
    return {RoutineOp::Gcode, command, phase, RoutineArt::None, "", timeout_ms, "", "", "",
            progress};
}
[[nodiscard]] constexpr RoutineAction
routine_positioned_gcode(const char* command, const char* phase, uint32_t timeout_ms,
                         const char* waits_reply, const char* done_reply) {
    return {RoutineOp::PositionedGcode,
            command,
            phase,
            RoutineArt::None,
            "",
            timeout_ms,
            waits_reply,
            done_reply,
            "",
            nullptr};
}
[[nodiscard]] constexpr RoutineAction routine_prompt(RoutineArt art, const char* text,
                                                     const char* button) {
    return {RoutineOp::Prompt, text, "", art, button, 0, "", "", "", nullptr};
}
[[nodiscard]] constexpr RoutineAction routine_power_cycle(const char* hint, const char* back_prompt,
                                                          const char* button) {
    return {RoutineOp::PowerCycle, hint,   "", RoutineArt::Power, button, 0, "", "",
            back_prompt,           nullptr};
}

[[nodiscard]] constexpr RoutineAction routine_save_config(const char* phase) {
    return {
        RoutineOp::SaveConfig, "SAVE_CONFIG", phase, RoutineArt::None, "", 0, "", "", "", nullptr};
}

/// Whether a console @p line is exactly the firmware's reply @p reply, once
/// Klipper's "// " respond_info prefix and trailing spaces are set aside, so
/// "...axes=Z" never matches a line for Z1. An empty @p reply matches nothing.
[[nodiscard]] bool firmware_reply_is(std::string_view line, std::string_view reply);

/// A console @p line as the firmware worded it: without Klipper's "// "
/// respond_info prefix and trailing spaces.
[[nodiscard]] std::string firmware_reply_text(std::string_view line);

/// Whether a console @p line from the firmware is the reply @p reply
/// (RoutineAction::waits_reply): it begins with it once Klipper's "// "
/// respond_info prefix is set aside. An empty @p reply matches nothing.
[[nodiscard]] bool firmware_reply_begins(std::string_view line, std::string_view reply);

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

/// Every routine with a catalog step of its own, in run order. The catalog runs them ahead of its
/// own steps.
[[nodiscard]] const std::array<RoutineInfo, kRoutineCount>& routine_infos();

/// The routine @p id, or nullptr for an id that is not a routine. Also knows
/// "input_shaper", the catalog's own step, for firmware_measures_shapers().
[[nodiscard]] const RoutineInfo* routine_info(std::string_view id);

/// Whether a K2's firmware offers CALIBRATE_CUT_POS, as a gcode_macro (stock) or
/// as the Kalico port's Python command (its [motor_control] and [box] objects, on
/// Kalico only: a stock K2 publishes both without the command).
/// The one rule behind the Calibration screen's cutter routine and the CFS
/// device menu's Calibrate Cutter button.
[[nodiscard]] bool k2_cutter_calibration_available(const PrinterDiscovery& hw);

/// Whether only the firmware's own routine measures this printer's input shapers:
/// its heads sit on separate carriages, each with its own accelerometer and its own
/// saved shapers, which HelixScreen's X/Y test and [input_shaper] save know nothing
/// about. True also when the routine itself is missing (find_routine() says).
[[nodiscard]] bool firmware_measures_shapers(const PrinterDiscovery& hw);

/// The routines this printer's firmware offers, in routine_infos() order, then its
/// input shaper routine.
[[nodiscard]] std::vector<Routine> available_routines(const PrinterDiscovery& hw);

/// The ids of available_routines(), for CatalogInputs::routines.
[[nodiscard]] std::vector<std::string> available_routine_ids(const PrinterDiscovery& hw);

/// This printer's version of routine @p id, or nullopt where it has none.
[[nodiscard]] std::optional<Routine> find_routine(const PrinterDiscovery& hw, std::string_view id);

} // namespace helix::calibration
