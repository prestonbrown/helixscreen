// include/happy_hare_status_parse.h
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_path_sensors.h"
#include "ams_types.h"
#include "json_fwd.h"
#include "lane_translation.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/**
 * @file happy_hare_status_parse.h
 * @brief Happy Hare's `printer.mmu` status object, read into plain structs.
 *
 * Moonraker sends deltas, so every parsed field is a std::optional and an
 * omitted one reads as nullopt: a parse never resets state, the backend overlays
 * what a frame carries onto what it holds. A per-gate array is a
 * std::vector of optionals sized as the frame sent it. Pure: no locks, no
 * AmsState.
 */
namespace helix::happy_hare {

template <typename T> using GateArray = std::optional<std::vector<std::optional<T>>>;

/// The selector/filament state: where the MMU is and what it is doing.
struct MmuCoreDelta {
    std::optional<int> gate; ///< -1 = none, -2 = bypass
    std::optional<int> tool;
    std::optional<bool> filament_loaded; ///< from `filament`: "Loaded" / "Unloaded"
    std::optional<std::string> reason_for_pause;
    /// What to do next about the pause (v4.2+); "" outside a pause, absent before v4.2.
    std::optional<std::string> pause_hint;
    std::optional<std::string> action;
    std::optional<int> filament_pos;
    std::optional<int> bowden_progress; ///< clamped to [-1, 100]
    std::optional<bool> has_bypass;
    /// `enabled`: false after MMU ENABLE=0, when Happy Hare refuses every MMU command.
    std::optional<bool> enabled;
    /// `is_homed`: every unit's selector knows its position. A unit without a
    /// moving selector always reads homed.
    std::optional<bool> is_homed;
    /// `next_tool`: the tool the change under way is loading, -1 between changes.
    std::optional<int> next_tool;
    /// `print_state` names a job Happy Hare is running or holding paused ("started",
    /// "printing", "pause_locked", "paused"). Its own print start clears next_tool.
    std::optional<bool> in_print;
};

/// How many gates there are and how they split across units.
struct MmuTopologyDelta {
    std::optional<int> num_units; ///< at least 1
    /// Per-unit gate counts, from `unit_gate_counts` when it names any, else
    /// from `num_gates` (a "6,4" string, an integer or an array).
    std::optional<std::vector<int>> gate_counts;
    std::optional<int> active_unit;
    std::optional<std::vector<int>> ttg_map; ///< tool -> gate
};

/// What the MMU says about each gate's spool, one array per key.
struct GateIdentityDelta {
    GateArray<int> gate_status; ///< -1 unknown, 0 empty, 1 available, 2 from buffer
    /// gate_color_rgb: 0xRRGGBB integers, or [r, g, b] floats in 0..1.
    GateArray<uint32_t> color_rgb;
    GateArray<ams::ColorReading> color; ///< gate_color hex strings
    GateArray<std::string> material;
    GateArray<std::string> vendor; ///< v4 gate_vendor
    GateArray<int> spool_id;
    GateArray<int> temperature;
    GateArray<std::string> name;          ///< gate_name
    GateArray<std::string> filament_name; ///< gate_filament_name (EMU)
    GateArray<int> endless_spool_group;
    /// 4.2 gate_remaining_weight / gate_initial_weight: net grams, -1 unknown.
    GateArray<int> remaining_weight;
    GateArray<int> initial_weight;
    /// TD-1 scanner measurement: gate_td (transmission distance, null when
    /// unmeasured) and gate_td1_color (RRGGBB, "" when unmeasured).
    GateArray<float> td;
    GateArray<ams::ColorReading> td1_color;
};

struct EncoderDelta {
    std::optional<int> flow_rate;
    std::optional<float> desired_headroom;
    std::optional<float> detection_length;
    std::optional<float> headroom;
    std::optional<float> min_headroom;
};

struct FlowguardDelta {
    std::optional<bool> enabled;
    std::optional<bool> active;
    std::optional<std::string> trigger;
    std::optional<float> level;
    std::optional<float> max_clog;
    std::optional<float> max_tangle;
    std::optional<std::string> reason; ///< v4: why the last trip fired
    std::optional<int> encoder_mode;
    /// The object carries buffer FlowGuard's own readings (level, trigger,
    /// max_clog). An encoder-only v4 unit publishes just {active, enabled,
    /// encoder_mode}: the encoder's clog detection, not buffer FlowGuard.
    bool buffer_data = false;
};

/// v4 `tangle_prevention` object.
struct TanglePreventionDelta {
    std::optional<bool> enabled;
    std::optional<bool> active;
    std::optional<bool> boosted;
    std::optional<float> threshold;
    std::optional<float> release;
};

/// One `fans` entry (v4.1+): a unit whose fans Happy Hare manages.
struct MmuFanUnit {
    std::string unit;     ///< The unit's name, which MMU_FAN's UNIT= accepts
    int first_gate = -1;  ///< The unit's first gate, -1 when not published
    bool enabled = false; ///< Automatic (temperature-driven) fan management
    /// FAN_FORCED per fan: 0 off, 1 on, 2 auto; nullopt for a gate without a fan.
    std::vector<std::optional<int>> modes;
};

/// The v4 extended status: eSpooler, sync feedback, clog detection, counters.
struct MmuTelemetryDelta {
    std::optional<std::string> espooler_active; ///< v3; v4 keeps it as a deprecated alias
    /// v4 `espooler`: one operation per gate ('', off, rewind, assist, print).
    /// A non-string entry reads as ''.
    std::optional<std::vector<std::string>> espooler;
    std::optional<std::string> sync_feedback_state;
    std::optional<float> sync_feedback_bias; ///< sync_feedback_bias_modelled
    std::optional<float> sync_feedback_bias_raw;
    /// v4 `sync_feedback_enabled`: whether MMU_SYNC_FEEDBACK control is on.
    std::optional<bool> sync_feedback_enabled;
    /// v4.1 `fans`: one entry per unit with managed fans.
    std::optional<std::vector<MmuFanUnit>> fans;
    std::optional<bool> sync_drive;
    std::optional<int> clog_detection_enabled;
    std::optional<EncoderDelta> encoder;
    std::optional<FlowguardDelta> flowguard;
    std::optional<TanglePreventionDelta> tangle_prevention;
    std::optional<std::string> led_exit_effect; ///< leds.unit0.exit_effect
    std::optional<float> sync_feedback_flow_rate;
    std::optional<float> toolchange_purge_volume;
    /// num_toolchanges as a 0-based index of the current change, -1 for none.
    std::optional<int> current_toolchange;
    /// slicer_tool_map.total_toolchanges; 0 when the object is present without
    /// one.
    std::optional<int> number_of_toolchanges;
    std::optional<SpoolmanMode> spoolman_mode;
    std::optional<int> pending_spool_id;
    /// 4.3 `pending_spool_id_timeout`: the Klipper reactor time the pending
    /// assignment is dropped at; null (pending_spool_id_timeout_null) when none.
    std::optional<double> pending_spool_id_timeout;
    bool pending_spool_id_timeout_null = false;
    /// Fields published as JSON null. v4 sends these for a selected unit that
    /// has no buffer (sync feedback, flowguard) or no encoder; v3 never does.
    bool sync_feedback_bias_null = false;
    bool sync_feedback_bias_raw_null = false;
    bool sync_feedback_enabled_null = false;
    bool flowguard_null = false;
    bool encoder_null = false;
    /// `tangle_prevention` was in the frame (null or not): only v4 publishes it.
    bool v4_marker = false;
};

/// `sensors`: the pre-gate sensor readings.
struct MmuSensorsDelta {
    /// Per-gate entries in object order: gate index and whether the sensor is
    /// triggered (null and non-booleans read as not triggered). v3 names them
    /// `mmu_pre_gate_N`; v4 names them `mmu_entry_N`, and lists them only while
    /// no gate is selected.
    std::vector<std::pair<int, bool>> pre_gate;
    /// The aggregate `mmu_pre_gate` of EMU boxes, which only knows the active
    /// gate.
    std::optional<bool> aggregate_pre_gate;
    /// Whether the toolhead / extruder-entry sensors are fitted and enabled:
    /// the dict carries their key whenever they are fitted, null when disabled.
    bool has_toolhead_sensor = false;
    bool has_extruder_sensor = false;
#if HELIX_HAS_PATH_SENSORS
    /// Every entry as published, in object order: nullopt where Happy Hare sent null (the
    /// sensor is disabled). Read onto the path with classify_sensor_name().
    std::vector<std::pair<std::string, std::optional<bool>>> readings;
#endif
};

#if HELIX_HAS_PATH_SENSORS
/// A Happy Hare sensor name read as a place on the filament path.
struct PathSensorName {
    PathSensorPlace place = PathSensorPlace::LaneEntry;
    /// Per-lane sensors: the gate a `_<N>` suffix names, or -1 for the bare name, which
    /// `sensors` uses for the selected gate's.
    int gate = -1;
    /// What a `<name>:` prefix names (a unit, or a toolhead); empty without one.
    std::string prefix;
};

/// Where @p name stands on the path, across the v3 and v4 vocabularies: mmu_entry /
/// mmu_pre_gate, mmu_exit / mmu_gear, mmu_shared_exit / mmu_gate, extruder, toolhead, each
/// optionally `<prefix>:` qualified and per-gate ones `_<N>` suffixed. nullopt for a name
/// that is not a presence sensor on the path (buffer switches, the encoder, touch endstops).
[[nodiscard]] std::optional<PathSensorName> classify_sensor_name(std::string_view name);

/// `homing` (4.3): the endstops an active homing move seeks, qualified names as
/// MMU_SENSORS prints them; empty when no homing move runs.
struct HomingDelta {
    std::vector<std::string> endstops;
    bool triggered = true; ///< homing toward the sensor triggering (false: until it clears)
};
#endif // HELIX_HAS_PATH_SENSORS

struct DryingObjectDelta {
    std::optional<bool> active;
    std::optional<float> current_temp_c;
    std::optional<float> target_temp_c;
    std::optional<int> remaining_min;
    std::optional<int> duration_min;
    std::optional<int> fan_pct;
};

/// One unit's running cycle from `drying` (Happy Hare development builds,
/// 798f83a6). Times are Klipper's reactor clock, the clock of a status frame's
/// eventtime.
struct DryingCycle {
    std::optional<float> temp_c;
    std::optional<int> time_min;
    std::optional<float> humidity_target;
    std::optional<double> start_time;
    /// nullopt while a queued gate has not started, so the end is not known.
    std::optional<double> end_time;
};

/// A drying cycle as MMU_HEATER's console report describes it. Released Happy Hare
/// (3.x, 4.x) publishes only `drying_state` in its status, so the cycle's length, time
/// left, temperature and humidity target reach a client only through this report,
/// which every MMU_HEATER DRY=1 and every bare MMU_HEATER prints to all clients. A
/// field is nullopt when the report does not carry it.
struct DryingReport {
    /// "Drying filaments in gates: 0,1,2,3"; empty when the report names none.
    std::vector<int> gates;
    std::optional<int> time_min;
    /// A shared heater's time left; with a heater per gate, the longest of the gates
    /// drying.
    std::optional<int> remaining_min;
    /// A shared heater's drying temperature; with a heater per gate, the highest gate
    /// target.
    std::optional<float> temp_c;
    std::optional<float> humidity_target;
};

/// The drying report in one notify_gcode_response line, or nullopt when the text is
/// not one. Klipper sends a multi-line respond_info as one "// a\n// b" string, and a
/// report opens with "MMU filament drying cycle started:" or "MMU is in filament drying
/// cycle:". Only Happy Hare's exact wording is read: a line worded any other way leaves
/// its field unknown, never a guessed number.
[[nodiscard]] std::optional<DryingReport> parse_drying_report(std::string_view text);

/// Whether one notify_gcode_response line says the whole drying cycle ended: it
/// completed, reached its humidity goal, or was cancelled. "Cancelled drying for gates:"
/// ends only those gates and is not one.
[[nodiscard]] bool parse_drying_cycle_ended(std::string_view text);

/// `drying_state`: an object (KMS) or one string per gate (EMU).
struct DryingDelta {
    std::optional<DryingObjectDelta> object;
    std::optional<std::vector<std::string>> per_gate;
};

struct MmuStatusDelta {
    MmuCoreDelta core;
    MmuTopologyDelta topology;
    GateIdentityDelta identity;
    MmuTelemetryDelta telemetry;
    std::optional<MmuSensorsDelta> sensors;
#if HELIX_HAS_PATH_SENSORS
    /// `homing`, when the frame carries it (null reads as no homing move).
    std::optional<HomingDelta> homing;
#endif
    std::optional<DryingDelta> drying;
    /// `drying`: per unit in unit order, nullopt for a unit not drying.
    std::optional<std::vector<std::optional<DryingCycle>>> drying_cycles;
    /// The endless-spool ENABLE bit, from `endless_spool_enabled` or its older
    /// spelling `endless_spool`.
    std::optional<bool> endless_spool_enabled;
#if HELIX_HAS_PAUSE_COUNTDOWN
    /// A pause's deadlines on Klipper's reactor clock (4.3): `hotend_off_time` (the
    /// paused extruder's heater goes off) and `idle_timeout_time` (Klipper's idle
    /// timeout fires). Outer nullopt: not in this frame; inner nullopt: not counting.
    std::optional<std::optional<double>> hotend_off_time;
    std::optional<std::optional<double>> idle_timeout_time;
#endif
};

/// What the connect-time `mmu_machine` / `configfile.settings` pair says about
/// how an install is laid out.
///
/// Happy Hare 3 keeps every tunable on `[mmu]`. Happy Hare 4 has no `[mmu]`: it
/// splits the tunables across `[mmu_parameters]` (machine-wide), one
/// `[mmu_unit_parameters <unit>]` per unit and `[mmu_toolhead <name>]`, and
/// publishes `happy_hare_version` on `mmu_machine`, which v3 never does.
struct MachineLayout {
    std::string version;             ///< happy_hare_version; empty when neither source names one
    double version_number = 0;       ///< the version as a number (3.42, 4.0); 0 when unknown
    bool v4 = false;                 ///< version 4 or later: the split layout
    int num_units = 1;               ///< mmu_machine.num_units, v4 only
    std::string unit_params_section; ///< "mmu_unit_parameters <unit 0>", v4 only
    std::string toolhead_section;    ///< "mmu_toolhead <name>" unit 0 uses, v4 only
    /// Whether any unit has a bypass, from mmu_machine.unit_N.has_bypass. v4
    /// only: v4 publishes printer.mmu.has_bypass as a constant true.
    std::optional<bool> has_bypass;

