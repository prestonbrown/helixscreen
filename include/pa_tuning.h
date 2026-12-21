// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Pressure-advance tuning by eye, during a test print.
//
// HelixScreen prints a small hollow tower whose corners show pressure-advance
// artefacts, and drives K itself: on each layer change it sends
// SET_PRESSURE_ADVANCE for that layer's band, so the file carries no PA
// commands and the user can take over at any moment. What the user finally
// picks from is the K the printer REPORTED for each layer, not the K that was
// planned, because the printer is the only witness to what was in effect.
//
// Everything here is pure: no LVGL, no network. The overlay feeds it events
// and sends the commands it asks for.

#include "banded_tuning.h"
#include "json_fwd.h"
#include "state/part_shape.h"
#include "tuning_test_print.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::pa {

/// Klipper accepts any non-negative K; this ceiling only stops a runaway
/// stepper from asking for a value no extruder can use.
inline constexpr float kMinK = 0.0f;
inline constexpr float kMaxK = 2.0f;

float clamp_k(float k);

/// K formatted the way tuning guides and slicers quote it: four decimals.
std::string format_k(float k);

/// The file the linear tuner uploads and prints its tower from.
inline constexpr const char* kTunerTowerFile = tuning::kPaTowerFile;
/// The print_stats filename the firmware's own tower (PRINT_PA_TOWER) prints under.
inline constexpr const char* kFirmwareTowerPrintName = tuning::kFirmwarePaTowerPrintName;

using tuning::is_tuner_print;

/// The command that sets K on one extruder. smooth_time is left alone.
std::string set_pa_gcode(const std::string& extruder, float k);

/// Step sizes offered for a live nudge, smallest first. A bowden K is an
/// order of magnitude above a direct-drive one, so the large steps exist for it.
inline constexpr float kStepSizes[] = {0.001f, 0.005f, 0.01f, 0.05f};
inline constexpr int kStepCount = 4;
inline constexpr int kDefaultStepIndex = 1;

enum class ExtruderKind : int { DirectDrive = 0, Bowden = 1 };

/// The planned K sweep: band 0 prints at start_k, the last band at end_k.
struct Ramp {
    float start_k = 0.0f;
    float end_k = 0.1f;
    int bands = 10;
};

/// The sweep every tuning guide starts from for this extruder kind.
Ramp default_ramp(ExtruderKind kind);

/// The tower. A hollow square: corners are where pressure advance shows, and a
/// thin wall keeps every layer short enough that a band is a few minutes.
struct TowerGeometry {
    float first_layer_mm = 0.25f;
    float layer_mm = 0.2f;
    /// Layers below the first band, at start_k, so the first band does not sit
    /// on the squashed first layer.
    float base_mm = 1.0f;
    float band_mm = 3.0f;
    float size_mm = 40.0f;
    int perimeters = 2;
};

/// Total layers for a tower with `bands` bands.
int layer_count(const TowerGeometry& g, int bands);

/// Top-of-layer Z for 1-based `layer`.
float layer_z(const TowerGeometry& g, int layer);

/// The band 1-based `layer` belongs to: -1 for the base, else 0..bands-1.
int band_for_layer(const TowerGeometry& g, int bands, int layer);

/// The ramp's planned K for 1-based `layer`.
float ramp_k_for_layer(const TowerGeometry& g, const Ramp& r, int layer);

using tuning::AreaSources;
using tuning::MachineMacros;
using tuning::MacroParamsLookup;
using tuning::pick_machine_macros;
using tuning::printable_area;
using tuning::PrintArea;
using tuning::start_macro_call;

/// Everything the gcode generator needs. Coordinates are gcode space. The
/// machine setup's heater is the extruder K is tuned on.
struct TestPrintParams : tuning::MachineSetup {
    TowerGeometry geometry;
    int bands = 10;
    float bed_x_min = 0.0f;
    float bed_x_max = 220.0f;
    float bed_y_min = 0.0f;
    float bed_y_max = 220.0f;
    /// K to put back when the tower ends, so a crash, an abandoned run or a
    /// reprint from history never leaves the last band's K behind. nullopt
    /// when the original was never reported: nothing to restore.
    std::optional<float> restore_k;
    float nozzle_diameter_mm = 0.4f;
    float filament_diameter_mm = 1.75f;
    /// Wall speed. Fast enough that the corners show the artefact.
    float wall_speed_mm_s = 100.0f;
    /// The most the hotend melts of @c material, mm³/s (helix::max_flow::limit_for());
    /// 0 when unknown.
    float max_flow_mm3_s = 0.0f;
    /// The limit is the head's cap rather than the material's.
    bool max_flow_is_hotend_cap = false;
    float first_layer_speed_mm_s = 25.0f;
    /// Part-cooling fan from the third layer on, 0-100.
    int fan_percent = 100;
    /// The start macro already purged: the tower draws no prime line of its own.
    bool skip_prime = false;
};

/// Generate the test print: starts through the printer's start macro (or homes
/// and heats itself), primes, prints, and ends through the end macro (or cools
/// down itself); reports layers with SET_PRINT_STATS_INFO; never sets K.
std::string generate_test_gcode(const TestPrintParams& p);

