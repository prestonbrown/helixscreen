// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "afc_config_manager.h"
#include "ams_skew_support.h"
#if HELIX_HAS_AMS_STATISTICS
#include "afc_statistics.h"
#endif
#include "afc_status_parse.h"
#include "ams_dryer.h"
#include "ams_engine_backend.h"
#include "ams_insert_signals.h"
#include "ams_lane_faults.h"
#include "ams_lane_move.h"
#include "ams_lane_recovery.h"
#include "ams_load_head_choice.h"
#include "ams_load_sensor_place.h"
#include "ams_loaded_lane_key.h"
#include "ams_narration_matcher.h"
#include "ams_next_spool.h"
#include "ams_one_lane_per_spool.h"
#include "ams_path_sensors.h"
#include "ams_rfid_scan.h"
#include "ams_spool_retention.h"
#include "ams_statistics_source.h"
#include "ams_tip_forming.h"
#include "ams_tool_park.h"
#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "error_event.h"
#include "filament_slot_override_store.h"
#include "lane_observation.h"
#include "slot_registry.h"

#include <any>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace helix {

class AfcTestAccess;

/// A lane's sensor readings as AFC states them. By lane name and beside the registry's slots, which
/// know no backend's sensors.
struct AfcLaneSensors {
    bool prep = false;               ///< <lane>_prep optical sensor
    bool load = false;               ///< <lane>_load optical sensor
    bool loaded_to_hub = false;      ///< Latched at prep; cannot distinguish hub from prepped-once
    bool tool_loaded = false;        ///< Loaded into its toolhead, as AFC last published it
    bool has_selector = false;       ///< Whether `selector` was ever seen (HTLF, QuattroBox only)
    bool selector = false;           ///< Physical selector position sensor
    std::string buffer_status;       ///< Lane's buffer state (advance/trailing endstop wording)
    std::string filament_status;     ///< In Tool / Ready / Prep / Not Ready
    std::string filament_status_led; ///< Hex colour AFC drives the lane's status LED to
    std::string endstops;            ///< Comma-separated homing endstops configured on the lane
    std::string status;              ///< AFC's lane status word ("Loaded", "Ejecting", ...)
    /// When the prep sensor last came up: a lane motor stages a spool just inserted from then
    /// until its load sensor reads, for at most AmsBackendAfc::kPrepStagingWindow.
    std::optional<std::chrono::steady_clock::time_point> prep_since;
    float dist_hub = 0.0f; ///< Lane extruder's distance from the hub
};

/// A tool's state on a toolchanger, from its AFC_extruder (v1.2.0, #768). Absent on older AFC, so
/// the defaults mean nothing special. By name: AfcExtruderInfo goes by position and is rebuilt on
/// every update.
struct AfcToolState {
    std::string status;         ///< Per-tool AFC State ("ToolDock", "ToolPickup", "Idle", …)
    bool next_pickup = false;   ///< True on the tool about to be picked up
    bool is_standalone = false; ///< Standalone toolhead (own lane) vs lane-fed
};

/// One AFC_extruder's sensors and the lane seated in it. The sensors say that something is at the
/// toolhead, lane_loaded says whose; AFC sets both together.
struct AfcExtruderSensors {
    bool tool_start = false; ///< Toolhead entry sensor (tool_start_status)
    bool tool_end = false;   ///< Toolhead exit/nozzle sensor (tool_end_status)
    std::string lane_loaded; ///< Lane seated at this extruder; empty when none

    /// This toolhead is on the carriage now. AFC's own answer, and unlike Klipper's `toolchanger`
    /// object it can name two at once on an IDEX (#1201).
    bool on_shuttle = false;
    /// Older AFC never reports on_shuttle, and absent is not "not mounted".
    bool has_on_shuttle = false;
    /// Whether a tool_start / tool_end sensor is fitted, from AFC_extruder's
    /// tool_start / tool_end pin options. Unset until AFC reports each.
    std::optional<bool> start_sensor_fitted;
    std::optional<bool> end_sensor_fitted;
    /// The distances AFC moves this head's filament by, in mm. Unset until AFC reports each.
    std::optional<float> tool_stn;
    std::optional<float> tool_stn_unload;
    std::optional<float> tool_sensor_after_extruder;

    /// Whether a toolhead sensor is fitted, as far as AFC's status has said.
    [[nodiscard]] std::optional<bool> sensor_fitted() const {
        if (start_sensor_fitted.value_or(false) || end_sensor_fitted.value_or(false))
            return true;
        if (start_sensor_fitted && end_sensor_fitted)
            return false;
        return std::nullopt;
    }
};

/// A unit: type and name from AFC's "Box_Turtle Turtle_1", its object ("AFC_BoxTurtle Turtle_1")
/// and the lanes, extruders, hubs and buffers that object lists.
struct AfcUnitInfo {
    std::string klipper_key; ///< Klipper object key (e.g., "AFC_BoxTurtle Turtle_1")
    std::string name;        ///< Unit instance name (e.g., "Turtle_1", "AMS_1")
    std::string type;        ///< Unit type (e.g., "Box_Turtle", "OpenAMS")

    std::vector<std::string> lanes;     ///< Lane names belonging to this unit
    std::vector<std::string> extruders; ///< Extruder names for this unit
    std::vector<std::string> hubs;      ///< Hub names for this unit
    std::vector<std::string> buffers;   ///< Buffer names for this unit

    PathTopology topology = PathTopology::HUB; ///< Derived topology for this unit

    /// Per entry of `lanes`: through the hub, or direct to the extruder.
    std::vector<bool> lane_is_hub_routed;
};

/// The backend for AFC-Klipper-Add-On (Armored Turtle's Box Turtle and the other units AFC drives).
/// AFC calls a slot a lane, and lanes may have any name. What each object and command means:
/// docs/devel/FILAMENT_BACKEND_AFC.md.
class AmsBackendAfc : public AmsEngineBackend,
                      public helix::ILoadedLaneKey,
                      public helix::ILaneRecovery,
                      public helix::ILaneMove,
                      public helix::INarrationMatcher,
                      public helix::ISpoolRetention,
                      public helix::IOneLanePerSpool,
                      public helix::ILaneFaults,
                      public helix::IToolPark,
                      public helix::ILoadSensorPlace,
#if HELIX_HAS_PATH_SENSORS
                      public helix::IPathSensors,
#endif
                      public helix::IInsertSignals,
#if HELIX_HAS_AMS_DEVICE_EXTRAS
                      public helix::INextSpoolAssign,
#endif
#if HELIX_HAS_AMS_STATISTICS
                      public helix::IAmsStatistics,
#endif
                      public helix::ILoadHeadChoice,
                      public helix::IRfidScan,
                      public helix::ITipForming,
                      public helix::ISkewSupport {
  public:
    [[nodiscard]] helix::ams::SkewSupport skew_support() const override;

    // Not "lane_data", which AFC deletes on every Klipper boot and fills again. Listed in
    // private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-afc-overrides";

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ISkewSupport>()) {
            return static_cast<helix::ISkewSupport*>(this);
        }
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(&dryer_);
        }
        if (tag == helix::type_tag<helix::ILoadSensorPlace>()) {
            return static_cast<helix::ILoadSensorPlace*>(this);
        }
        if (tag == helix::type_tag<helix::ILoadHeadChoice>()) {
            return static_cast<helix::ILoadHeadChoice*>(this);
        }
        if (tag == helix::type_tag<helix::IRfidScan>()) {
            return static_cast<helix::IRfidScan*>(this);
        }
        if (tag == helix::type_tag<helix::ILaneRecovery>()) {
            return static_cast<helix::ILaneRecovery*>(this);
        }
        if (tag == helix::type_tag<helix::ILaneMove>()) {
            return static_cast<helix::ILaneMove*>(this);
        }
        if (tag == helix::type_tag<helix::INarrationMatcher>()) {
            return static_cast<helix::INarrationMatcher*>(this);
        }
        if (tag == helix::type_tag<helix::ISpoolRetention>()) {
            return static_cast<helix::ISpoolRetention*>(this);
        }
        if (tag == helix::type_tag<helix::IOneLanePerSpool>()) {
            return static_cast<helix::IOneLanePerSpool*>(this);
        }
        if (tag == helix::type_tag<helix::ILaneFaults>()) {
            return static_cast<helix::ILaneFaults*>(this);
        }
        if (tag == helix::type_tag<helix::IToolPark>()) {
            return static_cast<helix::IToolPark*>(this);
        }
        if (tag == helix::type_tag<helix::ITipForming>()) {
            return static_cast<helix::ITipForming*>(this);
        }
#if HELIX_HAS_AMS_DEVICE_EXTRAS
        if (tag == helix::type_tag<helix::INextSpoolAssign>()) {
            return static_cast<helix::INextSpoolAssign*>(this);
        }
#endif
        if (tag == helix::type_tag<helix::IInsertSignals>()) {
            return static_cast<helix::IInsertSignals*>(this);
        }
#if HELIX_HAS_PATH_SENSORS
        if (tag == helix::type_tag<helix::IPathSensors>()) {
            return static_cast<helix::IPathSensors*>(this);
        }
#endif
#if HELIX_HAS_AMS_STATISTICS
        if (tag == helix::type_tag<helix::IAmsStatistics>()) {
            return static_cast<helix::IAmsStatistics*>(this);
        }
