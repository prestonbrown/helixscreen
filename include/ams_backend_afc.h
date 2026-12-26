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
#include "ams_insert_signals.h"
#include "ams_lane_faults.h"
#include "ams_lane_move.h"
#include "ams_lane_recovery.h"
#include "ams_load_sensor_place.h"
#include "ams_loaded_lane_key.h"
#include "ams_narration_matcher.h"
#include "ams_next_spool.h"
#include "ams_one_lane_per_spool.h"
#include "ams_path_sensors.h"
#include "ams_spool_retention.h"
#include "ams_statistics_source.h"
#include "ams_subscription_backend.h"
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

/**
 * @file ams_backend_afc.h
 * @brief AFC-Klipper-Add-On backend implementation
 *
 * Implements the AmsBackend interface for AFC (Armored Turtle / Box Turtle)
 * multi-filament systems. Communicates with Moonraker to control AFC via
 * G-code commands and receives state updates via printer.afc.* subscriptions
 * and database lane_data queries.
 *
 * AFC Terminology Differences from Happy Hare:
 * - "Lanes" instead of "Gates"
 * - "Units" are typically called "Box Turtles" or "AFC units"
 * - Lane names may be configurable (lane1, lane2... or custom names)
 *
 * AFC State Sources:
 * - Printer object: printer.afc with status info
 * - Moonraker database: lane_data (via server.database.get_item)
 *
 * Lane Data Structure (from database):
 * {
 *   "lane1": {"color": "FF0000", "material": "PLA", "loaded": false},
 *   "lane2": {"color": "00FF00", "material": "PETG", "loaded": true}
 * }
 *
 * G-code Commands:
 * - CHANGE_TOOL LANE={name} - Load/change filament from specified lane
 * - TOOL_UNLOAD             - Unload current filament
 * - SET_MAP LANE={name} MAP=T{n} - Map lane to tool number
 * - AFC_RESET               - Reset/re-prep all lanes
 * - T{n}                   - Tool change (unload + load)
 */
/**
 * @brief Per-lane sensor readings straight from AFC's status lanes section
 *
 * Kept beside the registry slots rather than inside SlotEntry so the registry
 * stays free of any one backend's sensor vocabulary: what a lane reports is
 * AFC's business, and a backend with no status LED should not carry a field
 * for one. Keyed by lane name, which is what the registry itself preserves
 * slots by across a reorganize, so readings travel with their lane.
 */
struct AfcLaneSensors {
    bool prep = false;               ///< <lane>_prep optical sensor
    bool load = false;               ///< <lane>_load optical sensor
    bool loaded_to_hub = false;      ///< Latched at prep; cannot distinguish hub from prepped-once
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

/**
 * @brief Per-tool toolchanger state from the AFC_extruder Klipper object
 *
 * AFC v1.2.0 (#768) added these so UIs can show which toolhead is being docked
 * versus picked up during a swap. Absent on older AFC, so the defaults must read
 * as "nothing special happening".
 *
 * Kept in a name-keyed map rather than on AfcExtruderInfo because that vector is
 * indexed POSITIONALLY as a tool number and is rebuilt from AFC.system.extruders
 * on every status update.
 */
struct AfcToolState {
    std::string status;         ///< Per-tool AFC State ("ToolDock", "ToolPickup", "Idle", …)
    bool next_pickup = false;   ///< True on the tool about to be picked up
    bool is_standalone = false; ///< Standalone toolhead (own lane) vs lane-fed
};

/**
 * @brief Toolhead sensor state for one AFC_extruder, with the lane that owns it
 *
 * tool_start / tool_end are the extruder's own filament switches, so they say
 * "something is at this toolhead" without saying whose. lane_loaded is AFC's
 * answer to that second question: set_loaded() assigns tool_loaded, afc.current
 * and extruder_obj.lane_loaded together, and set_unloaded() clears them
 * together, so the pairing is atomic upstream.
 *
 * Kept per extruder because a toolchanger has one set per toolhead, and
 * attribution is only meaningful alongside the sensors it attributes.
 */
struct AfcExtruderSensors {
    bool tool_start = false; ///< Toolhead entry sensor (tool_start_status)
    bool tool_end = false;   ///< Toolhead exit/nozzle sensor (tool_end_status)
    std::string lane_loaded; ///< Lane seated at this extruder; empty when none

    /// Whether this toolhead is on the carriage right now.
    ///
    /// AFC's own answer to "what is mounted", published per extruder. Preferred
    /// over Klipper's `toolchanger` object for two reasons: it is plural, so it
    /// can express an IDEX machine carrying two toolheads at once (#1201), and it
    /// does not depend on the Klipper toolchanger modules that AFC intends to
    /// absorb. Nothing read this field before #1229.
    bool on_shuttle = false;
    /// Whether AFC ever reported on_shuttle for this extruder. Older AFC omits
    /// it entirely, and "absent" must not be read as "not mounted".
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

/**
 * @brief Per-unit info parsed from flat string units and unit-level Klipper objects
 *
 * When AFC reports units as flat strings (e.g., "OpenAMS AMS_1", "Box_Turtle Turtle_1"),
 * this struct stores the parsed type/name and the Klipper object key used to receive
 * unit-level status updates (e.g., "AFC_OpenAMS AMS_1"). The lanes, extruders, hubs,
 * and buffers arrays are populated from the unit-level Klipper object data.
 */
struct AfcUnitInfo {
    std::string klipper_key; ///< Klipper object key (e.g., "AFC_BoxTurtle Turtle_1")
    std::string name;        ///< Unit instance name (e.g., "Turtle_1", "AMS_1")
    std::string type;        ///< Unit type (e.g., "Box_Turtle", "OpenAMS")

    std::vector<std::string> lanes;     ///< Lane names belonging to this unit
    std::vector<std::string> extruders; ///< Extruder names for this unit
    std::vector<std::string> hubs;      ///< Hub names for this unit
    std::vector<std::string> buffers;   ///< Buffer names for this unit

    PathTopology topology = PathTopology::HUB; ///< Derived topology for this unit