/// The tower generate_test_gcode() prints, as boxes for its thumbnail: the
/// walls to the top layer and the brim around their foot.
std::vector<shape::Box> tower_shape(const TestPrintParams& p);

using tuning::JobEnd;
using tuning::machine_finish_lines;
using tuning::machine_ready_lines;

/// Rough wall-clock for the print itself, heat-up excluded.
int estimate_print_seconds(const TestPrintParams& p);

/// The width every loop of the tower prints at, mm.
[[nodiscard]] float wall_line_width_mm(const TestPrintParams& p);

/// The wall speed's flow, mm³/s: speed x layer height x wall_line_width_mm().
[[nodiscard]] float wall_flow_mm3_s(const TestPrintParams& p);

/// Lowers the wall and first-layer speeds, in whole mm/s, until their flow
/// fits p.max_flow_mm3_s; nothing changes while the limit is unknown, and a
/// speed the limit would take under 1 mm/s stays as it is.
/// @return true when the walls' flow was over the limit.
bool hold_to_flow_limit(TestPrintParams& p);

/// One height range the printer reported a single K for: positions are
/// layers, low and high the band's Z.
using tuning::Band;
using tuning::BandLog;
using tuning::fit_bands;

/// The tuning run: the shared banded session, with layers as its positions and
/// K as its value.
class TuningSession : public tuning::BandedSession {
  public:
    /// Asks the caller to set K on the printer.
    using SendK = SendValue;

    explicit TuningSession(SendK send);

    /// @p original_k is nullopt when the printer never reported one: the run
    /// then has nothing to restore.
    void start(const TowerGeometry& g, const Ramp& r, std::optional<float> original_k);
    /// 1-based layer now printing. 0 means not started yet; a layer past the
    /// tower's last is the end gcode, and records nothing.
    void on_layer(int layer) {
        on_position(layer);
    }
    /// The printer reported K for the extruder being tuned. On the top layer
    /// the original K coming back unasked is the end gcode's restore, which can
    /// arrive in the same status frame as the end marker and ahead of it: it
    /// ends logging instead of overwriting the top band.
    void on_k_reported(float k) {
        on_value_reported(k);
    }
    /// The K keep_current() would apply.
    float ending_k() const {
        return ending_value();
    }
    int layer() const {
        return position();
    }
    /// Last K the printer reported, or the original before any report.
    float current_k() const {
        return current_value();
    }
    std::optional<float> original_k() const {
        return original();
    }
    const TowerGeometry& geometry() const {
        return geometry_;
    }
    const Ramp& ramp() const {
        return ramp_;
    }

  private:
    TowerGeometry geometry_;
    Ramp ramp_;
};

/// Where a tuned K is published in Moonraker's database, for other clients
/// (a slicer plugin) to read. Schema: docs/devel/PRESSURE_ADVANCE_TUNING.md.
inline constexpr const char* kMoonrakerNamespace = "helix-screen";
inline constexpr const char* kMoonrakerKey = "pressure_advance";

inline constexpr const char* kSourceTuned = "tuned";

/// The `source` of a K the printer measured with `provider_id`'s procedure.
std::string measured_source(const std::string& provider_id);

/// One result, as published.
struct SavedK {
    float k = 0.0f;
    std::string extruder;
    std::string material;
    int nozzle_temp = 0;
    /// Spoolman ids, 0 when no spool was active.
    int spool_id = 0;
    int filament_id = 0;
    std::string filament_name;
    /// ISO 8601 UTC.
    std::string updated;
    /// How the value was found: kSourceTuned for a tower the user judged,
    /// measured_source(provider id) for a printer that measured it.
    std::string source = kSourceTuned;
};

/// `existing` (the key's current value, or null) with `saved` recorded as the
/// latest result, as the extruder's latest, and as its filament's when it has
/// one. Other entries are kept.
nlohmann::json merge_moonraker_record(const nlohmann::json& existing, const SavedK& saved);

/// A spool mounted on a specific extruder (a tool changer's per-tool assignment).
struct SpoolOnExtruder {
    int spool_id = 0;
    std::string extruder;
};

/// The extruder a newly active spool feeds: the one whose tool holds it, else
/// the active extruder (a single hotend, or lanes into one).
std::string extruder_for_spool(int spool_id, const std::vector<SpoolOnExtruder>& mounted,
                               const std::string& active_extruder);

/// Whether a spool activation should apply its saved K. Never mid-print: a
/// slicer that sets PA in its start gcode has already spoken, and an AMS swap
/// during a print must not override it. Never on an extruder running a
/// nonlinear model: a saved K is a classic value, and ADVANCE= there would set
/// linear_advance to it. Never while @p owned_elsewhere: something else on the printer
/// (a spool tag reader's override) sets PA for the spools it reads.
bool should_auto_apply_on_activation(bool printing, bool nonlinear_model,
                                     std::optional<float> saved_k, bool owned_elsewhere);

} // namespace helix::pa