#endif
        if (tag == helix::type_tag<helix::ILoadedLaneKey>()) {
            return static_cast<helix::ILoadedLaneKey*>(this);
        }
        return AmsEngineBackend::capability(tag);
    }

#if HELIX_HAS_AMS_DEVICE_EXTRAS
    // INextSpoolAssign: SET_NEXT_SPOOL_ID (AFC_spool.py), applied on the next lane
    // load only when AFC has Spoolman configured. AFC does not publish the pending id.
    [[nodiscard]] const char* next_spool_refusal() const override;
    AmsError assign_next_spool(int spool_id) override;
    [[nodiscard]] bool reports_pending_next_spool() const override {
        return false;
    }
#endif

#if HELIX_HAS_PATH_SENSORS
    // IPathSensors: each lane's prep and load, each unit's hub, each head's tool_start and
    // tool_end. Read-only: AFC's position is read from these same sensors.
    [[nodiscard]] std::vector<helix::PathSensor> path_sensors() const override;
    AmsError set_path_sensor_enabled(const std::string& id, bool enabled) override;
#endif

#if HELIX_HAS_AMS_STATISTICS
    // IAmsStatistics: the afc_stats namespace (ams_backend_afc_statistics.cpp). AFC pushes none of
    // it, so it is fetched at the start, when the screen opens, after a reset and after a print.
    [[nodiscard]] helix::AmsStatistics get_statistics() const override;
    void refresh_statistics() override;
    AmsError reset_counter(const std::string& id) override;