    /// Whether the install is Happy Hare @p version or later. An unknown
    /// version is none of them, so an install that names none keeps the
    /// oldest behavior.
    [[nodiscard]] bool since(double version) const {
        return version_number >= version;
    }
};

/// The release that added each capability a version gate asks about.
inline constexpr double kGateWeightsSince = 4.2; ///< gate_*_weight, MMU_GATE_MAP WEIGHT=

/// One unit's machine fields. v3 and v4 both publish them on the live
/// `mmu_machine` object as `unit_0`, `unit_1`, ...; an older v3 has them only on
/// configfile's `[mmu_machine]`, read as a single unit.
struct MachineUnit {
    /// The unit's `[mmu_unit <name>]` name as written. Happy Hare prefixes the unit's own
    /// sensors ("<name>:mmu_shared_exit") and its save_variables keys with it. Empty when not
    /// published.
    std::string name;
    std::string display_name; ///< v4 `display_name`; empty when not published
    std::string vendor;       ///< hardware family, e.g. "ERCF"; empty when not published
    /// The hardware a unit Happy Hare runs as "Other" is, read off what the printer's config
    /// defines for it (other_unit_family()); empty otherwise. Only what the unit looks like
    /// follows it: Happy Hare itself still runs the unit as "Other".
    std::string family;
    std::string selector_type;                    ///< e.g. "VirtualSelector" (Type B)
    int first_gate = -1;                          ///< -1 when not published
    int num_gates = 0;                            ///< 0 when not published
    std::string filament_heater;                  ///< shared enclosure heater
    std::string environment_sensor;               ///< shared enclosure sensor
    std::vector<std::string> filament_heaters;    ///< one per gate of THIS unit
    std::vector<std::string> environment_sensors; ///< one per gate of THIS unit
    std::optional<bool> has_bypass;
    bool filament_always_gripped = false;
    std::optional<bool> filament_buffer;
    /// From the unit's configfile `[mmu_unit <name>] encoder`; nullopt when the
    /// install does not say (v3)
    std::optional<bool> has_encoder;
    /// The unit's sync-feedback buffer can park at its spring rest
    /// (MMU_SYNC_FEEDBACK RELEASE=1): its `[mmu_buffer <name>]` has an
    /// analog_pin (a proportional sensor) and a buffer_spring_state other
    /// than none.
    bool buffer_can_release = false;
    /// The gear motor itself turns the spool (a type-B unit without an
    /// eSpooler): `[mmu_unit <name>] gear_rotates_spool`, else Happy Hare's own
    /// default for the unit's vendor (ViViD and QIDI Box).
    bool gear_rotates_spool = false;
};

/// A per-unit capability v4 checks before it accepts a command or a
/// MMU_TEST_CONFIG parameter.
enum class UnitFeature {
    Servo,          ///< MMU_SERVO
    SelectorSpeed,  ///< selector_move_speed
    Encoder,        ///< encoder calibration, gate calibration, encoder clog mode
    SyncToExtruder, ///< sync_to_extruder (v4: not on an always-gripped unit)
    FilamentBuffer, ///< gear_from_filament_buffer_speed (v4)
};

/// Whether @p unit has @p feature. v3 knows only Type A from Type B, so there
/// every selector feature means "not a VirtualSelector" and the v4-only guards
/// always pass. An unknown selector type passes.
[[nodiscard]] bool unit_supports(const MachineUnit& unit, UnitFeature feature, bool v4);

/// The hardware family a unit Happy Hare calls "Other" is, from the sections the printer's config
/// defines (configfile settings); empty when none says. One row per family.
[[nodiscard]] std::string other_unit_family(const nlohmann::json& settings);

/// Every unit in order. Lists come as a JSON array or a comma-separated string.
[[nodiscard]] std::vector<MachineUnit> read_machine_units(const nlohmann::json& settings,
                                                          const nlohmann::json& live_mmu_machine);

/// Enclosure heaters or environment sensors across every unit: one shared name
/// when every unit uses the same one, else one entry per gate in global gate
/// order ("" for a gate with none). A single unit keeps its own form.
struct UnitObjects {
    std::string shared;
    std::vector<std::string> per_gate;
    /// Each gate's object from its own unit's per-gate list, in global gate
    /// order; "" for a gate whose unit has none, or only one shared object.
    std::vector<std::string> own_per_gate;
};
enum class UnitObjectKind { Heater, EnvironmentSensor };
[[nodiscard]] UnitObjects collect_unit_objects(const std::vector<MachineUnit>& units,
                                               UnitObjectKind kind);

/// @param settings         configfile.settings (may be empty)
/// @param live_mmu_machine the live `mmu_machine` status object (may be empty)
[[nodiscard]] MachineLayout read_machine_layout(const nlohmann::json& settings,
                                                const nlohmann::json& live_mmu_machine);

/// The name the install @p layout describes accepts for the tunable @p key,
/// which callers spell the way HelixScreen does. Clog detection is named three
/// ways: ENABLE_CLOG_DETECTION / MMU_CALIBRATION_CLOG_LENGTH before 3.42,
/// FLOWGUARD_ENCODER_MODE / FLOWGUARD_ENCODER_MAX_MOTION from 3.42 on. Empty
/// when that version has no such parameter.
[[nodiscard]] std::string_view param_name(std::string_view key, const MachineLayout& layout);

/// Whether v4 keeps tunable @p key (v3 spelling) per unit, so a multi-unit
/// MMU_TEST_CONFIG setting it needs UNIT=.
[[nodiscard]] bool param_is_per_unit(std::string_view key);

/// The configfile value of the tunable @p key (v3 spelling) from whichever
/// section @p layout keeps it in, or nullptr.
[[nodiscard]] const nlohmann::json* find_config_param(const nlohmann::json& settings,
                                                      const MachineLayout& layout,
                                                      std::string_view key);

/// A configfile number: Klipper reports parsed settings as numbers, and
/// hand-written settings carry numeric strings.
[[nodiscard]] std::optional<float> read_config_number(const nlohmann::json* v);

/// The prefix Happy Hare's per-unit save_variables keys start with: "mmu_<unit>_", or "mmu_"
/// for a unit with no name. Klipper's save_variables lowercases every key, so the unit's
/// name is lowercased here while MachineUnit::name keeps it as published.
[[nodiscard]] std::string save_variables_unit_prefix(const MachineUnit& unit);

/// Each gate's calibrated bowden length in mm, in global gate order, from
/// save_variables' `variables`; -1 for a gate not calibrated or not saved. v4 keeps
/// one list per unit, `mmu_<unit>_bowden_lengths`, indexed by the unit's own gates;
/// v3 one list, `mmu_calibration_bowden_lengths`. Empty when neither is saved.
[[nodiscard]] std::vector<float> read_bowden_lengths(const nlohmann::json& variables,
                                                     const std::vector<MachineUnit>& units);
#if HELIX_HAS_TOOL_MAP_EDITOR
/// A configfile integer list: Klipper reports a parsed intlist as an array,
/// and hand-written settings carry "0,1,2". Empty when absent or malformed.
[[nodiscard]] std::vector<int> read_config_int_list(const nlohmann::json* v);
#endif // HELIX_HAS_TOOL_MAP_EDITOR

/// One gate's `filament_switch_sensor mmu_entry_<gate>` object. v4's
/// printer.mmu.sensors covers only the selected gate, so these Klipper objects
/// are the per-gate source there. Fields are nullopt when the frame omits them.
struct EntrySensorReading {
    int gate = -1; ///< global gate index
    std::optional<bool> detected;
    std::optional<bool> enabled;
};

/// Every `filament_switch_sensor mmu_entry_<N>` object in a status notification's
/// params, in object order.
[[nodiscard]] std::vector<EntrySensorReading>
parse_entry_sensor_objects(const nlohmann::json& params);

#if HELIX_HAS_PATH_SENSORS
/// One `filament_switch_sensor <name>` object Happy Hare registers for a path sensor.
struct SensorObjectReading {
    std::string name; ///< the object's sensor name, e.g. "mmu_exit_2", "unit0:mmu_shared_exit"
    std::optional<bool> detected;
    std::optional<bool> enabled;
};

/// Every `filament_switch_sensor` object in a status notification's params whose name
/// classify_sensor_name() places on the path, in object order.
[[nodiscard]] std::vector<SensorObjectReading>
parse_path_sensor_objects(const nlohmann::json& params);
#endif // HELIX_HAS_PATH_SENSORS

[[nodiscard]] MmuCoreDelta parse_core(const nlohmann::json& mmu);
[[nodiscard]] MmuTopologyDelta parse_topology(const nlohmann::json& mmu);
[[nodiscard]] GateIdentityDelta parse_gate_identity(const nlohmann::json& mmu);
[[nodiscard]] MmuTelemetryDelta parse_telemetry(const nlohmann::json& mmu);
[[nodiscard]] MmuStatusDelta parse_mmu_status(const nlohmann::json& mmu);

/// Happy Hare's espooler word ("rewind", "assist", "" for idle) as an action.
[[nodiscard]] SpoolMotorAction spool_motor_action(const std::string& state);

/// Happy Hare's sync_feedback_state as the system buffer's shape: nullopt when
/// sync feedback is absent or "disabled".
[[nodiscard]] std::optional<BufferMotion> sync_feedback_motion(const std::string& state);

/// Happy Hare's sync_feedback_state as the feedback control's state: None for
/// "unavailable" (no buffer) and anything unknown.
[[nodiscard]] BufferFeedback sync_feedback_control(const std::string& state);

} // namespace helix::happy_hare