    /// Per-lane hub routing. Parallel to `lanes` vector.
    /// true = lane routes through hub, false = direct to extruder.
    std::vector<bool> lane_is_hub_routed;
};

class AmsBackendAfc : public AmsSubscriptionBackend,
                      public helix::ILoadedLaneKey,
                      public helix::ILaneRecovery,
                      public helix::ILaneMove,
                      public helix::INarrationMatcher,
                      public helix::IDryer,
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
                      public helix::ITipForming,
                      public helix::ISkewSupport {
  public:
    [[nodiscard]] helix::ams::SkewSupport skew_support() const override;

    // The namespace is PRIVATE, deliberately NOT the shared "lane_data": AFC's
    // own plugin owns that one, deletes the whole namespace on every Klipper
    // boot and full-POSTs each lane record, so our data would not survive and
    // AFC's records would be ingested as if the user had authored them.
    //
    // This is also what restores retention across an eject, since
    // apply_lane_status honours AFC's clears: firmware truth clears, and the
    // override re-supplies the identity the user attached.
    //
    // Listed in private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-afc-overrides";

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ISkewSupport>()) {
            return static_cast<helix::ISkewSupport*>(this);
        }
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(this);
        }
        if (tag == helix::type_tag<helix::ILoadSensorPlace>()) {
            return static_cast<helix::ILoadSensorPlace*>(this);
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
        return AmsSubscriptionBackend::capability(tag);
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
    // IAmsStatistics: the afc_stats database namespace (ams_backend_afc_statistics.cpp).
    // AFC pushes none of it, so a fetch follows the backend's start, the screen's
    // open, a reset and the end of each print.
    [[nodiscard]] helix::AmsStatistics get_statistics() const override;
    void refresh_statistics() override;
    AmsError reset_counter(const std::string& id) override;
#endif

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

    /**
     * @brief Construct AFC backend
     *
     * @param api Pointer to IMoonrakerAPI (for sending G-code commands)
     * @param client Pointer to helix::IMoonrakerClient (for subscribing to updates)
     *
     * @note Both pointers must remain valid for the lifetime of this backend.
     */
    AmsBackendAfc(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendAfc() override;

  protected:
    /// Drops an in-flight lane reset's console watch while the client is still
    /// alive; the destructor cannot, since the client may already be gone.
    void on_stopping() override;

    /**
     * @brief Apply a printer.gcode.help reply (full JSON-RPC envelope)
     *
     * Sets the command-presence flags the device actions and lane edits read.
     *
     * @return true when the reply carried a command table
     */
    bool apply_gcode_help_response(const nlohmann::json& response);

  public:
    /**
     * @brief Bare filament-sensor names AFC owns (no AMS keyword).
     *
     * Fixed extruder sensors tool_start / tool_end; per-lane sensors
     * <lane>_prep / <lane>_load / <lane>_selector for every discovered lane;
     * per-buffer sensors <buffer>_expanded / <buffer>_compressed for every
     * discovered buffer; <hub>_Hub for every discovered AFC_hub; AFC's own
     * quiet_mode switch; the HTLF <unit>_home_pin suffix (any unit name); and the
     * stock runout switch a CANVAS replaces, while the printer does not report it.
     * Reads lane/buffer/hub names from @p discovery. Static; see
     * AmsBackend::sensor_belongs_to_backend (#1054).
     */
    static bool owns_filament_sensor(const std::string& bare_name,
                                     const helix::PrinterDiscovery& discovery);

    /// Substrings of a lowercased sensor name that mark it as AFC hardware's
    /// (BoxTurtle) whether or not AFC was detected. See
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
        /// Lowercased AFC_extruder suffixes that set `toolchanger_unit`. Only
        /// those get a tool lane, so only those can be mounted by
        /// AFC_SELECT_TOOL.
        std::set<std::string> toolchanger_extruders;
        /// Each lane's configured long move speed, by lowercased lane name.
        std::unordered_map<std::string, afc::LongMoveSpeed> long_move_speeds;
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

    /// Whether a unit's toolhead has a sensor. @p unit_extruders are the
    /// lowercased AFC_extruder suffixes the unit feeds, empty when unknown;
    /// @p fitted is ConfigfileTopology::extruder_sensor_fitted. True when one
    /// of the unit's extruders is fitted, false when all are known and none
    /// is. A unit with an unknown extruder takes the answer every section
    /// agrees on, and true when they disagree or the config has none.
    static bool unit_toolhead_sensor_fitted(const std::vector<std::string>& unit_extruders,
                                            const std::unordered_map<std::string, bool>& fitted);

    /// Reduces a printer.objects.query(configfile=settings) response to the
    /// few names AFC needs. Runs on the WebSocket thread so only this small
    /// result crosses to the UI thread, never the whole resolved config.
    static ConfigfileTopology parse_configfile_topology(const nlohmann::json& response);

    /// The `printer.objects.subscribe` objects map for the discovered AFC
    /// objects: each object type narrowed to the fields the parse_afc_*
    /// functions read. The subscription is a strict allowlist, so a field a
    /// parser reads must be listed here. Objects no parser reads (AFC_led) are
    /// omitted.
    [[nodiscard]] static nlohmann::json
    required_status_objects(const std::vector<std::string>& afc_objects);

    /// Same map, discovering the AFC objects itself: `AFC` and every `AFC_*` object
    /// the printer lists. Unconditional; a printer with none gets an empty map.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    // State queries
    [[nodiscard]] AmsSystemInfo get_system_info() const override;
    void refresh_translated_texts() override;

    [[nodiscard]] AmsType get_type() const override;
    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // AFC firmware publishes a bypass sensor whether or not one is wired.
        t.bypass_is_virtual = true;
        // SET_MAP trades the two lanes' tools.
        t.remap_swaps_lanes = true;
        // AFC users have a console; the screen passes their command through rather
        // than synthesising a prerequisite operation they never asked for (#1229).
        t.allows_implicit_chaining = false;
        // AFC reports load state per lane (AFC_stepper.<lane>.tool_loaded), which
        // apply_lane_status() turns into SlotStatus::LOADED. That beats deriving a
        // per-lane answer from the aggregate current_slot pointer, which we resolve
        // from several sources and which goes null mid-toolchange (#1194).
        t.has_per_slot_loaded_authority = true;
        // load_filament() sends `CHANGE_TOOL LANE={n}`, which unloads the seated
        // lane and swaps heads itself; change_tool() on a toolchanger only mounts.
        t.load_swaps_seated_lane = true;
        // AFC refuses LANE_UNLOAD outright while printing, so the affordance must
        // grey out with the rest — see AmsBackend for why this is not the default.
        t.cold_lane_ops_refused_during_print = true;
        // AFC heats the extruder itself from default_material_temps.
        t.supports_auto_heat_on_load = true;
        // TOOL_UNLOAD heats the extruder itself: AFC narrates the unload as
        // heat, cut, tip, retract (toolchange_phase_template() in ams_backend_afc.cpp).
        t.supports_auto_heat_on_unload = true;
        // AFC uses SET_SPOOL_ID gcode for persistence
        // AFC publishes a lane spool_id in its status
        t.printer_reports_spool_ids = true;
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

    // Dryer (ACE Pro units run through AFC; every other unit reports none)

    /// The ACE unit's dryer, supported only once its object has published
    /// `ace_dryer`; every other unit, and AFC without ACE support, has none.
    [[nodiscard]] DryerInfo get_dryer_info(int unit = 0) const override;
    /// `AFC_ACE_DRY UNIT=<name> TEMP=<C> DURATION=<min>`. AFC keeps FAN at its
    /// own default: the ACE Pro firmware runs its fan at a fixed speed.
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1, int unit = 0) override;
    /// `AFC_ACE_DRY_STOP UNIT=<name>`.
    AmsError stop_drying(int unit = 0) override;
    /// Stop and restart: AFC has no command that retargets a running cycle.
    AmsError update_drying(float temp_c = -1, int duration_min = -1, int fan_pct = -1,
                           int unit = 0) override;

    /// AFC_CLEAR_MESSAGE. AFC keeps a persistent message queue that will not
    /// clear until it is sent; without it the error dialog re-fires at once
    /// because AFC keeps reporting ERROR (#497). clear_fault() sends it.
    AmsError clear_message_queue();
    [[nodiscard]] bool manages_active_spool() const override {
        return true;
    }

    /**
     * @brief Does this lane status payload prove AFC publishes the v1.2.0 field set?
     *
     * Feature detection, deliberately NOT a version comparison. AFC has no
     * trustworthy version signal: the `afc-install` DB namespace has been an
     * orphan since their 7d20db7, `AFC_VERSION` is a hand-bumped literal that sat
     * at 1.1.37 through the whole v1.2.0 release, and v1.2.0's own get_status()
     * publishes no version key at all (upstream #807 is still an open PR). A live
     * BoxTurtle reported "1.0.0" while running v1.1.0.
     *
     * `filament_name`, `multi_color_hexes` and `initial_weight` are emitted
     * together from one `if not save_to_file:` block in AFC_lane.get_status(), so
     * any of them proves the whole block. Verified on one physical BoxTurtle
     * across an upgrade: all three absent on v1.1.0, all three present on v1.2.0.
     *
     * @warning Only meaningful on a COMPLETE status object — the subscription's
     * first baseline frame. Every later frame is a delta where an absent key
     * means "unchanged", not "unsupported".
     */
    [[nodiscard]] static bool status_has_modern_fields(const nlohmann::json& lane_status);

    // Path visualization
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

    /// True when the extruder that names this lane as loaded has filament at
    /// either of its sensors. AFC_extruder carries tool_start_status /
    /// tool_end_status plus the lane_loaded that owns them, so the signal is
    /// real and attributable — an unattributed trip stays false rather than
    /// being blamed on an arbitrary lane.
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
    /// Whether @p head holds filament, from its own AFC_extruder: a lane seated
    /// in it or its toolhead sensor reading. nullopt when it has reported
    /// neither and has no sensor that could.
    [[nodiscard]] std::optional<bool> head_has_filament(int head) const override;

    /// Filament at a toolhead sensor while no lane claims the toolhead —
    /// neither AFC.current (toolhead_lane_) nor any lane's persisted
    /// tool_loaded. See toolhead_is_free_unlocked() for why these three
    /// signals and NOT system_info_.filament_loaded.
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;

    /// Only klipper-toolchanger's own `status: error` is a carriage fault. A
    /// lane fault (a jam, a load that timed out) leaves the docked heads where
    /// they are.
    [[nodiscard]] bool fault_concerns_carriage() const override;

    /// Status-driven fault, surfaced by AmsErrorBridge on the AmsAction::ERROR
    /// edge. Keyed on AFC's error_state, which upstream sets in lockstep with
    /// current_state = State.ERROR — the same transition that produced the edge.
    /// Complements classify_error(): the `!!` line arrives BEFORE AFC pauses, so
    /// the classifier's paused catch-all misses the fault that this catches when
    /// the status update lands (prestonbrown/helixscreen#1171).
    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// AFC names the lane first in its lane faults ("lane3 filament failed to
    /// trigger ..."), so a failed load, which leaves no lane loaded, still
    /// offers to eject that lane.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    current_error_with_cause(const std::string& cause) const override;

    /// L1: recognize AFC toolhead jam / lane / hub faults and emit a CRITICAL
    /// ErrorEvent with context-aware recovery actions. Falls back to a catch-all
    /// for any pausing !! while error_state_ is set. Returns nullopt otherwise so
    /// the generic classifier handles the line.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// L2 (S1/S2): ordered toolchange phase templates and narration→phase-id
    /// matcher for AFC. AFC emits `//` narration lines for feed/purge/brush/
    /// clean/cut/poop/kick; the sidebar step bar uses these to label phases
    /// correctly (S1) and to surface brush/clean/cut/poop/kick steps (S2).
    [[nodiscard]] std::vector<ToolchangePhase>
    toolchange_phase_template(StepOperationType op) const override;
    [[nodiscard]] std::optional<std::string>
    match_narration_phase(const std::string& narration) const override;

    /// AFC emits its load/unload narration with NO `//` prefix (`Loading lane3`,
    /// `lane3 is now loaded in toolhead t:0`, ...), so the semantically important
    /// half of the step model arrives on the bare console channel. Matched by
    /// anchored shape rather than substring — see the .cpp for the shape table
    /// and docs/devel/FILAMENT_MANAGEMENT.md § "AFC console response contract".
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

    /// A line naming AFC or a lane that matched no phase, minus AFC's known
    /// phase-less lines (tool-change banners, `already loaded`, buffer
    /// bookkeeping), which would otherwise log on every single toolchange.
    [[nodiscard]] bool is_narration_drift_candidate(const std::string& line) const override;

  protected:
    // Operations. Gated by AmsSubscriptionBackend's NVI wrapper.
    // select_slot_moves_toolhead() stays false: an AFC select positions a lane,
    // it does not drive the toolhead.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;
    AmsError do_park_active_tool() override;

  public:
    // Recovery
    AmsError recover() override;
    AmsError reset() override;
    AmsError clear_fault(int slot_index) override;
    /// AFC_LANE_RESET retracts from the bowden to the hub. Needs the lane routed
    /// to a hub, that hub's sensor triggered, a free toolhead, the lane's own
    /// load switch triggered, and AFC naming this exact lane as active. See
    /// can_recover_lane_position() for why each is load-bearing.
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
    /// AFC_LANE_RESET leaves error_state and the lane's Error status set, so a
    /// reset that reports success on the lane AFC names (current_lane) ends with
    /// clear_fault() (prestonbrown/helixscreen#2049). The verdict is read off the
    /// console: AFC reports success and failure alike as a normal script return.
    AmsError recover_lane_position(int slot_index) override;
    /// The lane shows an error (its own `status: Error`), or AFC's error_state
    /// is set and this is the lane AFC names. False while a lane reset is in
    /// flight. The clear is system-wide: AFC has no per-lane fault clear.
    [[nodiscard]] bool has_clearable_fault(int slot_index) const override;
    /// True when AFC names a still-existing lane as active (AFC.current_lane /
    /// current_load). The BoxTurtle hub sensor is shared across every lane on
    /// the unit, so an unattributed trigger cannot say whose filament caused it
    /// — and can_recover_lane_position() offers nothing at all in that case,
    /// so this is implied by it rather than merely ranking it.
    [[nodiscard]] bool lane_recovery_is_attributed() const override;

    /// Delete this slot's user override ("Clear Spool"). Without this override
    /// AFC inherits the base's no-op and the button does nothing.
    void clear_slot_override(int slot_index) override;

    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        return true;
    }

  protected:
    AmsError do_cancel() override;

  public:
    /// Also drops the optimistic dispatch, whose ack the restart ended, and
    /// retires its generation so a late ack resolves nothing.
    void on_klipper_restarted() override;