#endif

    // ILoadHeadChoice: a lane behind a filament switch.
    /// The extruders a filament switch can route @p slot's lane to, as heads,
    /// the one it feeds now first. Empty for a lane on no switch, and while the
    /// switch does not answer, is not calibrated or has an outlet on no head.
    [[nodiscard]] std::vector<int> load_heads_for_slot(int slot) const override;
    /// Loads @p slot, moving its lane to @p head's extruder first where it feeds another
    /// (`AFC_BRIDGEBOX_SWITCH_ASSIGN ... UNLOAD=1`). The load goes out once AFC shows the lane
    /// on that extruder.
    AmsError load_into_head(int slot, int head) override;

    // IRfidScan: AFC_RFID_SCAN, for every lane `AFC_RFID_scan` lists.
    /// nullopt for a lane AFC lists no reader for; else whether AFC says it reads now.
    [[nodiscard]] std::optional<bool> rfid_scan_ready(int slot) const override;
    /// `AFC_RFID_SCAN LANE=<lane>`; refused for a lane with no reader.
    AmsError scan_rfid_tag(int slot) override;

    // ITipForming: [AFC_form_tip] (ams_backend_afc_tip_forming.cpp).
    [[nodiscard]] std::string tip_forming_unavailable_reason() const override;
    [[nodiscard]] bool tip_forming_cutter_on() const override;
    [[nodiscard]] bool tip_forming_enabled() const override;
    [[nodiscard]] helix::tip::TipFormValues tip_forming_values() const override;
    [[nodiscard]] bool tip_forming_enabled_in_config() const override;
    void refresh_tip_forming(std::function<void()> done) override;
    /// Klipper reads ready: its config may have changed, and whatever the screen
    /// switched at runtime is gone with a restart.
    void on_klippy_ready() override;
    [[nodiscard]] std::string tip_forming_system_name() const override;
    [[nodiscard]] std::string tip_forming_config_file() const override;
    void apply_tip_forming(const helix::tip::TipFormValues& v, Done done) override;
    void set_tip_forming_enabled(bool on, Done done) override;
    void run_tip_forming_step(Step step, int slot_index, Done done) override;
    void save_tip_forming(const helix::tip::TipFormValues& v, bool turn_on, Done done) override;

    /// Only a machine with an AFC Toolchanger unit has AFC_UNSELECT_TOOL.
    [[nodiscard]] bool supports_tool_park() const override;
    AmsError park_active_tool() override final {
        return run_park_active_tool(supports_tool_park());
    }

    /// Both pointers must outlive the backend.
    AmsBackendAfc(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendAfc() override;

  protected:
    /// Ends an in-flight lane reset's console watch while the client still exists.
    void on_stopping() override;

    /// Which commands AFC has, from a printer.gcode.help reply. True when it carried a table.
    bool apply_gcode_help_response(const nlohmann::json& response);

  public:
    /// Whether AFC owns the filament sensor @p bare_name: a lane's, buffer's or hub's, the
    /// extruder's, AFC's quiet_mode switch, an HTLF's home pin, or the stock switch a CANVAS
    /// replaces. See AmsBackend::sensor_belongs_to_backend (#1054).
    static bool owns_filament_sensor(const std::string& bare_name,
                                     const helix::PrinterDiscovery& discovery);

    /// What marks a lowercased sensor name as AFC hardware's. See
    /// AmsBackend::sensor_name_names_filament_system.
    static constexpr const char* kSensorNameKeywords[] = {"afc", "turtle"};

    /// What query_afc_configfile_topology() keeps from configfile.settings.
    struct ConfigfileTopology {
        /// settings was present and an object; only then does a missing
        /// extruder_name mean the config lacks one.
        bool answered = false;
        /// Lowercased AFC_extruder suffix -> Klipper extruder name.
        std::unordered_map<std::string, std::string> extruder_names;
        /// Lowercased AFC_OpenAMS unit name -> lowercased `oams` option, the
        /// [AFC_OAMS] controller (and temperature sensor) name.
        std::unordered_map<std::string, std::string> oams_names;
        /// Lowercased AFC_extruder suffix -> whether that section wires a
        /// physical tool_start/tool_end pin.
        std::unordered_map<std::string, bool> extruder_sensor_fitted;
        /// Lowercased suffixes with `toolchanger_unit`: the only heads AFC_SELECT_TOOL can mount.
        std::set<std::string> toolchanger_extruders;
        /// Each lane's configured long move speed, by lowercased lane name.
        std::vector<afc::LongMoveSpeed> long_move_speeds;
        /// [AFC_form_tip] as Klipper read it; unset when the config has no section.
        std::optional<helix::tip::TipFormValues> tip_form;
        /// [AFC] form_tip_cmd; empty when the config leaves it out.
        std::string form_tip_cmd;
        /// [AFC] tool_cut and form_tip as Klipper read them; unset when not reported.
        std::optional<bool> tool_cut;
        std::optional<bool> form_tip;
        /// _AFC_GLOBAL_VARS has variable_disable_skew_correction: its macros can switch
        /// skew correction off around their moves.
        bool disables_skew = false;
#if HELIX_HAS_AMS_STATISTICS
        /// [AFC] tool_cut_threshold; unset when not reported.
        std::optional<int64_t> tool_cut_threshold;
#endif
    };

    /// Whether one of the extruders a unit feeds has a sensor. An extruder @p fitted does not know
    /// takes what every section agrees on, and true where they disagree.
    static bool unit_toolhead_sensor_fitted(const std::vector<std::string>& unit_extruders,
                                            const std::unordered_map<std::string, bool>& fitted);

    /// Runs on the WebSocket thread, so the whole config never crosses to the UI thread.
    static ConfigfileTopology parse_configfile_topology(const nlohmann::json& response);

    /// What to subscribe to: each AFC object with the fields its parser reads. A field missing here
    /// updates only at startup.
    [[nodiscard]] static nlohmann::json
    required_status_objects(const std::vector<std::string>& afc_objects);

    /// The same for every AFC object the printer lists; empty without one.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    [[nodiscard]] AmsType get_type() const override;
    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // AFC firmware publishes a bypass sensor whether or not one is wired.
        t.bypass_is_virtual = true;
        // SET_MAP trades the two lanes' tools.
        t.remap_swaps_lanes = true;
        // A command goes to AFC as given, with no step put before it (#1229).
        t.allows_implicit_chaining = false;
        // From each lane's own tool_loaded. current_slot goes null in the middle of a change
        // (#1194).
        t.has_per_slot_loaded_authority = true;
        // load_filament() sends `CHANGE_TOOL LANE={n}`, which unloads the seated
        // lane and swaps heads itself; change_tool() on a toolchanger only mounts.
        t.load_swaps_seated_lane = true;
        // AFC refuses LANE_UNLOAD outright while printing, so the affordance must
        // grey out with the rest — see AmsBackend for why this is not the default.
        t.cold_lane_ops_refused_during_print = true;
        // AFC heats the extruder itself from default_material_temps.
        t.supports_auto_heat_on_load = true;
        // TOOL_UNLOAD heats the extruder itself.
        t.supports_auto_heat_on_unload = true;
        // classify_error() + current_error() raise the runout, while a job runs too.
        t.raises_runout_fault = true;
        t.raises_runout_fault_during_job = true;
        t.lane_noun = helix::ui::LaneNoun::Lane;
        // SET_SPOOL_ID on the lane loaded to the toolhead calls its own
        // set_active_spool (AFC_spool.py#cmd_SET_SPOOL_ID).
        t.sets_active_spool_on_link = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = kTraits;
        // Only OpenAMS and ACE units carry a temperature/humidity sensor.
        t.has_environment_sensors = has_unit_environment_;
        t.carriage_can_be_empty = carriage_can_be_empty_;
        return t;
    }

    /// AFC keeps reporting ERROR until its messages are cleared (#497).
    AmsError clear_message_queue();
    [[nodiscard]] bool manages_active_spool() const override {
        return true;
    }

    /// AFC is v1.2.0 or later, seen from fields it added together, because no version it reports
    /// can be trusted. Only on a whole lane object: in a later frame an absent key means unchanged.
    [[nodiscard]] static bool status_has_modern_fields(const nlohmann::json& lane_status);

    [[nodiscard]] PathTopology get_topology() const override;
    [[nodiscard]] PathTopology get_unit_topology(int unit_index) const override;
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;
    [[nodiscard]] bool slot_has_prep_sensor(int slot_index) const override;
    [[nodiscard]] bool slot_has_load_sensor(int slot_index) const override;
    // IInsertSignals: every AFC lane senses a spool, at its prep switch or, on a unit without
    // prep switches, at its load switch; AFC has no tag reader.
    [[nodiscard]] helix::InsertIdentity slot_insert_identity(int slot_index) const override;
    [[nodiscard]] std::optional<bool> slot_insert_presence(int slot_index) const override;
    /// An ACE unit's lanes have no load switch of their own: AFC's `load` reads the lane staged
    /// at the hub, its filament parked just before it.
    [[nodiscard]] bool load_sensor_at_hub(int slot_index) const override;

    /// From the extruder that names this lane as loaded: a reading no lane owns is no lane's.
    [[nodiscard]] bool slot_has_filament_at_toolhead(int slot_index) const override;

    /// One head per AFC extruder, in Klipper extruder order.
    [[nodiscard]] int filament_head_count() const override;
    /// The head of the extruder @p slot's lane feeds; head 0 on a one-extruder
    /// machine; nullopt for a lane naming no known extruder on several.
    [[nodiscard]] std::optional<int> head_for_slot(int slot) const override;
    /// The lane seated in @p head, else the only lane that feeds it; nullopt
    /// when several lanes feed it and none is seated, a choice made per lane.
    [[nodiscard]] std::optional<int> head_source_slot(int head,
                                                      const AmsSystemInfo& info) const override;
    /// From the head's own AFC_extruder: a lane seated in it, or its sensor. nullopt when it has
    /// reported neither and has no sensor.
    [[nodiscard]] std::optional<bool> head_has_filament(int head) const override;

    /// A toolhead sensor reads filament and no lane claims it. toolhead_is_free_unlocked() names
    /// the signals.
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;

    /// Only klipper-toolchanger's own `status: error`: a lane fault leaves the docked heads where
    /// they are.
    [[nodiscard]] bool fault_concerns_carriage() const override;

    /// The fault while AFC's error_state is set. The `!!` line comes before AFC pauses, so
    /// classify_error() alone would miss it (#1171).
    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// AFC names the lane first in its lane faults, so a failed load can still offer to eject it.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    current_error_with_cause(const std::string& cause) const override;

    /// A toolhead jam, a blocked hub, or any pausing `!!` while AFC is in error. nullopt leaves the
    /// line to the generic classifier.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// The step bar's phases, and the phase a `//` line of AFC's lights.
    [[nodiscard]] std::vector<ToolchangePhase>
    toolchange_phase_template(StepOperationType op) const override;
    [[nodiscard]] std::optional<std::string>
    match_narration_phase(const std::string& narration) const override;

    /// The lines AFC prints without `//`, matched by anchored shape. FILAMENT_BACKEND_AFC.md §
    /// "Channel 1".
    [[nodiscard]] std::optional<std::string>
    match_bare_narration_phase(const std::string& line) const override;
    /// The phase "Unloading laneN" lights: the first step TOOL_UNLOAD runs after
    /// naming the lane (the toolhead cut, else tip forming, else the retract).
    [[nodiscard]] std::string unload_first_phase() const;

    /// CHANGE_TOOL names the incoming lane (next_lane) before it unloads, so an
    /// unload without one is a TOOL_UNLOAD of its own, not half a swap.
    [[nodiscard]] std::optional<StepOperationType> firmware_step_operation() const override;
    /// The temperature AFC's heat-wait line names, in decidegrees.
    [[nodiscard]] std::optional<int>
    narrated_heat_target_deci(const std::string& line) const override;

    /// A line naming AFC or a lane that matched no phase, minus those that have none by design.
    [[nodiscard]] bool is_narration_drift_candidate(const std::string& line) const override;

  protected:
    /// CHANGE_TOOL, TOOL_UNLOAD, T<n>, AFC_SELECT_TOOL and AFC_UNSELECT_TOOL are all scripts AFC
    /// reports its own phases of.
    [[nodiscard]] AmsError plan_job_locked(const helix::JobRequest& want,
                                           helix::JobPlan& plan) const override;
    void on_job_ended_locked(helix::JobKind kind, const helix::JobPlan& plan,
                             helix::JobOutcome outcome) override;
    [[nodiscard]] std::chrono::seconds action_budget(AmsAction action) const override;
    void expire_action_locked() override;
    /// Also drops the ejects still waiting. RESET_FAILURE goes out only for what AFC is doing.
    AmsError do_cancel() override;
    [[nodiscard]] AmsSystemInfo system_info_locked() const override;

    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;

    /// An ACE unit's dryer, from its first `ace_dryer` on, or a Bambu AMS's, once it has published
    /// a heater with a drying limit. No other AFC unit has one.
    [[nodiscard]] std::optional<DryerInfo> dryer_locked(int unit) const override;
    [[nodiscard]] AmsError dryer_start_gcode_locked(const helix::DryingRequest& request,
                                                    std::string& gcode) const override;
    [[nodiscard]] AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const override;

  public:
    AmsError clear_fault(int slot_index) override;
    /// AFC_LANE_RESET retracts from the bowden to the hub. The .cpp says why each condition is
    /// there.
    [[nodiscard]] bool can_recover_lane_position(int slot_index) const override;

    /// LANE_MOVE LANE=<lane> DISTANCE=<mm>. AFC refuses it while printing but not
    /// while paused, so it works a strand out of the hub during a paused print.
    AmsError move_lane(int slot_index, float distance_mm,
                       std::function<void(bool moved)> on_done = nullptr) override;
    /// A lane of a unit type whose drive jogs and whose lane has a load sensor.
    [[nodiscard]] bool lane_hand_feedable(int slot_index) const override;
    /// The lane's `dist_hub`, when AFC published a positive one.
    [[nodiscard]] std::optional<float> lane_hub_distance_mm(int slot_index) const override;
    /// AFC_hub's hub_clear_move_dis default (AFC_hub.py), which AFC's status does
    /// not publish, plus a margin.
    [[nodiscard]] float jog_travel_limit_mm(int slot_index) const override;
    /// The lane AFC.current_load names, with AFC idle and the lane not in Error.
    [[nodiscard]] bool load_completed(int slot_index) const override;
    static constexpr float kHubClearMoveMm = 65.0f;
    static constexpr float kJogTravelMarginMm = 15.0f;
    /// The AFC_hub sensor of the hub the lane's `hub` field names; nullopt for a
    /// direct lane or a hub AFC publishes no state for.
    [[nodiscard]] std::optional<bool> hub_holds_filament(int slot_index) const override;
    /// The verdict comes from the console, because AFC answers OK either way. A reset that worked
    /// on the lane AFC names ends with clear_fault(): AFC leaves its error set (#2049).
    AmsError recover_lane_position(int slot_index) override;
    /// The lane shows an error, or AFC is in error and names it. False while a lane reset runs. The
    /// clear itself is for the whole system.
    [[nodiscard]] bool has_clearable_fault(int slot_index) const override;
    /// AFC names this lane as active. The hub sensor is shared, so it alone cannot say whose
    /// filament it reads.
    [[nodiscard]] bool lane_recovery_is_attributed() const override;

    /// "Clear Spool".
    void clear_slot_override(int slot_index) override;

    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        return true;
    }

    [[nodiscard]] std::string link_spool_refusal() const override;

    void persist_slot_weight(int slot_index, float remaining_weight_g,
                             float total_weight_g) override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    /// can_set_tool_mapping() for a caller that holds mutex_.
    [[nodiscard]] AmsError can_set_tool_mapping_locked(int tool_number, int slot_index) const;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    [[nodiscard]] bool is_bypass_active() const override;
    [[nodiscard]] AmsError can_load_lane(int slot_index) const override;

    /// None where the firmware maps tools per print itself and refuses SET_MAP:
    /// a pick sent there only raises an error before the firmware asks anyway.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return firmware_maps_tools_per_print_.load(std::memory_order_relaxed)
                   ? RemapStrategy::None
                   : RemapStrategy::Native;
    }

    [[nodiscard]] bool firmware_picks_lanes_at_print() const override {
        return firmware_maps_tools_per_print_.load(std::memory_order_relaxed);
    }

    /// On a toolchanger, AFC_SELECT_TOOL for the head @p tool's lane feeds: T<n> there swaps
    /// filament.
    [[nodiscard]] std::string head_select_gcode(int tool) const override;
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }

    /// remember_spool on every lane. With one lane off, our own setting still governs that lane.
    [[nodiscard]] bool printer_retains_spool_info() const override;

    /// Every lane reports remember_spool, so AFC's setting decides.
    [[nodiscard]] bool firmware_owns_spool_retention() const override;

    /// AFC_SET_REMEMBER_SPOOL on every lane.
    AmsError set_firmware_spool_retention(bool keep) override;

    /// [AFC] auto_home from AFC.cfg — true only once afc_config_ has landed
    /// (see AmsBackend::delegates_homing_to_printer()).
    [[nodiscard]] bool delegates_homing_to_printer() const override {
        return afc_config_ && afc_config_->is_loaded() &&
               afc_config_->parser().get_bool("AFC", "auto_home", false);
    }

    /// The user's setting, written by the "Unload at end" action: whether AFC unloads after a print
    /// depends on their own macros.
    [[nodiscard]] bool auto_unloads_after_print() const override;

    /// Always on, and set per lane with SET_RUNOUT. Takes no lock.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /// One directed edge per lane that names a runout lane. Takes mutex_.
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;

    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// AFC reports each lane's `map` back, which confirms a restore (#1270).
    [[nodiscard]] bool reports_firmware_tool_mapping() const override {
        return true;
    }

    [[nodiscard]] uint64_t firmware_tool_mapping_generation() const override;

    /// From discovery, before start(). query_lane_data() adds to them.
    void set_discovered_lanes(const std::vector<std::string>& lane_names,
                              const std::vector<std::string>& hub_names);

    void set_discovered_sensors(const std::vector<std::string>& sensor_names);

    /// Lanes, hubs and filament sensors from discovery.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;

    /// AFC may have read a changed config: the next complete unit list numbers the slots anew.
    void on_klipper_restarted() override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;

    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

  protected:
    /// `SET_RUNOUT`. The base has checked the slots. The edge is stored only once the command went
    /// out.
    AmsError apply_endless_spool_backup(int slot_index, int backup_slot) override;

