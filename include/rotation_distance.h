// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Extruder rotation distance, measured: the user marks the filament, the printer
// extrudes a known length, and a caliper says how far the mark really moved. The new
// rotation_distance is the old one times actual / requested (Klipper's
// docs/Rotation_Distance.md, "measure and trim").
//
// That formula also hides a wrong gear_ratio behind an odd rotation_distance, so a
// result too far off to be a trim is matched against extruders whose gearing is known.
//
// Pure: no LVGL, no I/O. RotationDistanceFlow (rotation_distance_flow.h) runs the steps.

#include "json_fwd.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::rotation_distance {

/// One [extruder] section's drive, as configfile.settings reports it.
struct Drive {
    std::string section;            ///< "extruder", "extruder1"
    double rotation_distance = 0.0; ///< mm of filament per turn of the final gear
    double gear_ratio = 1.0;        ///< motor turns per turn of the final gear; 1 when none
    std::string gear_text;          ///< "50:17", "" when the config names none
    /// Klipper refuses a single longer extrude (max_extrude_only_distance).
    double max_extrude_mm = 50.0;
};

/// Every extruder section of @p settings with a rotation_distance of its own.
[[nodiscard]] std::vector<Drive> drives_from(const nlohmann::json& settings);

/// The extruders whose published Klipper values a far-off result is matched with.
struct KnownExtruder {
    const char* name;
    double rotation_distance;
    const char* gear_text; ///< Klipper's gear_ratio spelling; "" for none
    double gear_ratio;
};
[[nodiscard]] const std::vector<KnownExtruder>& known_extruders();

/// Extruded for a normal measurement: as much as the mark allows between these two, in
/// kLengthStepMm steps. A tenth more stays between the mark and the reference point, so a
/// result as long as a trim can be still leaves a mark to measure to.
inline constexpr double kFullLengthMm = 100.0;
inline constexpr double kShortLengthMm = 50.0;
inline constexpr double kLengthStepMm = 10.0;
/// The mark distance that gets kFullLengthMm.
inline constexpr double kFullMarkMm = 110.0;
/// After a mark that ran into the extruder: short enough for a 5:1 error to stay visible
/// from the suggested mark.
inline constexpr double kCoarseLengthMm = 20.0;
/// Where the screen suggests the mark. A common caliper reads 150 mm.
inline constexpr double kSuggestedMarkMm = 120.0;
inline constexpr double kMinMarkMm = 60.0;
inline constexpr double kMaxMarkMm = 200.0;

/// How much to extrude with the mark @p mark_mm from the reference point; 0 when the mark
/// is too close.
[[nodiscard]] double extrude_length_for(double mark_mm, bool coarse);

enum class Verdict : uint8_t {
    Accurate = 0, ///< within what a caliper can tell; a save changes next to nothing
    Trim,         ///< the ordinary case: save the new rotation_distance
    GearSuspect,  ///< too far off for a trim; see gear_matches()
    NoFeed,       ///< the filament hardly moved: slipping, jammed or not gripped
    MarkGone,     ///< the mark went inside: far too much came out to measure
    Recheck,      ///< a coarse length came out close: measure at full length
};

/// An error up to this is a caliper's and a marker line's own.
inline constexpr double kAccuratePercent = 0.5;
/// Grip and filament move a right gearing by a few percent, never by this much.
inline constexpr double kTrimPercent = 10.0;
inline constexpr double kNoFeedPercent = 5.0;

struct Result {
    Verdict verdict = Verdict::Accurate;
    double requested_mm = 0.0;
    double actual_mm = 0.0;
    double error_percent = 0.0;     ///< positive: more came out than asked
    double rotation_distance = 0.0; ///< the measured value, rounded as it is saved
    /// Filament per turn of the motor, whatever gearing the config claims.
    double mm_per_motor_turn = 0.0;
};

/// @p mark_mm and @p remaining_mm are caliper readings from one reference point to the
/// mark, before and after extruding @p requested_mm.
[[nodiscard]] Result evaluate(const Drive& drive, double requested_mm, double mark_mm,
                              double remaining_mm, bool coarse);
/// The result of a mark that is no longer visible.
[[nodiscard]] Result mark_gone(double requested_mm);

/// A known extruder that would explain a measurement, with the pair to save for it.
struct GearMatch {
    std::string name;
    std::string gear_text;          ///< "" removes gear_ratio
    double rotation_distance = 0.0; ///< measured, for that gearing
};

/// How far a known extruder's filament per motor turn may sit from the measured one.
inline constexpr double kGearMatchPercent = 6.0;
inline constexpr size_t kMaxGearMatches = 4;

/// Known extruders that fit @p result, closest first, at most kMaxGearMatches. Extruders
/// geared as @p drive already says are left out: their gearing is not what is wrong.
[[nodiscard]] std::vector<GearMatch> gear_matches(const Drive& drive, const Result& result);

/// As printer.cfg gets it: three decimals, as Klipper's own docs round it.
[[nodiscard]] std::string format_distance(double rotation_distance);

/// The value in Klipper's answer to SET_EXTRUDER_ROTATION_DISTANCE without DISTANCE,
/// "Extruder 'extruder' rotation distance set to 22.678951"; nullopt for another line,
/// another extruder, or a direction inverted at runtime (a negative value).
[[nodiscard]] std::optional<double> parse_live_reply(const std::string& line,
                                                     const std::string& extruder);

} // namespace helix::rotation_distance