    // Configuration
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;
    [[nodiscard]] std::string link_spool_refusal() const override;

    /// The lane's inline colour scan (a TD-1), which SlotInfo keeps apart from
    /// color_rgb: the scanner's colour is the reading.
    [[nodiscard]] std::optional<helix::ams::TagReading> tag_reading(int slot_index) const override;
    void persist_slot_weight(int slot_index, float remaining_weight_g,
                             float total_weight_g) override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    /// can_set_tool_mapping() for a caller that holds mutex_.
    [[nodiscard]] AmsError can_set_tool_mapping_locked(int tool_number, int slot_index) const;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    // Bypass mode
    AmsError enable_bypass() override;
    AmsError disable_bypass() override;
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

    /// AFC owns the lane->tool map (SET_MAP) and get_tool_mapping() returns it.
    /// On a toolchanger AFC_SELECT_TOOL on the head @p tool's lane feeds: T<n>
    /// there runs CHANGE_TOOL and swaps filament.
    [[nodiscard]] std::string head_select_gcode(int tool) const override;
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }

    /// Per-lane remember_spool = true on EVERY reporting lane (ALL
    /// semantics — a mixed config still leaves the toggle governing the
    /// false lanes). See ISpoolRetention::printer_retains_spool_info().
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

    /**
     * @brief Whether AFC unloads the toolhead automatically after a print.
     *
     * Unlike CFS/IFS (which always unload via firmware), AFC's post-print
     * behavior depends on the user's end-of-print macros. This is driven by
     * the per-printer SettingsManager setting get_unload_after_print(), which
     * the "Unload at end" device action writes
     * (default false). When enabled, the pre-print runout warning is
     * suppressed because an empty toolhead is expected, not a fault.
     */
    [[nodiscard]] bool auto_unloads_after_print() const override;

    // Endless Spool support
    /**
     * @brief Get endless spool capabilities for AFC
     *
     * Available, always enabled (AFC has no on/off switch - a lane either names
     * a runout lane or it does not), and PerSlot editable via `SET_RUNOUT`.
     *
     * @note Holds no lock: every field is a constant for this backend.
     */
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /**
     * @brief Get the endless spool relation for all lanes
     *
     * AFC's `runout_lane` is a directed lane->lane edge held in the
     * SlotRegistry, so this is `endless_spool_config_from_edges()` over
     * `slots_.backup_edges()` - one ordered two-member group per configured
     * lane.
     *
     * @note Takes `mutex_`; callers must NOT hold it.
     */
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;

    /**
     * @brief Reset all tool mappings to defaults
     *
     * Uses AFC_RESET_MAPPING RUNOUT=no (RESET_AFC_MAPPING before the virtual-
     * tools firmware, Klipper-Add-On #832, which deregistered the old name) to
     * reset tool-to-lane mappings while preserving existing endless spool
     * configuration.
     *
     * @return AmsError with result
     */
    AmsError reset_tool_mappings() override;

    // Tool Mapping support
    /**
     * @brief Get current tool-to-slot mapping
     *
     * Returns the tool_to_slot_map from system_info_.
     *
     * @return Vector where index=tool, value=slot
     */
    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// AFC echoes each lane's `map` field back over the subscription, so a
    /// restore can be confirmed against firmware truth rather than our own
    /// optimistic write (#1270).
    [[nodiscard]] bool reports_firmware_tool_mapping() const override {
        return true;
    }

    [[nodiscard]] uint64_t firmware_tool_mapping_generation() const override;

    /**
     * @brief Set discovered lane and hub names from PrinterCapabilities
     *
     * Called before start() to provide lane names discovered from printer.objects.list.
     * These are used as a fallback when the lane_data database is not available
     * (AFC versions < 1.0.32).
     *
     * For v1.0.32+, query_lane_data() may override/supplement this data.
     *
     * @param lane_names Lane names from PrinterCapabilities::get_afc_lane_names()
     * @param hub_names Hub names from PrinterCapabilities::get_afc_hub_names()
     */
    void set_discovered_lanes(const std::vector<std::string>& lane_names,
                              const std::vector<std::string>& hub_names);

    void set_discovered_sensors(const std::vector<std::string>& sensor_names);

    /// Lanes, hubs and filament sensors from discovery.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    // Device-Specific Actions
    /**
     * @brief Get available device sections for AFC backend
     *
     * AFC exposes calibration and speed settings sections.
     *
     * @return Vector of DeviceSection for UI grouping
     */
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;

    /**
     * @brief Get available device actions for AFC backend
     *
     * Returns AFC-specific actions including:
     * - Calibration wizard
     * - Bowden length configuration
     * - Speed multipliers (forward/reverse)
     *
     * @return Vector of DeviceAction for UI rendering
     */
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;

    /**
     * @brief Execute an AFC-specific device action
     *
     * @param action_id Action identifier from get_device_actions()
     * @param value Optional value for sliders/toggles
     * @return AmsError indicating success or failure
     */
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

  protected:
    /**
     * @brief Transport for one endless-spool edge: `SET_RUNOUT LANE=x RUNOUT=y`.
     *
     * Ranges, self-backup and editability are already settled by
     * AmsBackend::set_endless_spool_backup(). This resolves the two lane names,
     * screens them for G-code injection, sends, and only then mirrors the edge
     * into the SlotRegistry: mirroring first would leave a rejected write's
     * registry claiming a backup the printer never got.
     *
     * @note Takes `mutex_` twice (name lookup, then the post-send mirror) and
     *       holds it across neither the injection check nor the G-code send.
     */
    AmsError apply_endless_spool_backup(int slot_index, int backup_slot) override;

#if HELIX_HAS_TOOL_MAP_EDITOR
    /// The SET_MAP sequence that reaches @p target: lanes in order, each
    /// handed the tool the target gives it. A swap never disturbs a lane
    /// already settled, so this takes at most one command per lane but one.
    AmsError apply_tool_mapping_batch(const std::vector<int>& target) override;
