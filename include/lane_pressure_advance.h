// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * @file lane_pressure_advance.h
 * @brief Which pressure advance K a lane gets: the one decision, pure.
 *
 * Order, top wins: the print file's SET_PRESSURE_ADVANCE (owns the whole job), the lane's K,
 * the Spoolman filament's K, the per-material entry, printer.cfg. The decision and the job's
 * table both live here so the idle apply and the table the Klipper companion applies mid-print
 * cannot disagree. docs/devel/PRESSURE_ADVANCE_TUNING.md § "Which value applies".
 */
namespace helix::lane_pa {

/// The largest linear pressure advance K a lane record may hold, in seconds.
/// The plugin feature that installs the lane PA companion. It changes the K a
/// print runs with, so it is off until opted into.
inline constexpr const char* kLanePaFeature = "lane_pa";
inline constexpr int kLanePaMinVersion = 1;

inline constexpr float kMaxK = 2.0f;

/// Two Ks closer than this are the same K: Klipper reports 6 decimals, a record keeps 4.
inline constexpr float kSameKTolerance = 5e-5f;

/// Whether @p k is a K a lane may carry: finite, 0 (pressure advance off) up to kMaxK.
[[nodiscard]] inline bool valid_k(float k) {
    return std::isfinite(k) && k >= 0.0f && k <= kMaxK;
}

/// Where a decided K came from.
enum class Source { None, Lane, Filament, Material, Config };

/// Why a decision applies nothing.
enum class Skip {
    None,
    Printing,       ///< a job holds the machine: only the companion changes K mid-print
    NonlinearModel, ///< the extruder's model takes five parameters, not one K
    OwnedElsewhere, ///< a spool tag reader sets PA for the spools it reads
    NothingSaved,   ///< neither the lane nor its filament holds a K
    AlreadyApplied, ///< the extruder already runs this K
};

/// A lane's own K and the nozzle it was found on (unset = unknown).
struct LaneK {
    float k = 0.0f;
    std::optional<double> nozzle_mm;
};

struct Inputs {
    bool printing = false;
    bool nonlinear_model = false;
    bool owned_elsewhere = false;
    std::optional<LaneK> lane;
    std::optional<float> filament_k;
    /// The nozzle diameter on the extruder this K would go to
    std::optional<double> nozzle_mm;
    /// The extruder's current K
    std::optional<float> live_k;
};

struct Decision {
    std::optional<float> k;
    Source source = Source::None;
    Skip skip = Skip::None;
};

/// A K found on @p tuned_mm applies on @p now_mm: the same size to two decimals, or either
/// one unknown.
[[nodiscard]] bool nozzle_matches(std::optional<double> tuned_mm, std::optional<double> now_mm);

/// What to send when a lane starts feeding an extruder. Printing, owned-elsewhere and a
/// nonlinear model skip first; then the lane's K (on a matching nozzle), else the filament's;
/// then AlreadyApplied when the extruder runs it.
[[nodiscard]] Decision decide_activation(const Inputs& in);

/// One lane the job uses, with everything its row's value is chosen from.
struct TableInput {
    std::string lane;     ///< the lane's name as the backend's change command names it
    std::string extruder; ///< the extruder the lane feeds
    Inputs in;
    std::optional<float> material_k; ///< the per-material entry for the lane's material
    std::optional<float> config_k;   ///< the extruder's configured pressure_advance
};

struct JobFacts {
    bool sets_pressure_advance = false;
    std::string filename;
};

struct TableRow {
    std::string lane;
    std::string extruder;
    float k = 0.0f;
    std::string source; ///< source_name() of where k came from
};

/// One row per lane the job uses: lane > filament > material entry > config. Empty when the
/// file sets PA; a lane on a nonlinear extruder, or one a tag reader owns, gets no row.
[[nodiscard]] std::vector<TableRow> build_table(const std::vector<TableInput>& lanes,
                                                const JobFacts& job);

/// What applies to a lane, in a line under its K: where the lane's own K came from ("From
/// calibration, 0.4 mm", "Set by hand"), else the Spoolman filament's, else the config default.
[[nodiscard]] std::string lane_k_note(const std::optional<float>& lane_k, std::string_view source,
                                      const std::optional<double>& nozzle_mm,
                                      const std::optional<float>& filament_k);

/// The decimals a K is shown and entered with.
inline constexpr int kKDecimals = 4;

/// A K as the editor and the notes show it: kKDecimals decimals.
[[nodiscard]] std::string format_k(float k);

/// A printer tool as the lane rule reads it, in ToolState's order.
struct ToolFeed {
    int slot = -1;        ///< the first filament system's slot that always feeds it, else -1
    std::string extruder; ///< the extruder (heater) it prints with
};

/// The extruder a lane's K belongs to: the one of the tool its slot @p slot always feeds (a
/// tool changer's head), else of tool number @p tool in @p tools, else the printer's one
/// extruder. Where there are several and neither names one, none is known.
[[nodiscard]] std::optional<std::string> lane_k_extruder(int slot, int tool,
                                                         const std::vector<ToolFeed>& tools);

/// The extruder a K on slot @p slot (feeding G-code tool @p tool, or -1) belongs to, by the
/// printer's tools as ToolState lists them now. lane_k_extruder() is the rule.
[[nodiscard]] std::optional<std::string> lane_extruder_now(int slot, int tool);

/// "lane", "filament", "material", "config" or "none".
[[nodiscard]] std::string source_name(Source s);

} // namespace helix::lane_pa