#if HELIX_HAS_TOOL_MAP_EDITOR
    /// SET_MAP lane by lane in order. A swap never moves a lane already settled.
    AmsError apply_tool_mapping_batch(const std::vector<int>& target) override;
#endif // HELIX_HAS_TOOL_MAP_EDITOR

    /// Lane sensor record for @p lane_name, creating it on first write.
    AfcLaneSensors& lane_sensors_for(const std::string& lane_name);
    /// Lane sensor record for @p lane_name, default-empty when none was ever
    /// parsed; reads must not create entries.
    const AfcLaneSensors& lane_sensors_for(const std::string& lane_name) const;

    friend class AfcTestAccess;

    void on_started() override;
    [[nodiscard]] const SlotInfo* slot_info_locked(int slot_index) const override {
        const auto* entry = slots_.get(slot_index);
        return entry ? &entry->info : nullptr;
    }
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS AFC]";
    }
    SlotInfo* cached_slot_locked(int slot_index) override;
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;
    /// The lane's AFC config name (`lane1`), which a tag reader names it by.
    [[nodiscard]] std::string tag_lane_name(int slot_index) const override;
    /// The lane name, which AFC's status names as `current_load`.
    [[nodiscard]] std::string loaded_lane_key(int slot, int /*tool*/) const override {
        return tag_lane_name(slot);
    }

  private:
    /// AFC's `spoolman` status: a URL, or false or null without one. Unset until a frame states it.
    std::optional<bool> afc_spoolman_configured_;
    [[nodiscard]] std::string link_spool_refusal_locked() const;

    // What AFC cannot hold: color name, Spoolman's filament and vendor ids, and brand and name
    // where it has no command for them. By registry position, as lane_id() is; never by a SlotInfo
    // field (#1644).

    /// Applies the AFC object. @p deferred_error_event is an error to emit once mutex_ is free. @p
    /// current_slot_set_by_afc_state: AFC spoke about the slot either way. @p afc_stated_unloaded:
    /// it said the toolhead is empty.
    void apply_afc_state(const afc::StateDelta& afc, std::string& deferred_error_event,
                         bool& current_slot_set_by_afc_state, bool& afc_stated_unloaded);

    /// An engaged bypass is slot -2, with filament_loaded from the toolhead sensor where there is
    /// one. Runs after every writer that takes those two from the lanes. mutex_ held.
    void apply_bypass_to_system_info();
    /// True once configfile shows an AFC_extruder with a toolhead sensor wired.
    [[nodiscard]] bool toolhead_sensor_known_fitted() const;

    /// Puts AFC's state string on the status line and returns the action it stands for.
    AmsAction apply_state_string(const std::string& raw);

    /// The end of a frame: AFC's action, the slot it works toward, and whether an Idle inside a
    /// tool change is held. @p stated is the action this frame named; @p detail_before the status
    /// line ahead of it.
    void report_afc_state_locked(std::optional<AmsAction> stated, const std::string& detail_before);

    [[nodiscard]] AmsError plan_load_locked(const helix::JobRequest& want,
                                            helix::JobPlan& plan) const;
    AmsError send_job(const helix::JobPlan& plan, helix::SharedCallback<void()> ran,
                      helix::SharedCallback<void(const MoonrakerError&)> failed,
                      helix::SharedCallback<void(const MoonrakerError&)> not_sent,
                      helix::SharedCallback<bool()> still_wanted) override;
    /// Asks Klipper which extruder the filament switch has @p lane on. @p moved runs when that is
    /// @p head's, @p not_moved on any other answer or none, and when a print that was @p paused no
    /// longer is. Both on the main thread.
    void confirm_lane_feeds(const std::string& lane, int head, bool paused,
                            helix::SharedCallback<void()> moved,
                            helix::SharedCallback<void(const MoonrakerError&)> not_moved);
    [[nodiscard]] AmsError plan_tool_change_locked(int tool_number, helix::JobPlan& plan) const;
    /// @p plan is done with the nozzle of the head @p slot_index feeds.
    void cool_lane_nozzle_locked(int slot_index, helix::JobPlan& plan) const;
    [[nodiscard]] AmsError plan_bypass_locked(bool on, helix::JobPlan& plan) const;
    /// The edit makes AFC read the spool from Spoolman.
    [[nodiscard]] static bool edit_fetches_spool(const SlotInfo& before, const SlotInfo& edited);
    /// @p ace_command or @p bambu_command, whichever drives @p unit's dryer, naming the unit.
    [[nodiscard]] AmsError unit_dryer_gcode_locked(int unit, const char* ace_command,
                                                   const char* bambu_command,
                                                   std::string& gcode) const;
    /// Every lane's RFID tag into tag_readings_, which goes by slot and so follows a reorder.
    void refresh_tag_readings_locked();

    /// AFC's state string as last reported.
    std::string last_raw_state_;

    // AFC reports Idle between the steps of one CHANGE_TOOL, so an Idle keeps the change's action
    // while next_lane is set. FILAMENT_BACKEND_AFC.md § "Tool change hold".

    /// A CHANGE_TOOL this backend saw begin is in progress.
    bool toolchange_in_progress_{false};
    /// AFC.next_lane as last reported; empty while unset.
    std::string next_lane_;
    /// Since when an Idle is held; unset while none is.
    std::optional<std::chrono::steady_clock::time_point> toolchange_hold_since_;

    helix::EngineDryer dryer_{*this};

    /// For asking again: the subscription's first response brings the state at startup.
    void query_initial_state();

    /// A roster refresh's query answered: run the one asked for meanwhile, if any.
    void finish_roster_refresh();

    /// The lane_data namespace: AFC's color, material and spool per lane.
    void query_lane_data();

    /// What only the printer's config carries, from one query of configfile.settings, such as each
    /// AFC_extruder's Klipper name.
    /// @param on_done runs on the main thread once the answer is applied, or failed.
    void query_afc_configfile_topology(std::function<void()> on_done = nullptr);

    /// Klipper's name for an AFC_extruder section, which may be called anything. The section's own
    /// name until configfile answers. The one place that translates. mutex_ held.
    [[nodiscard]] std::string klipper_extruder_name_unlocked(const std::string& section_name) const;

    /// The hub a bowden slider addresses: tool @p tool_index's unit's hub, or for -1 (the
    /// single slider) the first hub. Empty when there is none. mutex_ held.
    [[nodiscard]] std::string bowden_hub_unlocked(int tool_index) const;
    /// What @p hub last stated as its afc_bowden_length; nullopt before it has. mutex_ held.
    [[nodiscard]] std::optional<float> hub_bowden_length_unlocked(const std::string& hub) const;

    /// The section name for a tool index, "" when unknown. AFC's commands for an extruder go by it.
    /// mutex_ held.
    [[nodiscard]] std::string afc_extruder_section_for_tool_unlocked(int tool_index) const;

    /// The tool index of a section, -1 when its name gives none. mutex_ held.
    [[nodiscard]] int tool_index_for_extruder_unlocked(const std::string& ext_name) const;

    /// get_tool_mapping() for a caller already holding mutex_.
    [[nodiscard]] std::vector<int> tool_mapping_unlocked() const;

    /// The lowest tool whose lane feeds a section, or -1: what a mounted head with no seated lane
    /// stands for. mutex_ held.
    [[nodiscard]] int lowest_tool_on_extruder_unlocked(const std::string& ext_name) const;

    /// A record keyed by lane name goes to that lane, one keyed T(n) through AFC's own tool
    /// mapping, waiting until there is one. mutex_ held.
    void apply_lane_data(const std::vector<afc::LaneDataRecord>& records);

    void detect_afc_version();

    /// True when a version was found. The caller warns and asks for lane_data.
    bool apply_afc_version_response(const nlohmann::json& response);

    /// Commands AFC adds in Python are in no object list, so printer.gcode.help says which exist.
    void detect_afc_commands();

    /// The unscoped query check_afc_feature_level() needs. @p lane_object is a full name,
    /// "AFC_stepper lane1".
    void probe_feature_level(const std::string& lane_object);

    /// Once, and only on a complete lane object, never on a status frame.
    void check_afc_feature_level(const nlohmann::json& lane_status);

    /// True when lane_data was found.
    bool apply_lane_data_response(const nlohmann::json& response);

    /// One lane object, onto its slot. mutex_ held.
    void apply_lane_status(int slot_index, const std::string& lane_name,
                           const afc::LaneStatusDelta& data);

    /// Record one AFC_hub object's sensor and bowden length, and mirror the
    /// sensor onto the unit that owns the hub. @pre mutex_ held.
    void apply_hub(const std::string& hub_name, const afc::HubDelta& data);

    /// Adds a frame to the buffer's record and lays it on the units. mutex_ held.
    void apply_buffer(const std::string& buffer_name, const afc::BufferDelta& data);

    /// Buffer health onto the units their lanes are in. A buffer with no unit yet waits for the
    /// next call. mutex_ held.
    void apply_buffer_health_to_units();

    /// Record the OpenAMS sensor readings a frame carried and re-attach them to
    /// their units. Returns true when there was one. @pre mutex_ held.
    bool apply_oams_environment(const std::vector<afc::OamsEnvironmentReading>& readings);

    /// Lay oams_env_, and an ACE's or a Bambu AMS's climate and model, on their units;
    /// reorganize_slots() rebuilds them. mutex_ held.
    void apply_unit_environment();

    /// True when AFC publishes a `Toolchanger` unit: its heads are mounted by
    /// AFC_SELECT_TOOL, not by T{n}. @pre mutex_ held.
    [[nodiscard]] bool has_toolchanger_unit_locked() const;
    /// WRONG_STATE when AFC would refuse a lane load (bypass mode on), else
    /// success. @pre mutex_ held.
    [[nodiscard]] AmsError lane_load_refusal_locked() const;
    /// Bypass on and the toolhead sensor of a single-extruder machine reading
    /// filament. @pre mutex_ held.
    [[nodiscard]] bool bypass_strand_at_toolhead_locked() const;
    /// Recompute carriage_can_be_empty_ from the units and the mount state. Caller holds mutex_.
    void refresh_carriage_can_be_empty_locked();

    /// False only when configfile answered and no section for @p klipper_name has
    /// `toolchanger_unit`: AFC_SELECT_TOOL there logs an error, answers OK and moves nothing.
    /// mutex_ held.
    [[nodiscard]] bool head_is_mountable_locked(const std::string& klipper_name) const;

    /// AFC has registered T@p tool_number: one for every tool in every lane's map, so lane4 may run
    /// T7. Until it says which, any tool below the lane count or in a lane's map. mutex_ held.
    [[nodiscard]] bool tool_registered_locked(int tool_number) const;

    /// The lane whose map lists T@p tool_number, or -1. @pre mutex_ held.
    [[nodiscard]] int lane_carrying_tool_locked(int tool_number) const;

    /// Commit a configfile.settings answer (UI thread, takes mutex_).
    void apply_configfile_topology(ConfigfileTopology topo);

    /// A toolhead's sensors, its tool state, and its lane where it is the active one. @p
    /// swap_in_flight: a tool change is running, so no lane is taken from it.
    void apply_extruder_object(const std::string& ext_name, bool swap_in_flight,
                               const afc::ExtruderObjectDelta& data);

    /// A unit's lists and topology; reorganizes once every unit has lanes.
    void apply_unit_object(AfcUnitInfo& unit_info, const afc::UnitObjectDelta& data);

    /// From the unit's lists, its lanes' hubs and the extruder count.
    void refresh_unit_topology(AfcUnitInfo& unit_info);

    /// AFC re-sends no unit when a lane's hub or the extruder count changes.
    void refresh_all_unit_topologies();

    /// Whether a unit object already applied lists this lane.
    [[nodiscard]] bool lane_in_applied_unit(const std::string& lane_name) const;

    /// rebuild_unit_map_from_klipper() once every known unit has lanes.
    void rebuild_unit_map_when_complete();

    /// Query every AFC object again once the frame in hand is done: a unit that joins at
    /// runtime (a pooled spare BridgeBox claims for a unit plugged in) may have sent its object
    /// before AFC.units named it, and its lanes' state before they had slots, and Moonraker
    /// resends neither. One query covers a claim's several frames.
    void schedule_roster_refresh_locked(const char* reason);

    void rebuild_unit_map_from_klipper();

    /// One slot per lane.
    void initialize_slots(const std::vector<std::string>& lane_names);

    /// Slot and loaded state from the carriage, the one authority on a machine that has one. Runs
    /// last in every frame and unconditionally: a guard would keep a parked head's lane elected
    /// (#1229). mutex_ held.
    /// @p afc_stated_unloaded: AFC said in this frame that the toolhead is empty.
    void apply_mount_state(bool extruder_set_active_slot, bool afc_stated_unloaded);

    /// Units with their lanes, in slot order.
    using UnitLanes = std::vector<std::pair<std::string, std::vector<std::string>>>;

    /// Rebuilds the units from unit_lane_map_. The slots keep their contents, and once
    /// lane_order_ is set their numbers: a unit missing from the map is marked absent, a new one
    /// goes after the others. mutex_ held.
    void reorganize_slots();

    /// Fit @p present into @p order without moving a lane that is in it. False when a lane would
    /// have to move: it changed units, or a unit other than the last gained one.
    [[nodiscard]] static bool extend_lane_order(UnitLanes& order, const UnitLanes& present);

    /// The unit left: its lanes read empty and carry no tool, and what only its objects report is
    /// gone. What the user saved for them stays. mutex_ held.
    void clear_departed_unit_locked(const std::string& unit_name,
                                    const std::vector<std::string>& lanes);

    /// AFC lists @p lane_name in no unit: its unit left, or is being taken apart. AFC wipes such
    /// a lane, which is no eject and says nothing about its spool. mutex_ held.
    [[nodiscard]] bool lane_released_locked(const std::string& lane_name) const;

    /// Tell the record store which lane is which slot. mutex_ held.
    void name_record_lanes_locked();
    /// Records belong to a lane's name: its slot depends on the units present.
    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) override;
    void on_lane_records_read_locked() override;
    [[nodiscard]] int bypass_lane_index_locked() const override;

    /// Another lane has slot @p slot_index now: file that lane's readings there in place of the
    /// last one's. The caller has the records read again. mutex_ held.
    void refile_slot_locked(int slot_index);

    /// The one place slots change order: every slot index system_info_ holds follows its lane.
    /// mutex_ held.
    void reorder_slots_by_name_unlocked(const UnitLanes& unit_lanes);

    /// Each unit's has_toolhead_sensor, from its extruders. True when one changed. mutex_ held.
    bool refresh_unit_toolhead_sensors_unlocked();

    /// How far the filament is, from the current lane's sensors, the hubs and its head. mutex_
    /// held.
    [[nodiscard]] PathSegment compute_filament_segment_unlocked() const;

    /// The sensors of the head @p lane_name runs through: the one its extruder names, else the one
    /// on the carriage, else a machine's only one. nullptr when none of those answers. Every
    /// decision about one head goes through here. mutex_ held.
    [[nodiscard]] const AfcExtruderSensors*
    extruder_sensors_for_lane_unlocked(const std::string& lane_name) const;

    /// Whether a lane naming @p lane_extruder feeds AFC_extruder @p section: the
    /// one lane-to-extruder match the heads and the toolhead sensors share.
    [[nodiscard]] bool names_extruder_unlocked(const std::string& lane_extruder,
                                               const std::string& section) const;
    /// Rebuilds heads_ from extruder_names_ and their Klipper names. Called
    /// wherever either changes. Caller holds mutex_.
    void refresh_heads_unlocked();
    /// The head @p slot's lane feeds; 0 on a one-head machine. Caller holds mutex_.
    [[nodiscard]] std::optional<int> head_of_slot_unlocked(int slot) const;
    /// The head @p lane feeds, by its extruder; 0 on a one-head machine. Caller holds mutex_.
    [[nodiscard]] std::optional<int> head_of_lane_unlocked(const SlotInfo* lane) const;
    /// The one lane in @p info feeding @p head, or nullopt for none or several.
    /// Caller holds mutex_.
    [[nodiscard]] std::optional<int> only_lane_of_head_unlocked(int head,
                                                                const AmsSystemInfo& info) const;

    /// A hub has read filament of no loaded lane for long enough. AFC refuses every load until it
    /// is clear. mutex_ held.
    [[nodiscard]] bool hub_holds_unowned_strand_locked() const;
    /// The hub AFC would refuse a load through ("Hub not clear"): it reads filament and no seated
    /// lane accounts for it. Empty while AFC is busy. mutex_ held.
    [[nodiscard]] std::string stranded_hub_locked() const;
    /// Start or end the hold on stranded_hub_locked(); true when a republish is due once the
    /// hold elapses. Must be called with mutex_ held.
    bool track_hub_strand_locked();
    /// Republish state once the hub strand hold elapses. Main thread or any: marshals itself.
    void arm_hub_strand_timer();
    /// Watch the print lifecycle so a strand a print held back is weighed when it ends. Main
    /// thread; a no-op without an API or LVGL.
    void watch_print_lifecycle();
    /// The print lifecycle moved: start the hub strand hold if a strand now counts, and
    /// fetch the statistics when a print ends.
    void on_print_lifecycle_changed();
    /// The toolhead sensor reads filament no lane owns (toolhead_filament_unaccounted()), under
    /// the same idle conditions as the hub's. Must be called with mutex_ held.
    [[nodiscard]] bool toolhead_holds_unowned_strand_locked() const;
    /// AFC idle with no error, no eject queued and no bypass engaged: a strand a sensor reads
    /// is not passing through. Must be called with mutex_ held.
    [[nodiscard]] bool idle_for_strand_fault_locked() const;
    /// Any toolhead sensor reads filament. Must be called with mutex_ held.
    [[nodiscard]] bool toolhead_sensor_reads_locked() const;
    /// toolhead_filament_unaccounted() with mutex_ already held.
    [[nodiscard]] bool toolhead_filament_unaccounted_locked() const;

    /// From the hubs the unit lists, else a hub named after it; unchanged with neither. mutex_
    /// held.
    void apply_unit_hub_sensor_locked(AmsUnit& unit) const;

    /// The units' topology, MIXED where they differ, HUB without any. mutex_ held.
    [[nodiscard]] PathTopology compute_topology_unlocked() const;

    /// From the toolhead sensors, AFC.current and each lane's tool_loaded. Not filament_loaded,
    /// which a carriage can set too. mutex_ held.
    [[nodiscard]] bool toolhead_is_free_unlocked() const;

    /// active_load_lane_ names a lane that exists. mutex_ held.
    [[nodiscard]] bool recovery_attribution_valid_unlocked() const;

    /// Unload only with a loaded toolhead, Eject only with an empty one and a lane. The caller
    /// holds mutex_.
    [[nodiscard]] std::vector<helix::RecoveryAction> build_recovery_actions() const override;

    /// build_recovery_actions() with @p lane as the selected lane. Caller holds mutex_.
    [[nodiscard]] std::vector<helix::RecoveryAction>
    recovery_actions_for_lane(const std::string& lane) const;

    /// AFC's "Hub not clear when trying to load", worded from the status: whose filament is in the
    /// hub, with the steps out. nullopt for any other text. mutex_ held.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    hub_blocked_event_locked(const std::string& detail) const;
    /// The slot whose filament is in the hub @p loading_lane needs: the one lane AFC places on the
    /// shared path, else the one the toolhead last let go of. -1 when unclear. mutex_ held.
    [[nodiscard]] int hub_lane_blocking_locked(const std::string& loading_lane) const;

    /// current_error()'s event with @p cause as its detail (when non-empty) and
    /// @p lane as the lane to eject. Caller holds mutex_.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    fault_event_locked(const std::string& cause, const std::string& lane) const;

    /// execute_gcode() with a toast for each answer. An empty @p success_msg shows none; @p
    /// on_success runs on the WebSocket thread.
    virtual AmsError execute_gcode_notify(const std::string& gcode, const std::string& success_msg,
                                          const std::string& error_prefix,
                                          helix::SharedCallback<void()> on_success = nullptr);

    helix::printer::SlotRegistry slots_;

    // From discovery, until initialize_slots() takes them.
    std::vector<std::string> discovered_lane_names_;

    // By unit name.
    std::unordered_map<std::string, std::vector<std::string>> unit_lane_map_;

    /// Set by the first complete list of units, and from
    /// then on a lane keeps its slot number for as long as this backend lives, because edits,
    /// waiting loads and open dialogs hold slot numbers. Unset, the numbers are provisional.
    std::optional<UnitLanes> lane_order_;
    /// The lane of each slot as first numbered with units present: what a saved record that
    /// carries only a number is about.
    std::vector<std::string> numbered_lanes_;

    // For display and logs only: AFC no longer writes it (its #451), so it is "unknown" or old.
    std::string afc_version_{"unknown"};

    /// Latch for the feature probe: it costs a query, so it runs exactly once.
    bool feature_level_checked_{false};

    /// AFC_TOOLHEAD_CALIBRATION is registered (from printer.gcode.help). Guarded by mutex_.
    bool has_toolhead_calibration_{false};
    /// AFC_SET_SPOOL_TEMP is registered: a lane's temperatures can be sent. Guarded by mutex_.
    bool has_spool_temp_command_{false};
    /// SET_FILAMENT_INFO is registered (AFC DEV): AFC holds a lane's vendor and
    /// filament name. Guarded by mutex_.
    bool has_filament_info_command_{false};
    /// SET_FILAMENT_ID is registered: AFC holds the Orca filament id a lane's slicer
    /// preset is matched by. Guarded by mutex_.
    bool has_filament_id_command_{false};

    /// "AFC_stepper " or "AFC_lane ", from the first frame with a lane.
    std::string lane_object_prefix_;

    // Per-lane hub routing: lane_name → hub name ("direct" for direct lanes)
    std::unordered_map<std::string, std::string> lane_hub_routing_;
    /// An input to unit topology changed after its unit object was applied;
    /// handle_status() re-derives every unit once the frame's units are in.
    bool unit_topology_stale_ = false;

    // Warned once each.
    std::set<std::string> multi_tool_warned_lanes_;

    // The tool AFC last named in current_map (#605). Kept, because a frame may carry `map` alone.
    // Counts only while `map` lists it.
    std::unordered_map<std::string, int> lane_current_tool_;

    /// A slot holds one tool, so a lane's others are only here.
    std::unordered_map<std::string, std::vector<int>> lane_map_tools_;

    // Records keyed by T number that came before any mapping (#832), applied again once a lane's
    // map lands. The query is not repeated.
    std::optional<std::vector<afc::LaneDataRecord>> pending_tool_lane_data_;

    // After the first frame that mapped lanes nothing waits: AFC moves tools between lanes, and an
    // old record would then paint the wrong lane for good.
    bool lane_data_parking_closed_ = false;

    // Lanes AFC itself mapped. A new slot has a made-up tool, and a T-keyed record that trusted it
    // could paint another lane's spool. By name, so a reorder is harmless.
    std::set<std::string> firmware_mapped_lanes_;

    // AFC's multiple_tool_mapping: SET_MAP then adds the tool and leaves the lane's others, so a
    // remap from here would seem to do nothing and is refused.
    bool afc_multiple_tool_mapping_{false};

    // toolchanger.status reads "error": the carriage itself has faulted.
    bool toolchanger_error_{false};

    /// The firmware picks each tool's lane at print time
    /// (toolchanger_addon::firmware_picks_lanes_at_print()), and its SET_MAP raises an error by
    /// design.
    std::atomic<bool> firmware_maps_tools_per_print_{false};

    // Warned once each.
    std::set<std::string> unknown_state_warned_;

    // Per-tool toolchanger state, keyed by AFC_extruder name (AFC v1.2.0 #768).
    std::unordered_map<std::string, AfcToolState> tool_states_;

    /// By lane name, so a reorder is harmless.
    std::unordered_map<std::string, AfcLaneSensors> lane_sensors_;
    std::unordered_map<std::string, bool> hub_sensors_; ///< Per-hub sensor state, keyed by hub name
    /// When the hub reading a strand no lane owns (stranded_hub_locked()) began, and the one-shot
    /// that republishes state once it has held kHubStrandHold.
    std::optional<std::chrono::steady_clock::time_point> hub_strand_since_;
    helix::ui::LvglTimerGuard hub_strand_timer_;
    /// AFC says nothing while a lane motor stages an inserted spool. One that takes longer than
    /// this has stopped.
    static constexpr std::chrono::milliseconds kPrepStagingWindow{20000};
    bool lanes_seen_ = false; ///< A status frame has been read with the lanes known
    helix::ui::LvglTimerGuard prep_staging_timer_;
    /// Arms the one-shot for the earliest staging window still open, if any. Caller holds
    /// mutex_.
    void arm_prep_staging_timer_locked();
    /// When @p lane_name stops staging the spool at its prep sensor: prep up, load down, no error.
    /// nullopt when it is not. mutex_ held.
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    prep_staging_ends_locked(const std::string& lane_name) const;
    /// Re-weighs the strand faults when a print stops holding the machine, which no AFC frame
    /// need follow. Main thread.
    ::ObserverGuard print_lifecycle_observer_;
    static constexpr std::chrono::milliseconds kHubStrandHold{2000};
    /// Each head's sensors and seated lane, by section name. The only record of them.
    std::unordered_map<std::string, AfcExtruderSensors> extruder_sensors_;

    /// AFC.current_lane, else current_load. Only for whose filament the shared hub sensor reads.
    std::string active_load_lane_;

    /// AFC.current_load: what the extruder grips. current_lane names the lane a change works on,
    /// whether or not it got there.
    std::string toolhead_lane_;
    /// The lane toolhead_lane_ named before it last changed: after a toolchange's
    /// unload, the lane whose filament went back through the hub.
    std::string previous_toolhead_lane_;

    /// AFC_CLEAR_MESSAGE sends left for this clear: one pops one message.
    int message_drain_budget_ = 0;

    /// Set under mutex_, sent by handle_status() after it.
    bool message_drain_pending_ = false;

    /// With an empty queue no frame carries `message` again, so only this ends the drain. Without
    /// it the next unrelated error would be popped.
    std::chrono::steady_clock::time_point message_drain_deadline_{};

    /// A guard against a fault that queues as fast as we clear; the drain ends on an empty queue.
    /// Queues of 4 have been seen, because nothing else in AFC pops them (#1186). An error raised
    /// within the deadline can be popped unseen.
    static constexpr int kMessageDrainMaxClears = 10;

    /// Sends one queued AFC_CLEAR_MESSAGE if the drain is armed and a message is
    /// still present. Must be called WITHOUT mutex_ held.
    void maybe_drain_message_queue();

    /// Lane whose AFC_LANE_RESET is in flight, and the notify_gcode_response
    /// handler watching its console; both empty when none. Guarded by mutex_.
    std::string lane_reset_in_flight_;
    std::string lane_reset_handler_;

    /// Lanes AFC still marks Error after clear_fault(): RESET_FAILURE leaves their status. One
    /// leaves the set with a new status or a new error. mutex_ guards it.
    std::set<std::string> acknowledged_lane_errors_;

    /// The SlotError a lane in AFC's `status: Error` shows. Caller holds mutex_.
    /// @p lane's error from AFC's latest message, with the lane sensor that message names.
    [[nodiscard]] SlotError lane_error_locked(const std::string& lane) const;
    /// Errored lanes whose error places no sensor read AFC's latest message again: the
    /// sentence can arrive in a later frame than the lane's Error status.
    void rederive_lane_sensors_locked();

    /// Acknowledges the errors @p lanes still show, once AFC accepted the
    /// RESET_FAILURE that cleared them. Main thread, mutex_ not held.
    void acknowledge_lane_errors(const std::vector<std::string>& lanes);

    /// Shows an acknowledged lane's error again: @p lane when it is one,
    /// otherwise every acknowledged lane. Caller holds mutex_.
    void rearm_acknowledged_lanes_locked(const std::string& lane);

    /// The lane an AFC message names by its first token ("lane3 Current lane
    /// not loaded ..."), or empty. Caller holds mutex_.
    [[nodiscard]] std::string lane_named_by_locked(const std::string& message) const;

    /// Ends an AFC_LANE_RESET: clears the fault when the console said it worked and AFC still names
    /// @p lane. Main thread, mutex_ not held.
    void finish_lane_reset(const std::string& lane, bool reported_success);

    /// "// <lane> reset to hub, ...". A failure quotes the lane instead.
    [[nodiscard]] static bool is_lane_reset_success_line(const std::string& line,
                                                         const std::string& lane);

    bool error_state_{false};       ///< AFC error state
    bool bypass_active_{false};     ///< Bypass mode active (external spool)
    bool afc_quiet_mode_{false};    ///< AFC quiet mode state
    bool afc_led_state_{false};     ///< AFC LED state
    std::string current_lane_name_; ///< Currently active lane name
    // What was last raised as an error, and what was last shown. An empty AFC message resets both.
    std::string last_error_msg_;
    std::string last_seen_message_;
    // The error the last session already showed, which AFC still reports. For the first message of
    // this session only, and never for a warning.
    std::string dedup_seed_;
    std::string last_message_type_;      ///< Type of last system message ("error", "warning", etc.)
    std::vector<std::string> hub_names_; ///< Discovered hub names
    std::vector<std::string> buffer_names_; ///< Discovered buffer names
    /// Each hub's afc_bowden_length, from its own status; a hub absent has not stated one.
    std::map<std::string, float> hub_bowden_lengths_;

    /// The T commands AFC registered (v1.2.0), to check the lanes' maps against.
    std::vector<std::string> afc_tool_cmds_;

    /// Warned once each.
    std::set<int> tool_cmd_missing_warned_;

    /// AFC keeps the lane's spool details across an eject.
    std::unordered_map<std::string, bool> lane_remember_spool_;

    /// Every lane has reported remember_spool. Caller holds mutex_.
    [[nodiscard]] bool every_lane_reports_remember_spool_locked() const;

    /// Drop every HelixScreen record of an ejected lane's spool, on a lane
    /// whose remember_spool is off. Caller holds mutex_.
    void forget_lane_spool_locked(int slot_index, const std::string& lane_name);

    /// Latest reading per OpenAMS sensor, keyed by lowercased sensor name.
    std::unordered_map<std::string, EnvironmentData> oams_env_;
    /// Lowercased AFC_OpenAMS unit name -> lowercased [AFC_OAMS] name, from configfile.
    std::unordered_map<std::string, std::string> unit_oams_names_;
    std::atomic<bool> has_unit_environment_{false};
    /// A toolchanger: an AFC_Toolchanger unit, or a carriage that reported. There a current tool of
    /// -1 means every head is docked; elsewhere it means no lane is loaded.
    std::atomic<bool> carriage_can_be_empty_{false};

    /// An ACE Pro unit's hardware state, keyed by the unit's display name
    /// ("ACE Ace_1", the AmsUnit::name rebuild_unit_map_from_klipper() gives it).
    struct AfcAceUnit {
        std::string name;       ///< AFC's unit name, the `UNIT=` of AFC_ACE_DRY
        bool has_dryer = false; ///< The object has published `ace_dryer`
        DryerInfo dryer;
        std::optional<EnvironmentData> environment;
        /// Each ACE slot's RFID tag, by 0-based slot; nullopt where none was read.
        std::vector<std::optional<ams::TagReading>> slot_tags;
        /// The last `ace_status` read busy: a delta may carry the status and the action apart.
        bool busy = false;
        /// What the ACE is doing while it moves filament (`ace_status` busy); empty at rest.
        std::optional<afc::AceAction> action;
    };
    std::unordered_map<std::string, AfcAceUnit> ace_units_;

    /// Folds one ACE unit object's hardware fields in. Caller holds mutex_.
    void apply_ace_unit(const AfcUnitInfo& unit_info, const afc::AceUnitDelta& data);
    /// Each lane's 1-based position in its unit (`AFC_lane.lane`), by lane name.
    std::unordered_map<std::string, int> lane_unit_positions_;
    /// The tag a CFS unit last read for each lane, by lane name; absent when none.
    std::unordered_map<std::string, ams::TagReading> cfs_lane_tags_;
    /// The RFID tag AFC reports for @p lane_name (an ACE slot's or a CFS lane's),
    /// or nullopt. Caller holds mutex_.
    [[nodiscard]] std::optional<ams::TagReading>
    lane_rfid_tag_locked(const std::string& lane_name) const;
    /// The ACE unit @p lane_name draws from and its 0-based @p slot, by the lane's `lane` index or,
    /// until that comes, its order in the unit. Null for another lane. mutex_ held.
    [[nodiscard]] const AfcAceUnit* ace_slot_of_locked(const std::string& lane_name,
                                                       int& slot) const;
    /// Each lane's LaneMotion from its status and its ACE's action; true when one changed.
    /// Caller holds mutex_.
    bool refresh_lane_motion_locked();

    /// The ACE unit behind @p unit, or nullptr. Caller holds mutex_.
    [[nodiscard]] const AfcAceUnit* ace_unit_locked(int unit) const;

    /// A Bambu AMS unit's dryer and climate (AFC_BambuAMS), keyed like ace_units_.
    struct AfcBambuUnit {
        std::string name; ///< AFC's unit name, the `UNIT=` of AFC_BAMBU_HEATER_START
        DryerInfo dryer;  ///< supported once it publishes a heater with a drying limit
        bool has_heater = false;
        std::optional<EnvironmentData> environment;
        std::string model;      ///< `ams_model`, which picks the unit's drawing; empty until sent
        std::string fw_version; ///< `fw_version`, with `fw_model` what tells a BMCU from an AMS
        std::string fw_model;
    };
    std::unordered_map<std::string, AfcBambuUnit> bambu_units_;
    /// Folds one Bambu AMS unit object's dryer and climate in. Caller holds mutex_.
    void apply_bambu_unit(const AfcUnitInfo& unit_info, const afc::BambuUnitDelta& data);

    /// The dryer behind @p unit and the AFC unit name its commands take.
    struct UnitDryer {
        std::string name;
        DryerInfo dryer;
        bool bambu = false; ///< Driven by AFC_BAMBU_HEATER_*, else AFC_ACE_DRY*
    };
    /// The dryer behind @p unit, or nullopt where it has none. Caller holds mutex_.
    [[nodiscard]] std::optional<UnitDryer> unit_dryer_locked(int unit) const;

    /// A filament switch's routing (`AFC_BridgeBox_switch <name>`), by switch name.
    struct AfcSwitch {
        bool answering = false;
        bool calibrated = false;
        std::map<std::string, std::string> outlets; ///< outlet letter -> AFC extruder
        std::map<std::string, std::string> lanes;   ///< lane -> AFC extruder it loads into
    };
    std::map<std::string, AfcSwitch> switches_;
    /// `AFC_RFID_scan` lanes: lane -> AFC_RFID_SCAN can read it now.
    std::map<std::string, bool> rfid_scan_lanes_;
    /// The AFC extruders @p lane_name's switch can route it to, the one it
    /// loads into now first; empty where there is no choice. Caller holds mutex_.
    [[nodiscard]] std::vector<std::string>
    switch_extruders_locked(const std::string& lane_name) const;
    /// The head driving AFC extruder @p extruder, or nullopt. Caller holds mutex_.
    [[nodiscard]] std::optional<int> head_of_extruder_unlocked(const std::string& extruder) const;

    /// What AFC itself has said about each lane, by lane name. A frame carries only changes and an
    /// observation is filed whole, so it adds up here. Never from SlotInfo, which holds the user's
    /// values too.
    struct LaneFirmwareReadings {
        ams::Observation cache{ams::ObservationSource::Firmware};
        ams::Observation metered{ams::ObservationSource::Metered};
        int nozzle_temp = 0; ///< AFC states one, not a range; 0 for none
        int bed_temp = 0;
    };
    std::unordered_map<std::string, LaneFirmwareReadings> lane_firmware_readings_;

    /// A lane record's identity, onto @p slot and AFC's own account. mutex_ held.
    static void apply_lane_identity(SlotInfo& slot, LaneFirmwareReadings& firmware,
                                    const afc::LaneIdentity& identity);
    /// A frame that changes only `state` names no lanes.
    std::unordered_map<std::string, std::vector<std::string>> buffer_lane_names_;

    /// What AFC last reported per buffer. AmsUnit::buffer_health is a copy of it, because units are
    /// rebuilt and an early frame may not know a buffer's unit.
    std::unordered_map<std::string, BufferHealth> buffer_health_;

    /// -1 for none. Logged only when it changes.
    std::unordered_map<std::string, int> buffer_unit_attribution_;

    int num_extruders_{1}; ///< Number of extruders (1 = standard, 2+ = toolchanger)
    std::vector<AfcExtruderInfo>
        extruders_; ///< Per-extruder info (populated from system.extruders)

    std::vector<AfcUnitInfo> unit_infos_; ///< Parsed from flat string "Type Name" units
    /// AFC's last list of units was there and empty: no unit has a lane (a BridgeBox with nothing
    /// plugged in).
    bool no_units_listed_ = false;
    /// AFC has sent a list of units, empty or not: one it lists from then on has joined.
    bool units_received_ = false;
    /// A roster refresh query is queued or in flight.
    bool roster_refresh_pending_ = false;
    /// The roster changed again while one was: query once more after it.
    bool roster_refresh_again_ = false;

    /// Section names, which are object keys and G-code keys, not Klipper's extruder names:
    /// klipper_extruder_name_unlocked().
    std::vector<std::string> extruder_names_;
    /// One head per AFC extruder, by Klipper extruder number, then name.
    struct AfcHead {
        std::string section; ///< AFC_extruder section name
        std::string klipper; ///< the Klipper extruder it drives
    };
    std::vector<AfcHead> heads_;

    /// By section name. Empty until configfile answers.
    std::unordered_map<std::string, std::string> extruder_klipper_names_;

    /// configfile was read: only then does a missing name mean the config lacks one.
    bool configfile_answered_{false};
    /// By lowercased suffix. Until configfile answers, units report a sensor.
    std::unordered_map<std::string, bool> extruder_sensor_fitted_;
    /// ConfigfileTopology::toolchanger_extruders; empty until configfile answers.
    std::set<std::string> toolchanger_extruder_sections_;
    /// ConfigfileTopology::long_move_speeds; empty until configfile answers.
    std::vector<afc::LongMoveSpeed> long_move_speeds_;
    /// Each slot's configured long move speed; empty unless every lane has one.
    /// Caller holds mutex_.
    [[nodiscard]] std::vector<afc::LongMoveSpeed> lane_long_move_speeds_locked() const;

    /// Warned once each.
    mutable std::set<std::string> extruder_tool_index_warned_;

    /// Warned once each.
    mutable std::set<std::string> unmountable_head_warned_;

    // Per-extruder toolhead LED state (for multi-extruder mode)
    std::unordered_map<int, bool> toolhead_led_state_; ///< tool_index → LED on/off

    PathSegment error_segment_{PathSegment::NONE}; ///< Inferred error location

    std::unique_ptr<AfcConfigManager> afc_config_; ///< AFC/AFC.cfg
    /// The other AFC/*.cfg files, by path: AFC's installer writes a unit's hub into the unit's own
    /// file.
    std::map<std::string, std::unique_ptr<AfcConfigManager>> unit_configs_;
    /// The listing of AFC/ that names unit_configs_: Missing without an AFC/ directory.
    AfcConfigManager::LoadState unit_listing_state_{AfcConfigManager::LoadState::Pending};
    std::atomic<bool> configs_loading_{false}; ///< Currently loading config files
    std::atomic<bool> configs_loaded_{
        false}; ///< helix::Config files have been loaded (acquire/release barrier)

    void load_afc_configs();

    /// List AFC/ and load every unit file in it; @p done runs once on the main thread when
    /// the listing and each load have finished. A failed listing is retried once.
    void load_afc_unit_configs(std::function<void()> done, int retries_left = 1);

    /// The file Klipper takes [AFC_hub @p hub]'s @p key from. It reads AFC/*.cfg in order and the
    /// last value wins, so the last file that sets the key, else the last with the section. No @p
    /// key asks for the section, no @p hub for the first one.
    struct HubConfig {
        AfcConfigManager* config = nullptr;
        std::string section;
    };
    [[nodiscard]] HubConfig hub_config_unlocked(const std::string& hub,
                                                const std::string& key = {}) const;
    /// The loaded AFC files in the order Klipper reads them.
    [[nodiscard]] std::vector<AfcConfigManager*> config_files_in_load_order() const;
    /// The hub a section names, as AFC takes it: the section name's last word.
    [[nodiscard]] static std::string hub_name_of_section(const std::string& section);

    /// Whether any [AFC_hub] section of AFC.cfg or a unit file says `cut: True`.
    [[nodiscard]] bool any_config_hub_cuts() const;

    /// A file that could set the hub failed to load, so what was found may be overridden; AFC.cfg
    /// counts only when no file has the hub (@p hub_found false).
    [[nodiscard]] bool hub_config_fetch_failed(bool hub_found) const;
    /// Below, @p tool counts AFC's extruders; -1 is the hub the machine's one slider sets.
    AmsError set_bowden_length(int tool, const std::any& value);
    AmsError set_long_move_speed(bool forward, const std::any& value);
    AmsError toggle_toolhead_led(int tool);
    AmsError set_toolhead_distance(int tool, const char* param, const std::any& value);
    AmsError set_hub_distance(const std::string& lane, const std::any& value);
    AmsError toggle_macro(const std::string& action_id, const char* param, const std::any& value);

    /// Write config-backed setting @p action_id to the file that holds it: nothing when the
    /// file already has @p value, a toast when the write fails or waits for a restart.
    AmsError write_config_setting(const std::string& action_id, const std::any& value);

    void update_tip_method_from_config();
    /// tip_method from tip_config_ and the hubs' own `cut` status. Must be called with mutex_ held.
    void refresh_tip_method_locked();
    /// What AFC.cfg says about the tip, once it has loaded.
    struct TipConfig {
        bool tool_cut = false;
        bool hub_cut = false;
        bool form_tip = false;
    };
    std::optional<TipConfig> tip_config_;
    /// What TOOL_UNLOAD does to the tip: a switch made at runtime, else configfile, else AFC.cfg.
    /// Both off until one answers. mutex_ held.
    [[nodiscard]] TipConfig unload_tip_steps_locked() const;
    /// [AFC_form_tip] as Klipper read it, then as the screen last sent it; unset until
    /// configfile.settings answers, and with no such section.
    std::optional<helix::tip::TipFormValues> tip_form_values_;
    std::string form_tip_cmd_;
    /// [AFC] tool_cut and form_tip from configfile.settings, which do not need AFC.cfg
    /// to download; unset until it answers.
    std::optional<bool> afc_tool_cut_setting_;