#endif // HELIX_HAS_TOOL_MAP_EDITOR

    // Allow test helper access to private members
    /// Lane sensor record for @p lane_name, creating it on first write.
    AfcLaneSensors& lane_sensors_for(const std::string& lane_name);
    /// Lane sensor record for @p lane_name, default-empty when none was ever
    /// parsed; reads must not create entries.
    const AfcLaneSensors& lane_sensors_for(const std::string& lane_name) const;

    friend class AfcTestAccess;

    // AmsSubscriptionBackend hooks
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
    /// Whether AFC has Spoolman configured, from its status `spoolman` (a URL,
    /// or false/null without one); unset until a frame states it. AFC's
    /// SET_SPOOL_ID does nothing without one and still answers OK.
    std::optional<bool> afc_spoolman_configured_;
    [[nodiscard]] std::string link_spool_refusal_locked() const;

    // User-attached slot identity (FilamentSlotOverrideStore)
    //
    // AFC firmware cannot hold brand, color_name or the Spoolman filament/vendor
    // ids — verified against a live lane payload and its lane_data record — so
    // those live only here. spool_name and total_weight_g are partial exceptions
    // from AFC v1.2.0, which publishes filament_name and initial_weight, but only
    // for a lane with a live Spoolman link; a user's override still outranks both.
    //
    // overrides_ is keyed by the lane's registry position (slots_ index), the
    // one key every per-lane store here shares, lane_id() included. Never a
    // SlotInfo field: slot_index there is unit-local, and global_index is a
    // copy the registry stamps (#1644).

    /**
     * @brief Parse AFC state from Moonraker JSON
     *
     * Extracts afc object from notification and updates system_info_.
     *
     * @param afc_data JSON object containing printer.afc data
     * @param deferred_error_event Output: error message to emit after releasing mutex
     * @param current_slot_set_by_afc_state Output: the AFC object spoke about the
     *        slot this frame, either direction. Suppresses the reconciliation block.
     * @param afc_stated_unloaded Output: the AFC object said specifically that
     *        NOTHING is at the toolhead (current_load/current_lane went null).
     *        Narrower than the flag above, which a named current_load also sets.
     *        Consumed only by apply_mount_state().
     */
    void apply_afc_state(const afc::StateDelta& afc, std::string& deferred_error_event,
                         bool& current_slot_set_by_afc_state, bool& afc_stated_unloaded);

    /// Engaged bypass: current_slot = -2, and filament_loaded from the toolhead
    /// sensor where one is fitted. Called after every writer that derives those
    /// two fields from lanes. Caller holds mutex_.
    void apply_bypass_to_system_info();
    /// True once configfile shows an AFC_extruder with a toolhead sensor wired.
    [[nodiscard]] bool toolhead_sensor_known_fitted() const;

    /**
     * @brief Apply an AFC state string to action + operation_detail
     *
     * Maps the raw firmware string to an AmsAction via normalized matching and
     * sets a human, translated detail string (never the raw wire token — AFC
     * emits camelCase since v1.2.0 and operation_detail reaches the UI
     * verbatim). Warns once per distinct unrecognized string so a rewording
     * upstream surfaces in logs instead of silently reading as IDLE.
     *
     * @param raw    Raw state string from AFC
     * @param source Field it came from ("status" / "current_state"), for logs
     */
    void apply_state_string(const std::string& raw, const char* source);

    // Stuck-action timeout
    //
    // AFC's busy state is re-derived from the firmware-echoed state string on
    // every status frame. When the terminating frame never arrives — a macro
    // that silently never completes, a WebSocket bounce mid-toolchange, a
    // Klipper shutdown — the UI stays pinned busy forever with nothing to
    // release it (#1188). These budgets flip a genuinely stuck operation to
    // ERROR, which is what the AmsPanel ams_action observer and the sidebar
    // both key off.
    //
    // Every value is a UI backstop, not a progress tracker: AFC operations are
    // legitimately long (a measured BoxTurtle toolchange including cut, poop,
    // kick, brush and purge ran 67s) and a false timeout is far worse than a
    // late one, so all of them are generous.

    /// Everything busy that has no dedicated budget: RESETTING, FORMING_TIP,
    /// CUTTING, CHECKING. These are short, bounded macro steps.
    static constexpr int kActionTimeoutSeconds = 120;
    /// AFC's toolchanger states (ToolSwap, ToolDock, ToolPickup, Moving,
    /// Restoring) all map to SELECTING, and a full toolchange is the longest
    /// thing AFC does — dock, pick up, load, cut, purge, brush, restore
    /// position. AD5X's busy list omits SELECTING entirely (its firmware never
    /// reports it); AFC needs it and needs it long.
    static constexpr int kSelectingTimeoutSeconds = 300;
    /// Cold nozzle to 300°C for high-temp materials. Klipper's own
    /// verify_heater aborts a genuinely dead heater well inside this.
    static constexpr int kHeatingTimeoutSeconds = 300;
    /// A multi-colour purge legitimately runs minutes on a large purge volume.
    static constexpr int kPurgingTimeoutSeconds = 240;
    /// Lane-to-toolhead feed over a long bowden, plus AFC's per-lane speed
    /// ramps. Shared by LOADING and UNLOADING — the paths are symmetric.
    static constexpr int kLoadUnloadTimeoutSeconds = 180;

    /// Start of the current action, stamped once per status frame in
    /// apply_afc_state() when the action changed across the whole frame.
    std::chrono::steady_clock::time_point action_start_time_{std::chrono::steady_clock::now()};

    /// Raw AFC state string most recently applied by apply_state_string().
    /// Keys the timeout latch; NOT a display value.
    std::string last_raw_state_;

    /// Raw AFC state string that blew its budget, and the detail composed when
    /// it did. While set, the normal state->action mapping is overridden with
    /// ERROR.
    ///
    /// The latch exists because AFC — unlike AD5X, which drives its own action
    /// state machine — re-derives the action from the firmware string every
    /// frame. Setting ERROR alone would be undone by the very next frame, whose
    /// unchanged "Loading" maps straight back to LOADING and restarts the
    /// clock, flapping between busy and ERROR indefinitely. Released the moment
    /// AFC reports a genuinely different string, and by clear_fault().
    std::optional<std::string> timed_out_state_;
    /// The status line the timeout showed, and what was happening when it fired
    /// (a catalog key or AFC's own text; empty for the bare timeout key), so a
    /// language switch re-words the line while it is still the one shown.
    std::string timed_out_detail_;
    std::string timed_out_what_;

    /// Flip a busy action that has outlived its budget to ERROR and latch it.
    /// No-op while already latched, and for IDLE / ERROR / PAUSED. Caller holds
    /// mutex_.
    void check_action_timeout();

    /// Re-assert (or release) the timeout latch after the frame's state strings
    /// have been applied. Caller holds mutex_.
    void apply_action_timeout_latch_locked();

    // Toolchange hold
    //
    // One CHANGE_TOOL reports Idle between its legs: at the end of TOOL_UNLOAD,
    // through the next extruder's heat wait, and between a toolchanger's dock
    // and pickup. Published as-is, that Idle ends the operation mid change:
    // AmsState clears the narration and the step bar restarts for the load.
    // From AFC v1.2.0 next_lane is set for exactly the CHANGE_TOOL span
    // (assigned at its top, cleared in its finally block); earlier releases
    // clear it only after a successful load, so a change that failed or found
    // its lane already loaded leaves it set. A change therefore begins when
    // next_lane newly names a lane other than the one in the toolhead, and
    // ends when next_lane clears, AFC raises an error, or the hold's budget
    // runs out. While one is in progress an Idle keeps the busy action the
    // change was already in.

    /// A CHANGE_TOOL this backend saw begin is in progress.
    bool toolchange_in_progress_{false};
    /// AFC.next_lane as last reported; empty while unset.
    std::string next_lane_;
    /// The busy action held over AFC's mid-change Idle, and the detail shown
    /// with it. Empty while nothing is held.
    std::optional<AmsAction> toolchange_hold_;
    std::string toolchange_hold_detail_;
    /// When the current hold began; bounds it by kHeatingTimeoutSeconds, since
    /// the gap it covers is a heater wait or a tool pickup.
    std::chrono::steady_clock::time_point toolchange_hold_since_{};

    /// Hold, keep or release the toolchange hold once the frame's fields are
    /// all parsed. Released by the change ending (see above) and by AFC
    /// reporting a busy state of its own. Caller holds mutex_.
    void apply_toolchange_hold_locked(AmsAction action_at_frame_start,
                                      const std::string& detail_at_frame_start);

    /// Name the lane a load is headed for (pending_target_slot) from the
    /// frame's final action: AFC's next_lane while a toolchange is under way,
    /// cleared once the action is IDLE or ERROR. Runs after the hold so a held
    /// Idle keeps the target. Caller holds mutex_.
    void apply_load_target_locked();

    /// Drop the hold and show the Idle AFC reported. Caller holds mutex_.
    void release_toolchange_hold_locked();

    // Optimistic dispatch + macro-ack resolution
    //
    // AFC answers a command it has nothing to do about — "lane3 already
    // loaded" — by acking in 4ms without ever entering a toolchange, so
    // current_state never leaves "Idle" (#1183). The UI's completion path keys
    // entirely on an ams_action transition and AmsState::sync_from_backend()
    // short-circuits on an unchanged value, so a no-op produced no notify at
    // all and nothing could end the operation.
    //
    // Two halves, both of which other backends already have: set the action
    // optimistically at dispatch so there is a transition to complete, and
    // resolve it on the macro's own gcode ack (the same signal AD5X IFS uses in
    // finalize_op_after_macro()).

    /// Action the most recent dispatch set optimistically, cleared once that
    /// dispatch has been resolved — by its ack, by AFC taking the operation
    /// over, or by a newer dispatch superseding it.
    std::optional<AmsAction> pending_dispatch_action_;

    /// Monotonic dispatch counter. The ack carries the generation it was issued
    /// under, so an ack that lands after a newer dispatch resolves nothing.
    uint64_t dispatch_generation_{0};

    /// Set @p action and the lane it heads for (@p target_slot, -1 for none)
    /// optimistically for a dispatch that is about to go out, and return the
    /// generation its ack must present. Caller holds mutex_.
    uint64_t begin_dispatch_locked(AmsAction action, int target_slot);

    /// Undo an optimistic set whose gcode never left the building. Caller must
    /// NOT hold mutex_.
    void abandon_dispatch(uint64_t generation);

    /// Resolve a dispatch to IDLE on its macro's gcode ack, but only when AFC
    /// never took the operation over. Main thread; must NOT hold mutex_.
    void finalize_dispatch_after_macro(uint64_t generation);

    /// Send a filament operation: set @p action (and @p target_slot) optimistically, dispatch
    /// @p gcode through ensure_homed_then(), and resolve on the macro's ack.
    /// Caller must NOT hold mutex_ and must have passed check_preconditions().
    AmsError dispatch_operation(std::string gcode, AmsAction action, int target_slot = -1);

    /**
     * @brief Query current AFC state from Moonraker
     *
     * Queries the current state of all AFC objects via printer.objects.query.
     * With the early hardware discovery callback architecture, this is typically
     * NOT needed - the backend receives initial state naturally from the
     * printer.objects.subscribe response.
     *
     * Available for manual re-query scenarios (e.g., recovery from errors).
     */
    void query_initial_state();

    /**
     * @brief Query lane data from Moonraker database
     *
     * AFC stores lane configuration in Moonraker's database under the
     * "AFC" namespace with key "lane_data".
     */
    void query_lane_data();

    /**
     * @brief Read the AFC topology that only the printer's config file carries.
     *
     * One-shot `printer.objects.query {"configfile": ["settings"]}`, recovering
     * topology no get_status() publishes, including:
     *
     *  - the AFC_extruder section -> Klipper extruder name map. AFC derives a
     *    toolhead's tool index from `th_extruder_name` (AFC_extruder.py:222-223
     *    = `config.get("extruder_name", <section name>)`, consumed at
     *    AFC_Toolchanger.py:231-232, both v1.2.0).
     *
     * Costs one query of the whole resolved config at startup; the same query
     * the bed-mesh and screws-tilt panels already make on demand.
     */
    /// @param on_done runs on the main thread once the answer is applied, or failed.
    void query_afc_configfile_topology(std::function<void()> on_done = nullptr);

    /**
     * @brief Klipper extruder object name for an AFC_extruder section name.
     *
     * The two coincide on the common `[AFC_extruder extruder1]` shape and
     * diverge on anything else — `[AFC_extruder e0]\nextruder_name: extruder`.
     * AFC keys its own tool indices on the latter (AFC_extruder.py:223,
     * consumed at AFC_Toolchanger.py:231-232), so this is the only correct
     * bridge from what AFC's status frames name to what Klipper names.
     *
     * Returns @p section_name unchanged when configfile has not answered, which
     * is right for every standard install and the best available guess for the
     * rest. This is the single point where that substitution happens; nothing
     * outside it should be parsing an AFC-sourced extruder string.
     *
     * Caller must hold mutex_.
     */
    [[nodiscard]] std::string klipper_extruder_name_unlocked(const std::string& section_name) const;

    /// The hub a bowden slider addresses: tool @p tool_index's unit's hub, or for -1 (the
    /// single slider) the first hub. Empty when there is none. mutex_ held.
    [[nodiscard]] std::string bowden_hub_unlocked(int tool_index) const;
    /// What @p hub last stated as its afc_bowden_length; nullopt before it has. mutex_ held.
    [[nodiscard]] std::optional<float> hub_bowden_length_unlocked(const std::string& hub) const;

    /**
     * @brief AFC_extruder SECTION name for a tool index, or "" if unknown.
     *
     * The inverse of tool_index_for_extruder_unlocked(). AFC registers its
     * per-extruder mux commands (UPDATE_TOOLHEAD_SENSORS, SAVE_EXTRUDER_VALUES,
     * AFC_SET_EXTRUDER_LED) on the SECTION name — `register_mux_command(...,
     * "EXTRUDER", self.name, ...)` where `self.name` is the section suffix
     * (AFC_extruder.py:221, :364-369) — so any G-code we address to an extruder
     * needs this direction, never the Klipper name.
     *
     * Caller must hold mutex_.
     */
    [[nodiscard]] std::string afc_extruder_section_for_tool_unlocked(int tool_index) const;

    /**
     * @brief Tool index for an AFC_extruder section name, or -1 if unknown.
     *
     * Resolves through klipper_extruder_name_unlocked() and then the single
     * `extruder<N>` grammar in helix::tool_number_for_extruder(). Returns -1
     * rather than guessing 0 when neither resolves — every toolhead silently
     * claiming T0 is worse than a toolhead with no attribution.
     *
     * Caller must hold mutex_.
     */
    [[nodiscard]] int tool_index_for_extruder_unlocked(const std::string& ext_name) const;

    /// get_tool_mapping() for a caller already holding mutex_.
    [[nodiscard]] std::vector<int> tool_mapping_unlocked() const;

    /**
     * @brief Lowest AFC tool whose lane feeds an AFC_extruder section, or -1.
     *
     * The tool a mounted head with no seated lane stands for: the same one
     * ToolState's head grouping falls back to. Caller must hold mutex_.
     */
    [[nodiscard]] int lowest_tool_on_extruder_unlocked(const std::string& ext_name) const;

    /**
     * @brief Apply a lane_data payload's records to the slots they name
     *
     * A record keyed by lane name applies to that lane; one keyed T(n) applies
     * through a firmware-asserted tool mapping, and the payload parks until one
     * exists. Caller must hold mutex_.
     */
    void apply_lane_data(const std::vector<afc::LaneDataRecord>& records);

    /**
     * @brief Detect AFC version by querying afc-install database namespace
     *
     * Queries Moonraker's database for the afc-install namespace which
     * contains version information. Sets afc_version_ and capability flags.
     */
    void detect_afc_version();

    /**
     * @brief Apply an afc-install database reply (sets version + capability flags)
     *
     * Split out from the RPC callback so the parse is testable without a live
     * client. Does not raise the version-warning modal or trigger the lane_data
     * query — the caller does both, keyed off the members this sets.
     *
     * @return true when a version string was found and applied
     */
    bool apply_afc_version_response(const nlohmann::json& response);

    /// Ask Klipper which commands AFC registered (printer.gcode.help). Commands
    /// AFC adds in Python never appear in the objects list, so this is how an
    /// action backed by one learns whether the installed AFC has it.
    void detect_afc_commands();

    /// Issue the one-shot unscoped query that check_afc_feature_level() needs.
    /// @param lane_object Full Klipper object name, e.g. "AFC_stepper lane1".
    void probe_feature_level(const std::string& lane_object);

    /// One-shot feature probe + upgrade advisory. Must be handed a COMPLETE lane
    /// object (see probe_feature_level), never a status frame.
    void check_afc_feature_level(const nlohmann::json& lane_status);

    /**
     * @brief Apply an AFC/lane_data database reply
     *
     * @return true when a lane_data object was found and parsed
     */
    bool apply_lane_data_response(const nlohmann::json& response);

    /**
     * @brief Apply one AFC_stepper / AFC_lane status object to its lane
     *
     * @param slot_index Registry slot index for this lane (from enclosing loop)
     * @param lane_name Lane identifier (e.g., "lane1"), used for logging and
     *                  lane_hub_routing_ keying
     * @param data The parsed lane object
     */
    void apply_lane_status(int slot_index, const std::string& lane_name,
                           const afc::LaneStatusDelta& data);

    /// Record one AFC_hub object's sensor and bowden length, and mirror the
    /// sensor onto the unit that owns the hub. @pre mutex_ held.
    void apply_hub(const std::string& hub_name, const afc::HubDelta& data);

    /**
     * @brief Accumulate one AFC_buffer object into buffer_health_[buffer_name]
     *
     * Moonraker sends deltas, so absent fields leave the previous reading alone.
     * Then re-derives the unit-level view via apply_buffer_health_to_units(); a
     * buffer sits between hub and toolhead, so its health belongs to the unit,
     * not to a slot. @pre mutex_ held.
     */
    void apply_buffer(const std::string& buffer_name, const afc::BufferDelta& data);

    /**
     * @brief Re-attach every known buffer's health to the unit that owns its lanes.
     *
     * Derives AmsUnit::buffer_health from buffer_health_ + buffer_lane_names_ rather
     * than mutating a unit in place, so the reading survives reorganize_slots()
     * rebuilding the unit vector and lands on the right unit once the multi-unit
     * layout exists. Buffers whose lanes resolve to no unit yet are simply skipped —
     * the next call picks them up.
     *
     * @pre mutex_ must be held by caller.
     */
    void apply_buffer_health_to_units();

    /// Record the OpenAMS sensor readings a frame carried and re-attach them to
    /// their units. Returns true when there was one. @pre mutex_ held.
    bool apply_oams_environment(const std::vector<afc::OamsEnvironmentReading>& readings);

    /// Attach oams_env_ to the OpenAMS unit each reading belongs to, re-derived
    /// like buffer health because reorganize_slots() rebuilds every AmsUnit.
    /// @pre mutex_ held.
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

    /// False only when configfile has answered and no AFC_extruder section
    /// named, or resolving to, @p klipper_name sets `toolchanger_unit`. AFC_SELECT_TOOL on such a
    /// head logs an error and returns ok without moving, so the operation sits in SELECTING
    /// until its timeout. @pre mutex_ held.
    [[nodiscard]] bool head_is_mountable_locked(const std::string& klipper_name) const;

    /// Has AFC registered T@p tool_number? A T number is a lane's, not a
    /// position: AFC registers T<n> for every tool in every lane's map (the
    /// extras of a multi-tool lane included), so lane4 may run T7 on a
    /// four-lane unit, and SET_MAP and T<n> both refuse an unregistered one.
    /// Until AFC has published its registered set, true for a tool below the
    /// lane count or listed in a lane's map.
    /// @pre mutex_ held.
    [[nodiscard]] bool tool_registered_locked(int tool_number) const;

    /// The lane whose map lists T@p tool_number, or -1. @pre mutex_ held.
    [[nodiscard]] int lane_carrying_tool_locked(int tool_number) const;

    /// Commit a configfile.settings answer (UI thread, takes mutex_).
    void apply_configfile_topology(ConfigfileTopology topo);

    /**
     * @brief Apply one AFC_extruder object: toolhead sensors, tool state, and
     *        the lane it holds when it is the active tool
     *
     * @param ext_name Klipper extruder name (e.g. "extruder", "extruder1")
     * @param swap_in_flight A toolchange is under way: no lane is elected from the head
     */
    void apply_extruder_object(const std::string& ext_name, bool swap_in_flight,
                               const afc::ExtruderObjectDelta& data);

    /**
     * @brief Apply a unit-level Klipper object (AFC_BoxTurtle, AFC_OpenAMS)
     *
     * Stores its lanes, extruders, hubs and buffers, re-derives the unit's
     * topology, and reorganizes once every unit has lanes.
     */
    void apply_unit_object(AfcUnitInfo& unit_info, const afc::UnitObjectDelta& data);

    /// Derive one unit's topology from its lists, the lanes' hub routing and
    /// the printer's extruder count.
    void refresh_unit_topology(AfcUnitInfo& unit_info);

    /// Re-derive every unit that has lanes; for a change in a lane's hub routing
    /// or the printer's extruder count, which no unit object re-announces.
    void refresh_all_unit_topologies();

    /// Whether a unit object already applied lists this lane.
    [[nodiscard]] bool lane_in_applied_unit(const std::string& lane_name) const;

    /// rebuild_unit_map_from_klipper() once every known unit has lanes.
    void rebuild_unit_map_when_complete();

    /**
     * @brief Rebuild unit_lane_map_ from unit_infos_ and reorganize slots
     *
     * Called after all unit-level objects have been parsed. Rebuilds the
     * unit-to-lane mapping from unit_infos_ and triggers reorganize_slots().
     */
    void rebuild_unit_map_from_klipper();

    /**
     * @brief Initialize slot structures based on discovered lanes
     *
     * Called when we first receive lane data to create the correct
     * number of SlotInfo entries.
     *
     * @param lane_names Vector of lane name strings (from AFC discovery)
     */
    void initialize_slots(const std::vector<std::string>& lane_names);

    /**
     * @brief Derive current_slot / filament_loaded from carriage mount state.
     *
     * The single authority for machines that have a carriage, run once at the
     * end of a status frame so it settles whatever the individual parsers
     * negotiated among themselves. No-op when mount_state is UNKNOWN, which is
     * every backend without a toolchanger.
     *
     * Exists because the per-parser writes are each guarded by
     * `current_slot < 0`, which made the FIRST writer permanent: on a
     * toolchanger a parked toolhead's lane was elected and then never released,
     * so the UI named a slot no source claimed (#1229). Deliberately
     * unconditional — a guard here would reintroduce the latch.
     *
     * Caller must hold mutex_.
     */
    /// @param afc_stated_unloaded The AFC object said nothing is at the toolhead
    ///        THIS frame. The carriage still decides which tool is current; it
    ///        does not get to elect a slot AFC just said holds nothing.
    void apply_mount_state(bool extruder_set_active_slot, bool afc_stated_unloaded);

    /**
     * @brief Reorganize slots into multi-unit structure using unit_lane_map_
     *
     * When AFC reports multiple units with per-unit lane assignments,
     * this method rebuilds system_info_.units to reflect the actual
     * multi-unit hardware topology. Preserves existing slot data
     * (colors, materials, etc.) during reorganization.
     *
     * Called from apply_afc_state() when unit_lane_map_ is populated
     * and slots are already initialized.
     */
    void reorganize_slots();

    /// The one place the slot registry reorders. Lays the lanes out as
    /// @p unit_lanes lists them and re-resolves every slot index system_info_
    /// holds by its lane's name. Caller holds mutex_.
    void reorder_slots_by_name_unlocked(
        const std::vector<std::pair<std::string, std::vector<std::string>>>& unit_lanes);

    /// Re-derive each unit's has_toolhead_sensor from extruder_sensor_fitted_
    /// and the extruders its unit status and lanes name. Returns true when any
    /// unit's flag changed. @pre mutex_ held.
    bool refresh_unit_toolhead_sensors_unlocked();

    /**
     * @brief Compute filament segment from sensor states (no locking)
     *
     * Internal helper called from locked contexts to avoid deadlock.
     * Uses slots_ sensors, hub_sensors_, and the toolhead sensors of the head
     * the current lane feeds (extruder_sensors_for_lane_unlocked()).
     *
     * @return PathSegment indicating filament position
     */
    [[nodiscard]] PathSegment compute_filament_segment_unlocked() const;

    /// Toolhead sensors of the head @p lane_name runs through: the extruder the
    /// lane feeds; else (no lane, or one naming no extruder) the head on the
    /// carriage; else the only head of a single-extruder machine. nullptr when
    /// the lane's head has not reported, when several heads exist and none is
    /// attributable, or when none has reported.
    /// Every per-head toolhead decision goes through here. Caller holds mutex_.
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

    /**
     * @brief A hub sensor reads filament that no loaded lane accounts for
     *
     * Only while AFC is idle with no eject queued and no bypass engaged: during
     * an operation the strand is passing through. AFC refuses every load with
     * "Hub not clear" until the hub is cleared. Must be called with mutex_ held.
     */
    [[nodiscard]] bool hub_holds_unowned_strand_locked() const;
    /// The hub AFC would refuse a load through right now: its sensor reads filament, a lane
    /// routed through it is not direct, and no lane through it is seated. AFC.py TOOL_LOAD
    /// refuses with "Hub not clear" on `hub_obj.state and not is_direct_hub()`. Empty when
    /// none, or when not idle_for_strand_fault_locked(). Must be called with mutex_ held.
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

    /// Set @p unit's hub sensor fields from hub_sensors_ through the hubs its unit
    /// object lists, else a hub named after it. Leaves them alone when neither
    /// names one. Must be called with mutex_ held.
    void apply_unit_hub_sensor_locked(AmsUnit& unit) const;

    /**
     * @brief Reduce the parsed unit roster to one system-wide topology (no locking)
     *
     * Internal helper called from locked contexts to avoid deadlock, since
     * get_unit_topology() holds mutex_ and falls back to the system answer.
     *
     * @return the units' shared topology, MIXED when they disagree, HUB when
     *         no unit objects have been parsed yet
     */
    [[nodiscard]] PathTopology compute_topology_unlocked() const;

    /// Whether the extruder is free of filament. Caller holds mutex_.
    /// Combines the physical toolhead sensors, AFC.current (current_load) and
    /// per-lane tool_loaded rather than system_info_.filament_loaded, which is
    /// derived from current_lane and so reads true for the whole of a toolchange.
    [[nodiscard]] bool toolhead_is_free_unlocked() const;

    /// Whether active_load_lane_ names a lane that still exists in slots_.
    /// Caller holds mutex_. Shared by can_recover_lane_position() and
    /// lane_recovery_is_attributed() so the recovery gate and the UI-facing
    /// attribution flag cannot drift apart on a stale lane name.
    [[nodiscard]] bool recovery_attribution_valid_unlocked() const;

    /// Build the applicable recovery actions for an AFC pause/jam, reading live
    /// toolhead state. Caller holds mutex_ (the base declares that contract;
    /// mutex_ is non-recursive, so this must not lock). Offers Unload only when
    /// the toolhead is loaded; Eject only when empty and a lane is selected.
    [[nodiscard]] std::vector<helix::RecoveryAction> build_recovery_actions() const override;

    /// build_recovery_actions() with @p lane as the selected lane. Caller holds mutex_.
    [[nodiscard]] std::vector<helix::RecoveryAction>
    recovery_actions_for_lane(const std::string& lane) const;

    /// The fault for AFC's "<lane> Hub not clear when trying to load" in @p detail:
    /// worded from the status (which lane's filament is in the hub), with Load and
    /// Resume, Eject for the lane in the hub, and Recover. nullopt for any other
    /// text. Caller holds mutex_.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    hub_blocked_event_locked(const std::string& detail) const;
    /// The slot whose filament sits in the hub @p loading_lane loads through, read
    /// from the status: the one lane through that hub AFC holds in the toolhead or
    /// places on the shared path, else the lane the toolhead last let go of. -1 when
    /// two lanes claim the path or nothing names one. Caller holds mutex_.
    [[nodiscard]] int hub_lane_blocking_locked(const std::string& loading_lane) const;

    /// current_error()'s event with @p cause as its detail (when non-empty) and
    /// @p lane as the lane to eject. Caller holds mutex_.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    fault_event_locked(const std::string& cause, const std::string& lane) const;

    /**
     * @brief Execute a G-code command with user-facing toast notifications
     *
     * Like execute_gcode() but shows a success or error toast when the
     * async Moonraker callback fires. Thread-safe (uses queue_update()).
     *
     * @param gcode The G-code command to execute
     * @param success_msg Toast message on success (empty = no toast)
     * @param error_prefix Toast prefix on error (shown as "prefix: error details")
     * @param on_success Runs on the WebSocket thread once the firmware accepts the command
     * @return AmsError indicating success or failure to queue command
     */
    virtual AmsError execute_gcode_notify(const std::string& gcode, const std::string& success_msg,
                                          const std::string& error_prefix,
                                          helix::SharedCallback<void()> on_success = nullptr);

    // Unified slot registry -- single source of truth for all slot-indexed state
    helix::printer::SlotRegistry slots_;

    // Pre-init storage for lane names from PrinterCapabilities discovery.
    // Consumed by initialize_slots() then cleared; after init use slots_.name_of().
    std::vector<std::string> discovered_lane_names_;

    // Unit-to-lane mapping (populated from AFC unit data)
    // Key: unit name, Value: lane names belonging to that unit
    std::unordered_map<std::string, std::vector<std::string>> unit_lane_map_;

    // Reported AFC version. DISPLAY AND DIAGNOSTICS ONLY — never gate behavior on
    // it. AFC removed the code that writes the afc-install namespace (its commit
    // 7d20db7, #451, 2025-06-16), so this is either "unknown" or a value frozen
    // before that date. Detect capabilities from the data instead.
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

    /// "AFC_stepper " or "AFC_lane ", learned from the first status frame that
    /// carries a lane. Only the prefix is learnable from a frame; the fields are
    /// not, because the subscription is field-scoped.
    std::string lane_object_prefix_;

    // Per-lane hub routing: lane_name → hub name ("direct" for direct lanes)
    std::unordered_map<std::string, std::string> lane_hub_routing_;
    /// An input to unit topology changed after its unit object was applied;
    /// handle_status() re-derives every unit once the frame's units are in.
    bool unit_topology_stale_ = false;

    // Lanes whose "map" field listed more than one tool (AFC virtual tools, #605)
    // — dedupes the "extras are not tracked" warning so it fires once per lane,
    // not once per status update.
    std::set<std::string> multi_tool_warned_lanes_;

    // lane_name → tool number AFC last reported in "current_map" (virtual tools,
    // #605). Remembered across updates because Moonraker sends deltas and the two
    // fields move independently: AFC_ADD_MAPPING sends "map" alone, a tool change
    // within a lane sends "current_map" alone. Without this, a map-only delta would
    // fall back to the lowest tool and yank the lane off the one AFC is driving.
    // Cleared when the lane is unmapped, and ignored whenever the tool is no longer
    // a member of a present "map".
    std::unordered_map<std::string, int> lane_current_tool_;

    /// Every tool each lane's present "map" lists. SlotRegistry keeps one tool
    /// per lane, so the extras of a multi-tool lane live only here.
    std::unordered_map<std::string, std::vector<int>> lane_map_tools_;

    // A lane_data payload keyed by T(n) (virtual-tools firmware, #832) that
    // arrived while no tool mapping could resolve its records. Kept whole and
    // replayed once apply_lane_status() lands a mapping, because
    // query_lane_data() is one-shot and never retried. Cleared (re-parked) by
    // the replay itself if records still resolve to nothing.
    std::optional<std::vector<afc::LaneDataRecord>> pending_tool_lane_data_;

    // Set at the end of the first status frame that mapped lanes; from then on
    // nothing parks and the parked payload is gone. A T(n) record describes the
    // lane that held T(n) when AFC wrote it, and AFC moves tools between lanes
    // (SET_MAP, print-start mapping). Replayed against a later mapping it paints
    // the tool's old lane onto its new one, and the lane's own status frame,
    // which carries the same identity fields, never restates them to correct it.
    // Reset with the registry in initialize_slots().
    bool lane_data_parking_closed_ = false;

    // Lanes whose tool mapping the FIRMWARE asserted via a lane "map" field.
    // initialize_slots() seeds a 1:1 identity placeholder, and a T(n)-keyed
    // lane_data join that trusted it could paint another lane's spool onto a
    // slot nothing corrects until a real map arrives. apply_lane_data() only
    // resolves tool keys through lanes in this set; everything else parks.
    // Keyed by lane name, so a unit reorder cannot move it onto another lane.
    // Reset with the registry in initialize_slots().
    std::set<std::string> firmware_mapped_lanes_;

    // The virtual-tools firmware renamed RESET_AFC_MAPPING → AFC_RESET_MAPPING
    // (#832) and deregistered the old name. Detected by key PRESENCE of
    // multiple_tool_mapping in the AFC status object — the value is the user's
    // opt-in to virtual tools and defaults false, so only presence is a version
    // signal.
    bool afc_reset_mapping_renamed_{false};

    // multiple_tool_mapping's VALUE: AFC's enable_multiple_mapping opt-in (#832).
    // On, SET_MAP adds the tool to the target lane and leaves that lane's other
    // tools and current_map alone, so a remap from here is refused rather than
    // sent as an edit that appears to do nothing.
    bool afc_multiple_tool_mapping_{false};

    // toolchanger.status reads "error": the carriage itself has faulted.
    bool toolchanger_error_{false};

    /// The firmware behind these objects picks each tool's lane at print time
    /// (toolchanger_addon::firmware_picks_lanes_at_print()), and its SET_MAP
    /// raises an error by design.
    std::atomic<bool> firmware_maps_tools_per_print_{false};

    // AFC state strings outside our known vocabulary — dedupes the schema-drift
    // warning so it fires once per distinct string, not once per status update.
    std::set<std::string> unknown_state_warned_;

    // Per-tool toolchanger state, keyed by AFC_extruder name (AFC v1.2.0 #768).
    std::unordered_map<std::string, AfcToolState> tool_states_;

    // Hub and toolhead sensors (from AFC_hub and AFC_extruder objects)
    /// Per-lane sensor readings from the status lanes section, keyed by lane
    /// name so they survive a registry reorganize with their lane. Cleared by
    /// initialize_slots() together with the registry it mirrors.
    std::unordered_map<std::string, AfcLaneSensors> lane_sensors_;
    std::unordered_map<std::string, bool> hub_sensors_; ///< Per-hub sensor state, keyed by hub name
    /// When the hub reading a strand no lane owns (stranded_hub_locked()) began, and the one-shot
    /// that republishes state once it has held kHubStrandHold.
    std::optional<std::chrono::steady_clock::time_point> hub_strand_since_;
    helix::ui::LvglTimerGuard hub_strand_timer_;
    /// A lane motor stages a spool inserted at its prep sensor until its load sensor reads, AFC
    /// publishing nothing about the move (AFC_lane prep callback, unit prep_load()); a staging
    /// that outlasts this has stopped. The one-shot republishes state when the window ends.
    static constexpr std::chrono::milliseconds kPrepStagingWindow{20000};
    bool lanes_seen_ = false; ///< A status frame has been read with the lanes known
    helix::ui::LvglTimerGuard prep_staging_timer_;
    /// Arms the one-shot for the earliest staging window still open, if any. Caller holds
    /// mutex_.
    void arm_prep_staging_timer_locked();
    /// When @p lane_name's lane motor stops staging the spool at its prep sensor, nullopt when
    /// it is not staging one: a lane-motor lane with prep up, load down and no error, from the
    /// prep rise for kPrepStagingWindow. Caller holds mutex_.
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    prep_staging_ends_locked(const std::string& lane_name) const;
    /// Re-weighs the strand faults when a print stops holding the machine, which no AFC frame
    /// need follow. Main thread.
    ::ObserverGuard print_lifecycle_observer_;
    static constexpr std::chrono::milliseconds kHubStrandHold{2000};
    /// Per-extruder toolhead sensors + the lane each names as loaded, keyed by
    /// AFC_extruder name. The only record of the toolhead sensors: a decision
    /// about one head reads it through extruder_sensors_for_lane_unlocked(), a
    /// machine-wide one through toolhead_sensor_reads_locked().
    std::unordered_map<std::string, AfcExtruderSensors> extruder_sensors_;

    /// Lane AFC currently names as active, verbatim from AFC.current_load or
    /// AFC.current_lane; empty when AFC names neither. Distinct from
    /// system_info_.current_slot, which is derived from several sources and may
    /// be stale. Used only to attribute the shared hub sensor to a lane.
    std::string active_load_lane_;

    /// Lane AFC reports as gripped by the extruder, verbatim from
    /// AFC.current_load (= AFC.current, maintained by set_loaded() /
    /// set_unloaded()); empty when none. Narrower than active_load_lane_ above,
    /// which prefers AFC.current_lane (= AFC.current_loading) and so names the
    /// lane a toolchange is WORKING ON whether or not it reached the toolhead.
    /// Used by toolhead_is_free_unlocked() to mirror upstream's own guard.
    std::string toolhead_lane_;
    /// The lane toolhead_lane_ named before it last changed: after a toolchange's
    /// unload, the lane whose filament went back through the hub.
    std::string previous_toolhead_lane_;

    /// Remaining AFC_CLEAR_MESSAGE sends allowed for the in-flight clear_fault().
    /// printer.AFC.message is a FIFO head and each clear pops one entry, so a
    /// single send leaves the next queued error on screen. Armed by clear_fault(),
    /// spent one per status delta that still carries a message. Hitting zero is
    /// the abnormal exit — see kMessageDrainMaxClears.
    int message_drain_budget_ = 0;

    /// Set by apply_afc_state() while holding mutex_; consumed by
    /// handle_status() after the lock is released. apply_afc_state() must
    /// never send gcode itself — same reason deferred_error_event exists.
    bool message_drain_pending_ = false;

    /// When the current drain arm expires. printer.AFC.message is a delta field:
    /// if the queue was already empty at clear_fault() time, no later delta will
    /// carry `message` at all, so the empty-message disarm never fires and the
    /// budget would otherwise persist indefinitely — silently popping the user's
    /// next unrelated error. A wall-clock bound is what "window" actually means.
    std::chrono::steady_clock::time_point message_drain_deadline_{};

    /// Runaway guard, NOT the expected stopping point. The drain terminates on
    /// an empty `AFC.message.message` (apply_afc_state()) or on the wall-clock
    /// deadline above; this cap only stops a fault that re-enqueues as fast as
    /// we pop from spinning. Overshoot is safe — clearing an empty queue is a
    /// no-op.
    ///
    /// Sized off observed queue depth, not off one fault. Every
    /// AFC_logger.error() and .warning() call appends an entry (one per call —
    /// the per-line loop in AFC_logger.py writes the log file, not the queue,
    /// verified against the add-on source 2026-07-29), and nothing pops them
    /// implicitly: reset_failure() and AFC_RESUME both leave message_queue
    /// untouched. Entries therefore accumulate across a whole session — one
    /// real failure reached depth 4 with a per-print-start SET_AFC_TOOLCHANGES
    /// deprecation warning sitting at the head, hiding the actionable error
    /// behind it. A cap of two stopped mid-queue and left the residue to
    /// surface as the next session's stale error (#1186).
    ///
    /// The cost of a larger cap is bounded by the deadline, not by this number.
    /// The re-arm check cannot distinguish a backlogged message from one
    /// generated *after* the clear — AFC exposes only the queue head via
    /// _get_message(clear=False) — so an error raised by the caller's own
    /// follow-up action (the sidebar sends AFC_RESET right after clear_fault())
    /// can be swallowed unseen anywhere inside the 5 s window.
    static constexpr int kMessageDrainMaxClears = 10;

    /// Sends one queued AFC_CLEAR_MESSAGE if the drain is armed and a message is
    /// still present. Must be called WITHOUT mutex_ held.
    void maybe_drain_message_queue();

    /// Lane whose AFC_LANE_RESET is in flight, and the notify_gcode_response
    /// handler watching its console; both empty when none. Guarded by mutex_.
    std::string lane_reset_in_flight_;
    std::string lane_reset_handler_;

    /// Lanes AFC still reports as `status: Error` whose error clear_fault()
    /// acknowledged. RESET_FAILURE never touches a lane's status, so without
    /// this the lane keeps its error marking after the clear. A lane leaves the
    /// set when AFC publishes another status for it or raises a new error.
    /// Guarded by mutex_.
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

    /// Settles an AFC_LANE_RESET of @p lane: clears the fault when the console
    /// reported success and AFC still names @p lane in its error state. Main
    /// thread, mutex_ not held.
    void finish_lane_reset(const std::string& lane, bool reported_success);

    /// AFC's success line for AFC_LANE_RESET, as notify_gcode_response carries
    /// it: "// <lane> reset to hub, ...". The failure lines quote the lane
    /// ("!! '<lane>' failed to reset to hub").
    [[nodiscard]] static bool is_lane_reset_success_line(const std::string& line,
                                                         const std::string& lane);

    // Global state
    bool error_state_{false};       ///< AFC error state
    bool bypass_active_{false};     ///< Bypass mode active (external spool)
    bool afc_quiet_mode_{false};    ///< AFC quiet mode state
    bool afc_led_state_{false};     ///< AFC LED state
    std::string current_lane_name_; ///< Currently active lane name
    // Two dedup trackers: last_error_msg_ prevents duplicate emit_event(kEventError),
    // last_seen_message_ prevents duplicate toast/notification display. Both reset
    // when the AFC message field clears.
    std::string last_error_msg_;
    std::string last_seen_message_;
    // The error text a PREVIOUS session already surfaced, seeded from
    // AfcMessageDedup at construction. AFC latches printer.AFC.message across
    // our restarts, so without it the latched text reads as new and re-toasts
    // at every connect. Single-use: spent on the first message this session
    // judges, so a later arrival of the same text is this session's own event.
    // Deliberately NOT last_seen_message_: the seed must only suppress error
    // treatment, never a warning that happens to share the text.
    std::string dedup_seed_;
    std::string last_message_type_;      ///< Type of last system message ("error", "warning", etc.)
    std::vector<std::string> hub_names_; ///< Discovered hub names
    std::vector<std::string> buffer_names_; ///< Discovered buffer names
    /// Each hub's afc_bowden_length, from its own status; a hub absent has not stated one.
    std::map<std::string, float> hub_bowden_lengths_;

    /// T-commands AFC has actually registered with Klipper (AFC.maps, v1.2.0+).
    /// Kept as a cross-check against the mapping we derive from each lane's
    /// `map` field: a lane claiming T3 that AFC never registered means the
    /// gcode we would send does not exist.
    std::vector<std::string> afc_tool_cmds_;

    /// Tool numbers already reported as unregistered — dedupes the cross-check
    /// warning so it fires once per tool, not once per status frame.
    std::set<int> tool_cmd_missing_warned_;

    /// Per-lane `remember_spool`: when true AFC keeps the lane's spool metadata
    /// across an eject instead of running clear_values(). Tells us whether the
    /// firmware or our own override store is the thing preserving identity.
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
    /// True on a toolchanger: an AFC_Toolchanger unit is configured, or a
    /// carriage has reported its mount state (toolchanger.status/tool_number,
    /// or AFC_extruder on_shuttle on a multi-extruder machine). Its heads dock,
    /// so a current tool of -1 means every head is parked. A single-toolhead
    /// AFC never reports a carriage and keeps -1 meaning "no lane loaded".
    /// Set by refresh_carriage_can_be_empty_locked().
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
    /// The ACE unit @p lane_name draws from, with its 0-based ACE slot in @p slot; null where the
    /// lane is in no ACE unit. An ACE lane's slot is the one its `lane` index names, the unit's
    /// lane order standing in until the lane has published it. Caller holds mutex_.
    [[nodiscard]] const AfcAceUnit* ace_slot_of_locked(const std::string& lane_name,
                                                       int& slot) const;
    /// Each lane's LaneMotion from its status and its ACE's action; true when one changed.
    /// Caller holds mutex_.
    bool refresh_lane_motion_locked();

    /// The ACE unit behind @p unit, or nullptr. Caller holds mutex_.
    [[nodiscard]] const AfcAceUnit* ace_unit_locked(int unit) const;

    /// What AFC itself has said about a lane, per observation source, built up
    /// field by field across status frames and keyed by lane name the way the
    /// two maps above are - a lane keeps its name when reorganize_slots()
    /// moves its index.
    ///
    /// A status frame is a Moonraker delta and a lane record is written whole,
    /// so a record assembled from one frame alone narrows the lane to whatever
    /// that frame happened to mention: a frame carrying only `status` would
    /// erase the lane's identity, and one carrying only `color` would drop its
    /// material. SlotInfo cannot stand in for this, because
    /// apply_resolved_lane() folds the user's own declarations into it and
    /// those are not readings.
    /// Nothing writes an override here, so what this holds is firmware's word
    /// by construction.
    struct LaneFirmwareReadings {
        ams::Observation cache{ams::ObservationSource::Firmware};
        ams::Observation metered{ams::ObservationSource::Metered};
    };
    std::unordered_map<std::string, LaneFirmwareReadings> lane_firmware_readings_;

    /// Apply the identity fields a lane record carries to @p slot and to
    /// firmware's account of the lane, the same way for both lane surfaces.
    /// @pre mutex_ held.
    static void apply_lane_identity(SlotInfo& slot, LaneFirmwareReadings& firmware,
                                    const afc::LaneIdentity& identity);
    /// Lanes last seen on each buffer, keyed by buffer name. AFC's buffer status
    /// arrives as a Moonraker delta, so a frame that changes only `state` omits
    /// `lanes` — without this cache the health update could not be routed to a
    /// unit and would be dropped.
    std::unordered_map<std::string, std::vector<std::string>> buffer_lane_names_;

    /// What AFC last reported for each buffer, keyed by buffer name. This is the
    /// record; AmsUnit::buffer_health is a derived view of it. Accumulating into
    /// the unit instead would be wrong twice over: reorganize_slots() rebuilds every
    /// AmsUnit from scratch, so the reading would survive only until the next frame
    /// carrying a unit object, and on a multi-unit rig whose layout was not built
    /// yet every buffer would resolve to unit 0 and read-modify-write the previous
    /// buffer's fields.
    std::unordered_map<std::string, BufferHealth> buffer_health_;

    /// Unit index each buffer was last attached to (-1 = unresolved), so the
    /// attribution can be logged when it CHANGES rather than on every
    /// re-derivation. apply_buffer_health_to_units() runs on every status frame
    /// that carries a buffer or a unit object; logging unconditionally there put
    /// 75 extra lines into a five-unit rig's log for one three-frame replay.
    std::unordered_map<std::string, int> buffer_unit_attribution_;

    // Multi-extruder (toolchanger) state
    int num_extruders_{1}; ///< Number of extruders (1 = standard, 2+ = toolchanger)
    std::vector<AfcExtruderInfo>
        extruders_; ///< Per-extruder info (populated from system.extruders)

    // Unit-level info from flat string units and unit Klipper objects
    std::vector<AfcUnitInfo> unit_infos_; ///< Parsed from flat string "Type Name" units

    /// AFC_extruder SECTION names from the top-level AFC.extruders array, e.g.
    /// {"extruder", "extruder1", …} on a stock config and {"e0", "e1", …} on a
    /// renamed one. These are Klipper object keys ("AFC_extruder " + name) and
    /// G-code mux keys, NOT Klipper extruder names — go through
    /// klipper_extruder_name_unlocked() before deriving a tool number.
    std::vector<std::string> extruder_names_;
    /// One head per AFC extruder, by Klipper extruder number, then name.
    struct AfcHead {
        std::string section; ///< AFC_extruder section name
        std::string klipper; ///< the Klipper extruder it drives
    };
    std::vector<AfcHead> heads_;

    /// AFC_extruder SECTION name -> Klipper extruder name, read from
    /// configfile.settings["afc_extruder <section>"]["extruder_name"]. Empty
    /// until query_afc_configfile_topology() answers, and stays empty on a
    /// printer whose config Moonraker will not serve.
    std::unordered_map<std::string, std::string> extruder_klipper_names_;

    /// True once configfile.settings has actually been read, whatever it held.
    /// Distinguishes "this section has no extruder_name" from "we have not
    /// looked yet" — an empty extruder_klipper_names_ means both, and only the
    /// first justifies telling the user their config is missing something.
    bool configfile_answered_{false};
    /// From the AFC_extruder pins in configfile, keyed by lowercased section
    /// suffix; empty until it answers, and units report a toolhead sensor
    /// meanwhile.
    std::unordered_map<std::string, bool> extruder_sensor_fitted_;
    /// ConfigfileTopology::toolchanger_extruders; empty until configfile answers.
    std::set<std::string> toolchanger_extruder_sections_;
    /// ConfigfileTopology::long_move_speeds; empty until configfile answers.
    std::unordered_map<std::string, afc::LongMoveSpeed> long_move_speeds_;
    /// Counts each lane's edits, so an answer that comes late names the edit it is for.
    std::unordered_map<int, uint64_t> lane_edits_;
    /// Undo edit number @p edit of a lane, one of whose commands Klipper refused: its record
    /// goes back to @p record_before and its pending edit is withdrawn. Nothing once a newer
    /// edit stands. Caller must not hold mutex_.
    void take_back_edit(int slot_index, uint64_t edit,
                        const std::optional<ams::FilamentSlotOverride>& record_before,
                        const std::string& reason);
    /// Settings AFC takes at runtime and publishes nowhere, by device action id, as last sent.
    /// A Klipper restart puts AFC back on its config, and drops them.
    std::map<std::string, std::any> runtime_settings_;
    /// Send @p commands and show @p value for @p action_id from then on; a refused command
    /// puts the previous value back. Caller must not hold mutex_.
    AmsError send_runtime_setting(const std::string& action_id, const std::any& value,
                                  const std::vector<std::string>& commands);
    /// Each slot's configured long move speed; empty unless every lane has one.
    /// Caller holds mutex_.
    [[nodiscard]] std::vector<afc::LongMoveSpeed> lane_long_move_speeds_locked() const;

    /// Section names already reported as unresolvable — dedupes the warning so
    /// it fires once per extruder, not once per status frame.
    mutable std::set<std::string> extruder_tool_index_warned_;

    /// Heads already reported as off the toolchanger, so a mount warns once
    /// per head rather than on every tool change.
    std::set<std::string> unmountable_head_warned_;

    // Per-extruder toolhead LED state (for multi-extruder mode)
    std::unordered_map<int, bool> toolhead_led_state_; ///< tool_index → LED on/off

    // Path visualization state
    PathSegment error_segment_{PathSegment::NONE}; ///< Inferred error location

    // helix::Config file managers (lazy-loaded on first device action access)
    std::unique_ptr<AfcConfigManager> afc_config_; ///< AFC/AFC.cfg
    /// The other AFC/*.cfg files by path. AFC's installer writes a unit's [AFC_hub] section
    /// into the unit's own file (AFC/AFC_Turtle_1.cfg), not into AFC.cfg.
    std::map<std::string, std::unique_ptr<AfcConfigManager>> unit_configs_;
    /// The listing of AFC/ that names unit_configs_: Missing without an AFC/ directory.
    AfcConfigManager::LoadState unit_listing_state_{AfcConfigManager::LoadState::Pending};
    std::atomic<bool> configs_loading_{false}; ///< Currently loading config files
    std::atomic<bool> configs_loaded_{
        false}; ///< helix::Config files have been loaded (acquire/release barrier)

    /// Load AFC config files from printer
    void load_afc_configs();

    /// List AFC/ and load every unit file in it; @p done runs once on the main thread when
    /// the listing and each load have finished. A failed listing is retried once.
    void load_afc_unit_configs(std::function<void()> done, int retries_left = 1);

    /// The loaded file Klipper takes [AFC_hub @p hub]'s @p key from, and that section's name.
    /// Klipper reads [include AFC/*.cfg] in sorted order and a later value wins, so this is the
    /// last file in that order whose section sets the key, else the last holding the section.
    /// An empty @p key asks only for a file holding the section; an empty @p hub means the
    /// first hub section in that order.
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

    /// Whether a fetch that could set the hub failed for a reason other than absence: the AFC/
    /// listing or any unit file (a later file overrides what was found), or AFC.cfg when no
    /// loaded file has the hub (@p hub_found false).
    [[nodiscard]] bool hub_config_fetch_failed(bool hub_found) const;

    /// Write config-backed setting @p action_id to the file that holds it: nothing when the
    /// file already has @p value, a toast when the write fails or waits for a restart.
    AmsError write_config_setting(const std::string& action_id, const std::any& value);

    /// Detect tip method (cut vs tip-form) from loaded AFC config.
    /// Temporary: will be replaced by direct Moonraker status query when AFC
    /// exposes tool_cut/form_tip in get_status().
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
    /// The toolhead cut and tip forming TOOL_UNLOAD runs: a runtime switch, else what Klipper
    /// read (configfile.settings), else AFC.cfg; both off until one of them answers.
    /// Must be called with mutex_ held.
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
    /// Whether a job held the machine at the last lifecycle change, so the end of a
    /// print fetches the statistics it changed, once.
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
    /// The [AFC] flags that decide which toolhead service macros a load runs
    /// (do_poop_kick_wipe). Unset until AFC.cfg has loaded (all steps show); once loaded, a key it
    /// omits is off, as in AFC.
    struct ServiceStepConfig {
        bool poop = true;
        bool wipe = true;
        bool kick = true;
    };
    std::optional<ServiceStepConfig> service_step_config_;
    /// Each hub's `cut` from its AFC_hub status object.
    std::unordered_map<std::string, bool> hub_cut_;

    // LANE_UNLOAD serialization
    //
    // Firing several LANE_UNLOAD macros back-to-back overlaps their lane LED
    // animations and stepper steps on AFC's MCU (Turtle_1), which contributed
    // to Klippy "Timer too close" shutdowns when a user tapped Eject on
    // multiple lanes in quick succession. We instead queue eject requests and
    // run them one at a time — when the in-flight LANE_UNLOAD completes
    // (Moonraker fires our success/error callback), we pop the next from the
    // queue and dispatch it.
    std::mutex eject_queue_mutex_;
    std::deque<std::string> pending_eject_lanes_;
    bool eject_in_flight_{false};

    /// Queue or immediately fire a LANE_UNLOAD for the given lane. Returns
    /// success on enqueue — the caller does not need to re-issue if a previous
    /// eject is still running.
    AmsError enqueue_lane_unload(const std::string& lane_name);

    /// Publish the eject queue as AmsSystemInfo::hidden_operation, and emit
    /// a state change when it flips. Takes mutex_; call without it held.
    void set_eject_queue_running(bool running);
    /// Publish the lane the eject queue is working as AmsSystemInfo::operation_working_slot
    /// (empty: none), and emit EVENT_STATE_CHANGED when it moves.
    void set_ejecting_lane(const std::string& lane_name);

  protected:
    /// Dispatch a LANE_UNLOAD via api_->execute_gcode with completion callbacks
    /// that drain the queue. Caller must have set eject_in_flight_ = true.
    /// Virtual + protected so tests can override (api_ is null in unit tests).
    virtual void dispatch_lane_unload(const std::string& lane_name);

    /// Called from the gcode-completion callback (success or error). Pops the
    /// next queued eject (if any) and dispatches it; otherwise clears the
    /// in-flight flag. Protected so test overrides of dispatch_lane_unload can
    /// signal completion.
    void on_lane_unload_done();
};

} // namespace helix