#if HELIX_HAS_AMS_STATISTICS
    /// [AFC] tool_cut_threshold, the blade counter's limit.
    int64_t tool_cut_threshold_ = helix::afc::kDefaultToolCutThreshold;
    /// The afc_stats namespace as last fetched, read against the lanes of then.
    helix::AmsStatistics afc_statistics_;
    /// Blade resets AFC has not yet written to afc_stats; held at 0 meanwhile.
    helix::afc::PendingResets pending_counter_resets_;
    /// A job held the machine at the last change, so its end fetches the statistics once.
    bool job_was_active_ = false;
#endif
    std::optional<bool> afc_form_tip_setting_;
    /// ConfigfileTopology::disables_skew.
    bool afc_disables_skew_ = false;
    /// form_tip as the screen last switched it at runtime.
    std::optional<bool> form_tip_runtime_;
    /// One tip forming command with its answer (SET_TIP_FORMING, AFC_TOGGLE_MACRO).
    void send_tip_forming_command(const std::string& cmd, Done done);
    /// The save landed: the backend's own state follows it (its copy of AFC.cfg already does).
    void tip_forming_saved(const helix::tip::TipFormValues& v, bool turn_on);
    /// The [AFC] flags for the macros a load runs. Until AFC.cfg has loaded every step shows;
    /// after, a key it omits is off.
    struct ServiceStepConfig {
        bool poop = true;
        bool wipe = true;
        bool kick = true;
    };
    std::optional<ServiceStepConfig> service_step_config_;
    /// Each hub's `cut` from its AFC_hub status object.
    std::unordered_map<std::string, bool> hub_cut_;

    // One at a time: several at once can end in "Timer too close" on the unit's MCU.
    std::deque<std::string> eject_queue_; ///< the first is with Klipper; guarded by mutex_
    AmsError enqueue_lane_unload(const std::string& lane_name);
    /// Sends the first of the queue, or shows the queue as done.
    AmsError send_next_eject();
    void drop_waiting_ejects_locked();
};

} // namespace helix
