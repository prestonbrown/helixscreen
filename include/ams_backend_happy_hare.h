// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_clog_detection.h"
#include "ams_dryer.h"
#include "ams_environment_zone.h"
#include "ams_firmware_prompt_dedup.h"
#include "ams_gate_selector.h"
#include "ams_loaded_lane_key.h"
#include "ams_next_spool.h"
#include "ams_path_sensors.h"
#include "ams_skew_support.h"
#include "ams_statistics_source.h"
#include "ams_subscription_backend.h"
#include "ams_unit_link.h"
#include "async_lifetime_guard.h"
#include "error_event.h"
#include "filament_slot_override_store.h"
#include "happy_hare_status_parse.h"
#include "lane_observation.h"
#include "slot_registry.h"

#include <ctime>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

namespace helix {

/// A drying cycle as MMU_HEATER's console report described it.
struct ReportedDryCycle {
    happy_hare::DryingReport report;
    std::time_t end_epoch = 0; ///< wall-clock end from the report's time left, 0 = none
    /// A drying_state frame has shown its gates drying; until then a frame from before
    /// the start must not read as the cycle ending.
    bool seen_live = false;
};

class HappyHareTestAccess;

/**
 * @file ams_backend_happy_hare.h
 * @brief Happy Hare MMU backend implementation
 *
 * Implements the AmsBackend interface for Happy Hare MMU systems.
 * Communicates with Moonraker to control the MMU via G-code commands
 * and receives state updates via printer.mmu.* subscriptions.
 *
 * Happy Hare Moonraker Variables:
 * - printer.mmu.gate       (int): Current gate (-1=none, -2=bypass)
 * - printer.mmu.tool       (int): Current tool
 * - printer.mmu.filament   (string): "Loaded" or "Unloaded"
 * - printer.mmu.action     (string): "Idle", "Loading", etc.
 * - printer.mmu.gate_status (array[int]): -1=unknown, 0=empty, 1=available, 2=from_buffer
 * - printer.mmu.gate_color_rgb (array[int]): RGB values like 0xFF0000
 * - printer.mmu.gate_material (array[string]): "PLA", "PETG", etc.
 *
 * G-code Commands:
 * - MMU_LOAD GATE={n}   - Load filament from specified gate
 * - MMU_UNLOAD          - Unload current filament
 * - MMU_SELECT GATE={n} - Select gate without loading
 * - T{n}                - Tool change (unload + load)
 * - MMU_HOME            - Home the selector
 * - MMU_RECOVER         - Attempt error recovery
 */
/**
 * @brief Pre-gate filament sensor readings for one gate, from printer.mmu.sensors
 * or the gate's own `filament_switch_sensor mmu_entry_<N>` object
 *
 * Kept beside the registry slots rather than inside SlotEntry so the registry
 * stays free of any one backend's sensor vocabulary. Keyed by global gate
 * index like overrides_; initialize_slots() clears it with the registry.
 */
struct HappyHareGateSensor {
    bool has_pre_gate_sensor = false; ///< Whether any frame ever reported this gate's sensor
    bool pre_gate_triggered = false;  ///< Filament detected at the pre-gate position
    /// The sensor object's own fields, which arrive in independent deltas;
    /// pre_gate_triggered is detected while enabled.
    bool object_detected = false;
    bool object_enabled = true;
};

class AmsBackendHappyHare : public AmsSubscriptionBackend,
                            public helix::ILoadedLaneKey,
                            public helix::IGateSelector,
                            public helix::IDryer,
                            public helix::IClogDetectionConfig,
#if HELIX_HAS_AMS_DEVICE_EXTRAS
                            public helix::INextSpoolAssign,
#endif
                            public helix::IFirmwarePromptDedup,
#if HELIX_HAS_PATH_SENSORS
                            public helix::IPathSensors,
#endif
#if HELIX_HAS_AMS_STATISTICS
                            public helix::IAmsStatistics,
#endif
#if HELIX_HAS_PAUSE_COUNTDOWN
                            public helix::IPauseDeadlines,
#endif
                            public helix::IUnitLink,
                            public helix::ISkewSupport {
  public:
    [[nodiscard]] helix::ams::SkewSupport skew_support() const override;

    // PRIVATE namespace: lane_data belongs to the Happy Hare plugin, same as
    // AFC. See AmsBackendAfc for the full rationale. Listed in
    // private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-hh-overrides";

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ISkewSupport>()) {
            return static_cast<helix::ISkewSupport*>(this);
        }
        if (tag == helix::type_tag<helix::IGateSelector>()) {
            return static_cast<helix::IGateSelector*>(this);
        }
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(this);
        }
        if (tag == helix::type_tag<helix::IClogDetectionConfig>()) {
            return static_cast<helix::IClogDetectionConfig*>(this);
        }
        if (tag == helix::type_tag<helix::IFirmwarePromptDedup>()) {
            return static_cast<helix::IFirmwarePromptDedup*>(this);
        }
        if (tag == helix::type_tag<helix::IUnitLink>()) {
            return static_cast<helix::IUnitLink*>(this);
        }
#if HELIX_HAS_AMS_DEVICE_EXTRAS
        if (tag == helix::type_tag<helix::INextSpoolAssign>()) {
            return static_cast<helix::INextSpoolAssign*>(this);
        }
#endif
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
#if HELIX_HAS_PAUSE_COUNTDOWN
        if (tag == helix::type_tag<helix::IPauseDeadlines>()) {
            return static_cast<helix::IPauseDeadlines*>(this);
        }
#endif
        if (tag == helix::type_tag<helix::ILoadedLaneKey>()) {
            return static_cast<helix::ILoadedLaneKey*>(this);
        }
        return AmsSubscriptionBackend::capability(tag);
    }

    /**
     * @brief Construct Happy Hare backend
     *
     * @param api Pointer to IMoonrakerAPI (for sending G-code commands)
     * @param client Pointer to helix::IMoonrakerClient (for subscribing to updates)
     *
     * @note Both pointers must remain valid for the lifetime of this backend.
     */
    AmsBackendHappyHare(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    /// The gate number, which the mmu status names as `gate`.
    [[nodiscard]] std::string loaded_lane_key(int slot, int /*tool*/) const override {
        return std::to_string(slot);
    }
    ~AmsBackendHappyHare() override;

    /// The `mmu` fields this backend reads, as a `printer.objects.subscribe` objects map.
    /// The list is a strict allowlist: `nullptr` would make Klipper serialize every
    /// internal field on every notification. Empty unless @p hw detected Happy Hare.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    /**
     * @brief Bare filament-sensor names Happy Hare owns (no AMS keyword).
     *
     * extruder, toolhead, filament_tension, filament_compression. The
     * keyword-bearing sensors (mmu_gate / mmu_pre_gate_N / mmu_gear_N, and v4's
     * mmu_entry_N / mmu_exit_N) are caught by PrinterHardware's substring path,
     * not here. Static and
     * discovery-free; @p discovery is accepted for signature uniformity with
     * other backends. See AmsBackend::sensor_belongs_to_backend (#1054).
     */
    static bool owns_filament_sensor(const std::string& bare_name,
                                     const helix::PrinterDiscovery& discovery);

    /// Substrings of a lowercased sensor name that mark it as hardware Happy
    /// Hare drives (ERCF, TradRack, Prusa-style MMUs) whether or not Happy Hare
    /// was detected. See AmsBackend::sensor_name_names_filament_system.
    static constexpr const char* kSensorNameKeywords[] = {"mmu", "ercf", "trad", "happy", "hare"};

    // State queries
    [[nodiscard]] AmsSystemInfo get_system_info() const override;
    [[nodiscard]] AmsType get_type() const override;
    [[nodiscard]] bool manages_active_spool() const override;

    // Path visualization
    [[nodiscard]] int get_bowden_progress() const override {
        return bowden_progress_;
    }

    // IUnitLink: MMU ENABLE=0 refuses every command until MMU ENABLE=1.
    [[nodiscard]] AmsError link_refusal() const override;
    [[nodiscard]] bool unit_enable_offered() const override;
    AmsError enable_unit() override;
    [[nodiscard]] PathTopology get_topology() const override;
    [[nodiscard]] PathTopology get_unit_topology(int unit_index) const override;
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;
    [[nodiscard]] bool slot_has_prep_sensor(int slot_index) const override;

#if HELIX_HAS_PATH_SENSORS
    // Path sensors (IPathSensors): every sensor the `sensors` dict and Happy Hare's
    // `filament_switch_sensor` objects report, keyed by its v4 name.
    [[nodiscard]] std::vector<helix::PathSensor> path_sensors() const override;
    AmsError set_path_sensor_enabled(const std::string& id, bool enabled) override;
#endif

  protected:
    // Operations. Gated by AmsSubscriptionBackend's NVI wrapper.
    // select_slot_moves_toolhead stays false: MMU_SELECT drives the gate
    // selector and never touches the carriage.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;
    /// Load, unload and tool change: ensure_homed_then() with an error leg that
    /// emits kEventError, which ends an operation Happy Hare never reported.
    AmsError dispatch_filament_op(std::string cmd);
    /// The command that loads @p gate: MMU_LOAD for the selected gate, else
    /// T<n> for a tool mapped to it; nullopt when no tool maps to it. Caller
    /// holds mutex_.
    [[nodiscard]] std::optional<std::string> load_command_locked(int gate) const;
    /// The refusal for a gate load_command_locked() has no command for.
    [[nodiscard]] AmsError gate_feeds_no_tool(int gate) const;
    /// The reply to filament op @p op arrived: emit kEventOperationIgnored when
    /// the action never left IDLE in between. Happy Hare answers MMU_LOAD,
    /// MMU_UNLOAD and T<n> only when they finish, so an op it ran shows a busy
    /// action before its reply; any pre-op G28 comes and goes before this.
    void on_filament_op_answered(uint64_t op, const std::string& cmd);

  public:
    // Recovery
    AmsError recover() override;
    AmsError reset() override;
    AmsError clear_fault(int slot_index) override;
    AmsError recover_with_state(const RecoverStateRequest& request) override;
    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        t.supports_recover_with_state = true;
        t.supports_lane_preload = true;
        t.supports_gate_select = true;
        t.supports_gate_check = true;
        // MMU_EJECT on the selected gate runs an unload first.
        t.ejects_loaded_lane = true;
        // load_filament() sends T<n> for a gate the selector is not on, which
        // unloads the seated gate first.
        t.load_swaps_seated_lane = true;
        // reset() sends bare MMU_HOME. With no FORCE_UNLOAD parameter Happy Hare
        // takes its automatic-unload branch whenever filament_pos is not UNLOADED,
        // so the filament comes out of the toolhead before the selector homes.
        t.reset_moves_filament = true;
        // Happy Hare users have a console; the screen passes their command through
        // rather than synthesising a prerequisite operation they never asked for
        // (#1229).
        t.allows_implicit_chaining = false;
        // Live temp/target read from heater_generic via Moonraker subscriptions
        t.has_environment_sensors = true;
        // Happy Hare persists via MMU_GATE_MAP SPOOLID
        // Happy Hare publishes gate spool_id in mmu status
        t.printer_reports_spool_ids = true;
        // mmu.action stays Idle until MMU_LOAD/MMU_UNLOAD starts, and through
        // the UI's own preheat before it.
        t.holds_optimistic_action = true;
        // classify_error() raises the pause as a fault, and it fires while a job runs,
        // so the generic runout modal and the sensor-edge toast both stand down.
        t.raises_runout_fault = true;
        t.raises_runout_fault_during_job = true;
        t.lane_noun = helix::ui::LaneNoun::Gate;
        // A clear before the first frame sticks: the stored override and the
        // lane are cleared even for a gate not cached yet.
        t.clears_override_without_slot = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    /**
     * @brief The MMU_RECOVER line asserting @p request.
     *
     * Names only what the request knows: an unset gate is omitted, and an
     * unset loaded flag leaves LOADED off so HH detects it with its sensors.
     * BYPASS=1 replaces GATE; HH then forces tool and gate to bypass. Never
     * names TOOL: HH's tool branch remaps the tool onto the gate and rewrites
     * that gate's status, and with LOADED=0 wipes the gate's spool info.
     */
    [[nodiscard]] static std::string build_recover_command(const RecoverStateRequest& request);
    /// A gate the selector is not on loads through a tool mapped to it, so an
    /// unmapped one is refused.
    [[nodiscard]] AmsError can_load_lane(int slot_index) const override;
    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        return true;
    }
    /// A gate whose status Happy Hare has not checked offers no Eject until
    /// Check Slot finds out what it holds.
    [[nodiscard]] std::string eject_unavailable_reason(int slot_index) const override;
    /**
     * @brief Park a gate's filament ready for a later load (MMU_PRELOAD GATE=n).
     */
    AmsError preload_lane(int slot_index) override;
    /// gate_status 0: Happy Hare has the gate marked empty.
    [[nodiscard]] bool gate_marked_empty(int slot_index) const override;
    /**
     * @brief Mark an empty gate available again (MMU_GATE_MAP AVAILABLE=1).
     *
     * The way back Happy Hare's own error text names after a load that could
     * not pick filament up. Refused while printing; allowed while paused.
     */
    AmsError mark_gate_available(int slot_index) override;
    /// The MMU_GATE_MAP line that marks @p gate available. TEMP=0 keeps the
    /// gate's temperature: an omitted TEMP is default_extruder_temp.
    [[nodiscard]] static std::string mark_available_command(int gate);
    /**
     * @brief Move the selector to a gate without loading filament (MMU_SELECT).
     */
    AmsError select_gate(int slot_index) override;
    /**
     * @brief Jog the selector relative to the current gate (MMU_SELECT, clamped).
     */
    AmsError move_selector(int delta) override;
    [[nodiscard]] std::string reset_button_label() const override {
        return "Home";
    }
    /**
     * @brief Probe a single gate's sensor (MMU_CHECK_GATE GATE=n).
     */
    AmsError check_gate(int slot_index) override;
    /**
     * @brief Probe all gate sensors (MMU_CHECK_GATE, no params).
     */
    AmsError check_all_gates() override;

  protected:
    AmsError do_cancel() override;

  public:
    // Error-center: classify a pausing MMU fault into a recovery ErrorEvent.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;
    [[nodiscard]] bool duplicates_firmware_prompt(const std::string& title) const override;
    /// RESUME, MMU_UNLOCK and CANCEL_PRINT: the footer Happy Hare's pause dialog
    /// builds. Print-start macros can add others (MMU_ERROR_DIALOG BUTTONS=).
    [[nodiscard]] bool firmware_prompt_button_is_own(const std::string& gcode) const override;

    [[nodiscard]] std::vector<ToolchangePhase>
    toolchange_phase_template(StepOperationType op) const override;

    // Configuration
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;
    void clear_slot_override(int slot_index) override;
    /// From 4.2 the gate map holds the weights, so a metered weight goes there
    /// (MMU_GATE_MAP WEIGHT=) rather than to the extras record. Not in Spoolman
    /// pull mode, which refuses it, nor on a gate linked to a spool, whose
    /// weight is Spoolman's.
    void persist_slot_weight(int slot_index, float remaining_weight_g,
                             float total_weight_g) override;
    void on_lane_records_read_locked() override;
    /// On 4.2+, move each weight a pre-4.2 extras record holds into a gate-map
    /// slot that reads unknown, once per gate, and save the record without it.
    /// Waits for the version, a weights frame and a record read. Caller holds mutex_.
    void migrate_record_weights_locked();
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    /// can_set_tool_mapping() for a caller that holds mutex_.
    [[nodiscard]] AmsError can_set_tool_mapping_locked(int tool_number, int slot_index) const;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    // Bypass mode
    AmsError enable_bypass() override;
    AmsError disable_bypass() override;
    [[nodiscard]] bool is_bypass_active() const override;
    /// mmu.filament "Loaded" while mmu.gate names no gate (-1). Gate -2 is
    /// bypass — accounted there (the gate layer also silences under bypass).
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;

    // Endless Spool
    //
    // Group-based and settable at RUNTIME - not a config-file read. `mmu.
    // endless_spool_groups` gives one group id per gate and `MMU_ENDLESS_SPOOL
    // GROUPS=<csv>` rewrites the whole array, so a write is a Group edit that
    // can move other gates' relations. The array spans every unit's gates
    // (mmu_machine.num_gates), so a multi-unit rig edits like one unit.

    /// @note Takes `mutex_`; callers must NOT hold it.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /// @note Takes `mutex_`; callers must NOT hold it.
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;

    /**
     * @brief Reset all tool mappings to defaults
     *
     * Resets tool-to-gate mappings to 1:1 (T0->Gate0, T1->Gate1, etc.)
     * by iterating through all tools and calling set_tool_mapping().
     *
     * @return AmsError with result
     */
    AmsError reset_tool_mappings() override;

    /**
     * @brief Restore the endless-spool groups to their config defaults.
     *
     * Overrides the base's clear-every-slot loop because Happy Hare has a real
     * primitive: `MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1`.
     *
     * `ENABLE=1` is for v3, whose `cmd_MMU_ENDLESS_SPOOL` returns before
     * honouring `RESET` while endless spool is disabled; the reset then assigns
     * AND persists `default_endless_spool_enabled`, overwriting the momentary
     * enable. v4 handles `RESET` first and returns, so `ENABLE=1` is inert there.
     *
     * @note Holds no lock.
     */
    AmsError reset_endless_spool() override;

#if HELIX_HAS_TOOL_MAP_EDITOR
    /// default_ttg_map and default_endless_spool_groups from the configfile,
    /// each falling back to Happy Hare's own default (identity, every gate on
    /// its own) when the config leaves it empty or the wrong length.
    [[nodiscard]] std::optional<helix::printer::ToolMapState> tool_map_defaults() const override;
#endif // HELIX_HAS_TOOL_MAP_EDITOR
#if HELIX_HAS_AMS_STATISTICS
    // Statistics and counters (save_variables)
    [[nodiscard]] helix::AmsStatistics get_statistics() const override;
    AmsError reset_counter(const std::string& id) override;
#endif
#if HELIX_HAS_PAUSE_COUNTDOWN
    // Pause deadlines (printer.mmu, 4.3)
    [[nodiscard]] helix::PauseCountdown get_pause_countdown() const override;
#endif

    // Dryer support (v4 - KMS/EMU hardware with heaters)
    [[nodiscard]] DryerInfo get_dryer_info(int unit = 0) const override;
    [[nodiscard]] std::vector<helix::printer::EnvironmentZone>
    get_environment_zones(int unit = -1) const override;
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1, int unit = 0) override;
    /// v4 only: MMU_HEATER HUMIDITY= ends the cycle once the box reads at or below the target.
    AmsError start_drying_to_humidity(float temp_c, int duration_min, float humidity_pct,
                                      int fan_pct = -1, int unit = 0) override;
    AmsError stop_drying(int unit = 0) override;
    /// v4 per-gate heaters: GATES= names the selection, ROTATE=1 turns those spools.
    AmsError start_drying_request(const DryingRequest& request) override;
    /// v4 per-gate heaters: MMU_HEATER STOP=1 GATES= cancels only those gates.
    AmsError stop_drying_gates(int unit, const std::vector<int>& gates) override;
    AmsError update_drying(float temp_c = -1, int duration_min = -1, int fan_pct = -1,
                           int unit = 0) override;

    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::Native;
    }

    /// Happy Hare owns the tool-to-gate map (MMU_TTG_MAP) and get_tool_mapping()
    /// returns it.
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }

    /// Happy Hare publishes the complete ttg_map in printer.mmu status, so a
    /// restore can be confirmed against firmware truth rather than our own
    /// optimistic write (#1270). Cleaner than a per-lane echo: the whole map
    /// lands in one update, so there is no partial-match intermediate state.
    [[nodiscard]] bool reports_firmware_tool_mapping() const override {
        return true;
    }

    [[nodiscard]] uint64_t firmware_tool_mapping_generation() const override;

    // NOTE: has_per_slot_loaded_authority() is deliberately NOT overridden.
    // printer.mmu.gate and printer.mmu.filament are Happy Hare's own values,
    // parsed verbatim from one object into the aggregate pair, so the aggregate
    // rule already answers with firmware truth here — unlike AFC, whose
    // current_slot we derive from several sources. gate_status carries fill
    // state, not seating, so the per-gate LOADED stamp is derived FROM that
    // aggregate; believing it back would add staleness and would drop the
    // highlight on a gate that ran out (gate_status 0) while its filament is
    // still at the toolhead (prestonbrown/helixscreen#1199).

    /// MMU_TEST_CONFIG with the clog mode and, in manual mode, the length,
    /// named as the installed version takes them (happy_hare::param_name), on
    /// a unit with an encoder; nullopt when no unit has one on v4.
    [[nodiscard]] std::optional<std::string>
    clog_detection_mode_gcode(int mode, float det_length) const override;
    /// flowguard_encoder_max_motion from 3.42 on; nullopt before, where the
    /// length is the calibrated one the encoder reports live.
    [[nodiscard]] std::optional<float> clog_detection_length_setting() const override;

#if HELIX_HAS_AMS_DEVICE_EXTRAS
    // INextSpoolAssign: MMU_GATE_MAP NEXT_SPOOLID=, which Happy Hare refuses in
    // Spoolman pull mode. printer.mmu.pending_spool_id reports the pending one.
    [[nodiscard]] const char* next_spool_refusal() const override;
    AmsError assign_next_spool(int spool_id) override;
    [[nodiscard]] bool reports_pending_next_spool() const override {
        return true;
    }
#endif

    // Device Management
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

  protected:
    /**
     * @brief Transport for one endless-spool edge: `MMU_ENDLESS_SPOOL GROUPS=`.
     *
     * Rebuilds the whole gate->group array and joins @p slot_index to
     * @p backup_slot's group (or moves it to a fresh standalone group when
     * @p backup_slot is -1).
     *
     * Never sends `ENABLE=`: v3 ignores `GROUPS` while disabled, and the
     * capability's edits_need_enabled makes the base refuse there rather than
     * switch the feature on as a side effect. v4 stores `GROUPS` either way.
     *
     * @note Takes `mutex_` to build the CSV, releases it before the G-code send.
     */
    AmsError apply_endless_spool_backup(int slot_index, int backup_slot) override;

    /// MMU_ENDLESS_SPOOL ENABLE=0|1 QUIET=1.
    AmsError apply_endless_spool_enabled(bool enabled) override;

#if HELIX_HAS_TOOL_MAP_EDITOR
    /// One `MMU_TTG_MAP MAP=<gate per tool> QUIET=1`: HH's bulk remap, on 4.2
    /// and 4.3. It needs exactly one value per gate, which the tool table is.
    AmsError apply_tool_mapping_batch(const std::vector<int>& target) override;

    /// One `MMU_ENDLESS_SPOOL QUIET=1 GROUPS=<group per gate>`.
    AmsError apply_endless_spool_batch(const std::vector<int>& target) override;
#endif // HELIX_HAS_TOOL_MAP_EDITOR

    // Allow test helper access to private members
    /// Pre-gate sensor record for @p slot_index, or nullptr when the index is
    /// out of range or no frame ever reported the gate's sensor.
    const HappyHareGateSensor* gate_sensor(int slot_index) const;
    /// Pre-gate sensor record for @p slot_index, creating it on first write;
    /// nullptr only when the index is out of range.
    HappyHareGateSensor* gate_sensor_mut(int slot_index);

    friend class HappyHareTestAccess;

    // AmsSubscriptionBackend hooks
    void on_started() override;
    void on_stopping() override;
    /// The gate map holds the name on every version, the vendor on v4 and
    /// both weights from 4.2: the extras record keeps the rest.
    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) override {
        store.set_extras_fields(extras_fields_locked());
    }
    [[nodiscard]] helix::ams::ExtrasFields extras_fields_locked() const {
        helix::ams::ExtrasFields fields;
        fields.remaining_weight = !gate_map_holds_weights_locked();
        fields.total_weight = !gate_map_holds_weights_locked();
        fields.spool_name = false;
        fields.brand = !is_v4_locked();
        return fields;
    }
    /// Happy Hare 4.2 keeps each gate's remaining and initial weight in its
    /// gate map (MMU_GATE_MAP WEIGHT= / INITIAL_WEIGHT=).
    [[nodiscard]] bool gate_map_holds_weights_locked() const {
        return machine_layout_.since(happy_hare::kGateWeightsSince);
    }
    /// Re-point the store's extras fields once the layout names the version.
    /// Caller holds mutex_.
    void sync_extras_fields_locked() {
        if (override_store_) {
            override_store_->set_extras_fields(extras_fields_locked());
        }
    }
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS HappyHare]";
    }
    SlotInfo* cached_slot_locked(int slot_index) override;
    SlotInfo* identity_slot_locked(int slot_index) override;
    [[nodiscard]] const SlotInfo* slot_info_locked(int slot_index) const override {
        const auto* entry = slots_.get(slot_index);
        return entry ? &entry->info : nullptr;
    }

    /// The gate map states colour, material, the spool id and the gate name,
    /// and nothing else on the resolver-owned identity: brand, the catalog
    /// pick and the Spoolman vendor id come from the lane's records alone.
    /// Those are cleared before every paint (a gate's SlotInfo persists
    /// across frames), so a dropped record stops showing rather than living
    /// on in the struct - except a field the gate's override record carries,
    /// which takes that record's value: the gate map cannot hold brand or
    /// spool name at all, so the override is their only restating source. The
    /// gate name keeps its own value: gate_name owns colour_name and no lane
    /// record restates it.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;

  private:
    // User-attached slot identity (FilamentSlotOverrideStore)
    //
    // Happy Hare's gate map carries spool_id / material / colour, but not brand,
    // spool_name, total_weight_g, colour name or the Spoolman filament+vendor
    // ids. Those live only here.

    // The MMU_HEATER target for @p unit: UNIT= where unit_suffix_locked() needs
    // one, then " GATES=g0,g1,..." naming the unit's gates on multi-unit (EMU)
    // rigs. GATES is omitted for a single-unit MMU or unit<0, so HH defaults to
    // all non-empty gates. Caller holds mutex_.
    [[nodiscard]] std::string heater_suffix_locked(int unit) const;
    /// One heater target per command: @p unit's, or for unit<0 on a multi-unit
    /// v4, one per unit that has a heater. Locks mutex_.
    [[nodiscard]] std::vector<std::string> heater_targets_for_unit(int unit) const;
    /// One heater target per unit @p gates fall in: " UNIT=<n>" where needed, then
    /// " GATES=<the unit's selected gates>". Gates outside every unit are dropped, so an
    /// empty result means nothing to command. Caller holds mutex_.
    [[nodiscard]] std::vector<std::string>
    heater_targets_for_gates_locked(const std::vector<int>& gates) const;
    /// @p command once per heater target; the first failure stops it.
    AmsError send_heater_command(const std::string& command, int unit);
    /// @p command once per entry of @p targets. A failed DRY=1 stops the targets
    /// already started.
    AmsError send_heater_command(const std::string& command,
                                 const std::vector<std::string>& targets);
    /// Send @p gcode, an MMU_GATE_MAP carrying the edit @p info of @p slot_index. The
    /// edit is recorded once Klipper has run it; a refused one puts @p before back.
    AmsError send_gate_edit(const std::string& gcode, int slot_index, const SlotInfo& info,
                            SlotInfo before);
    /// MMU_HEATER STOP=1 once per entry of @p targets. @p clear_locked forgets what was
    /// stopped, under mutex_, once Klipper has run every one of them; a refused or
    /// unanswered stop leaves the cycle showing. It is skipped when a cycle started since.
    AmsError send_heater_stop(const std::vector<std::string>& targets,
                              std::function<void()> clear_locked);
    /// dryer_info_ with the capabilities derived from the detected version and @p unit's
    /// hardware. Caller holds mutex_.
    [[nodiscard]] DryerInfo dryer_capabilities_locked(int unit) const;
    /// Does @p unit (any unit for a negative one) give each gate its own heater?
    /// Caller holds mutex_.
    [[nodiscard]] bool unit_has_per_gate_heaters_locked(int unit) const;
    /// Does @p unit (any unit for a negative one) have a motor that turns its spools?
    /// Caller holds mutex_.
    [[nodiscard]] bool unit_turns_spools_locked(int unit) const;
    /// Whether @p unit's gear motor turns its spools (any unit when negative).
    [[nodiscard]] bool unit_gear_rotates_spool_locked(int unit) const;
    /// MMU_HEATER DRY=1 with TEMP and TIMER, plus HUMIDITY when @p humidity_pct is set and
    /// ROTATE=1 when @p rotate, sent to @p gates (empty: @p unit's whole-unit targets).
    AmsError start_drying_cycle(float temp_c, int duration_min, std::optional<float> humidity_pct,
                                int unit, std::vector<int> gates = {}, bool rotate = false);
    /// Forget the selected gates of a cycle HelixScreen started. Caller holds mutex_.
    void forget_dry_gates_locked();
    /// One notify_gcode_response line: a drying report in it describes the running cycle.
    void on_console_text(std::string_view text);
    /// The cycle a drying report described for @p unit, or nullptr. Caller holds mutex_.
    [[nodiscard]] const ReportedDryCycle* reported_dry_cycle_locked(int unit) const;
    /// Track drying_state's live gates: a cycle's start and end, and which reports still
    /// describe a running cycle. Caller holds mutex_.
    void track_drying_live_locked();
    /// Forget everything known of the running cycle once it ends. Caller holds mutex_.
    void forget_dry_cycle_locked();
    /// Forget the clock and targets of the cycle HelixScreen started. Caller holds mutex_.
    void forget_own_dry_cycle_locked();
    /// Whether a report or HelixScreen's own start describes @p unit's cycle. Caller holds
    /// mutex_.
    [[nodiscard]] bool dry_cycle_described_locked(int unit) const;
    /// Ask Happy Hare, once per cycle, to describe a cycle nothing has described: one
    /// started while HelixScreen was not connected. Takes mutex_.
    void request_dry_report_if_undescribed();

    /// UNIT value naming every unit; v4 takes UNIT=ALL on its per-unit commands.
    static constexpr int kAllUnits = -1;
    /// " UNIT=<n>" (" UNIT=ALL" for kAllUnits) when a command has to name its
    /// unit: a v4 install with more than one unit refuses a per-unit command
    /// without it. Empty otherwise, and always on v3, whose MMU_TEST_CONFIG
    /// rejects an unknown parameter. Caller holds mutex_.
    [[nodiscard]] std::string unit_suffix_locked(int unit) const;
    /// The unit a command with no unit context of its own targets: the
    /// selected one. Caller holds mutex_.
    [[nodiscard]] int active_unit_locked() const;

#if HELIX_HAS_AMS_DEVICE_EXTRAS
    /// v4's MMU_SYNC_FEEDBACK and MMU_FAN controls, as far as the status says the
    /// selected unit has a buffer and which units have managed fans; nothing on v3.
    /// Caller holds mutex_.
    void append_v4_controls_locked(std::vector<helix::printer::DeviceAction>& actions) const;
    /// Send the v4 control @p action_id; nullopt when it is not one of them.
    std::optional<AmsError> execute_v4_control(const std::string& action_id, const std::any& value);
#endif

    // Build context-aware recovery actions from live MMU state. Caller holds mutex_
    // (the base declares that contract; mutex_ is non-recursive, so this must not
    // lock).
    [[nodiscard]] std::vector<helix::RecoveryAction> build_recovery_actions() const override;
    /// The one HH recovery list for a fault whose reason is @p reason. Resume
    /// only while a print is paused; Clog Settings only for a FlowGuard trip.
    [[nodiscard]] std::vector<helix::RecoveryAction>
    recovery_actions_locked(bool print_paused, const std::string& reason) const;

    // Synthesize a toolchange step index from the current AmsAction and push it
    // to AmsState's step subject (deferred to the main thread). Happy Hare emits
    // no // narration, so the backend drives the bar itself. Caller holds mutex_.
    void sync_narration_step(AmsAction action);
    /// The action to publish for Happy Hare's @p reported one. Caller holds mutex_.
    [[nodiscard]] AmsAction published_for_locked(AmsAction reported) const;
    /// End in-flight op @p op: publish Happy Hare's own action again. Caller holds mutex_.
    void end_filament_op_locked(uint64_t op);
    /// Drop any in-flight hold: an answer that never comes (a dropped connection)
    /// must not leave the backend reading busy. Caller holds mutex_.
    void release_filament_op_hold_locked();

    /// What one printer.mmu frame accumulates while it is applied: what must
    /// happen once mutex_ is released.
    struct MmuFrame {
        /// A fault stood when the frame began (reason_for_pause was non-empty).
        bool was_faulted = false;
        /// Gates that went from empty to holding filament with no spool
        /// binding to say what went in.
        std::vector<int> unverified_insert_gates;
    };

    // The sections of one printer.mmu frame, applied under mutex_ in this order.
    void apply_mmu_status_locked(const happy_hare::MmuStatusDelta& delta, MmuFrame& frame);
    /// The standing identity record for @p gate, created on first mention.
    helix::ams::Observation& gate_reading_locked(int gate);
    void apply_mmu_selector_locked(const happy_hare::MmuCoreDelta& core);
    void apply_mmu_path_locked(const happy_hare::MmuCoreDelta& core);
    void apply_mmu_topology_locked(const happy_hare::MmuTopologyDelta& topology);
    void apply_gate_status_locked(const happy_hare::GateIdentityDelta& identity);
    /// gate_color_rgb / gate_color / gate_material.
    void apply_gate_appearance_locked(const happy_hare::GateIdentityDelta& identity);
    /// Spool binding, temperature, names, tool map and
    /// endless-spool groups.
    void apply_gate_binding_locked(const happy_hare::MmuStatusDelta& delta);
    void apply_mmu_telemetry_locked(const happy_hare::MmuTelemetryDelta& telemetry);
    /// Pre-gate sensors, drying and the endless-spool enable bit.
    void apply_mmu_sensors_locked(const happy_hare::MmuStatusDelta& delta);
    void apply_mmu_drying_locked(const happy_hare::DryingDelta& drying);
    /// Per-gate `filament_switch_sensor mmu_entry_<N>` objects.
    void
    apply_entry_sensor_objects_locked(const std::vector<happy_hare::EntrySensorReading>& readings);
    /// The tail of every frame: file readings, repaint each gate, re-derive
    /// statuses, mark the fault edge.
    void converge_mmu_locked(MmuFrame& frame);
    void file_gate_readings_locked(MmuFrame& frame);
    void apply_fault_edge_locked(const MmuFrame& frame);

    /**
     * @brief Re-derive every gate's SlotStatus from gate_status + the loaded gate
     *
     * printer.mmu arrives as a delta: `gate_status`, `gate` and `filament` each
     * turn up in whatever frame changed them, and a toolchange typically carries
     * the latter two alone. Deriving the LOADED stamp inside the gate_status
     * branch therefore pinned it to whichever gate was loaded the last time a
     * gate's fill state happened to change (#1199). Called at the end of every
     * apply_mmu_status_locked() instead, off the cached gate_status_raw_.
     *
     * Caller must hold mutex_.
     */
    void refresh_gate_statuses_locked();

    /**
     * @brief Blank the weights of the spool a gate no longer holds.
     *
     * A gate the gate map moves to another spool stops resolving the previous
     * spool's Spoolman details, and apply_resolved() does not write a field no
     * source observed, so the outgoing spool's weights would stand on the
     * incoming one until its own record is read (prestonbrown/helixscreen#1672).
     * The identity fields need no blanking here: the repaint every frame ends
     * with clears each field only a lane record states.
     *
     * Caller must hold mutex_.
     */
    void retire_departed_weights_locked(int gate);

    /**
     * @brief Initialize slot structures based on gate_status array size
     *
     * Called when we first receive gate_status to create the correct
     * number of SlotInfo entries, and again when mmu_machine's unit split
     * arrives after that, which re-splits without losing gate state.
     *
     * @param gate_count Number of gates detected
     */
    void initialize_slots(int gate_count);

    /**
     * @brief Query configfile.settings and the live mmu_machine object once
     *
     * One printer.objects.query feeds apply_tip_method_config(),
     * apply_selector_type_config(), apply_heater_config() and
     * apply_config_defaults(). Called once during on_started().
     */
    void query_config_from_printer();

    /**
     * @brief Set the tip method from form_tip_macro
     *
     * A macro name containing "cut" (e.g., _MMU_CUT_TIP) is TipMethod::CUT;
     * anything else (e.g., _MMU_FORM_TIP) is TipMethod::TIP_FORM.
     */
    void apply_tip_method_config(const nlohmann::json& settings,
                                 const happy_hare::MachineLayout& layout);

    /**
     * @brief Set selector_type_ and the unit topologies from mmu_machine
     *
     * VirtualSelector = Type B (HUB topology), all others = Type A (LINEAR).
     * @param live_mmu_machine The live mmu_machine status object (see apply_heater_config)
     */
    void apply_selector_type_config(const nlohmann::json& settings,
                                    const nlohmann::json& live_mmu_machine);

    /// Blobifier parks at the far edge of the bed, so under skew correction it needs the
    /// margin its _BLOBIFIER_VARS keeps for that.
    void apply_blobifier_config(const nlohmann::json& settings);
    bool blobifier_skew_margin_ = false; ///< guarded by mutex_

    /**
     * @brief Load speed/distance defaults, then re-apply persisted overrides
     */
    void apply_config_defaults(const nlohmann::json& settings,
                               const happy_hare::MachineLayout& layout);

    /**
     * @brief Parse heater config settings into dryer_info_
     *
     * Reads every unit's heaters and environment sensors, and heater_max_temp
     * from wherever @p layout keeps it.
     * @param settings The configfile.settings JSON object
     * @param live_mmu_machine The live mmu_machine status object, which carries
     *        the per-unit fields (v4 and v3.4); older v3 keeps them in settings
     * @param layout read_machine_layout() of the same pair
     */
    void apply_heater_config(const nlohmann::json& settings, const nlohmann::json& live_mmu_machine,
                             const happy_hare::MachineLayout& layout);

    /**
     * @brief Parse live heater_generic temperature/target from a status update
     *
     * Scans the params object for the key matching filament_heater_name_ and
     * updates dryer_info_.current_temp_c / target_temp_c.
     * @param params The top-level params object from notify_status_update
     * @return true if the filament-heater key was present and parsed
     */
    bool apply_filament_heater_status(const nlohmann::json& params);

    /**
     * @brief Parse box humidity from an environment-sensor status update
     *
     * Mirrors Happy Hare's mmu_environment_manager._get_environment_status():
     * derives the bare sensor name from environment_sensor_name_ and reads the
     * "humidity" field from the env-sensor object or a matching humidity chip
     * (bme280/htu21d/sht3x/aht10) present in the params object.
     * @param params The top-level params object from notify_status_update
     * @return true if a humidity value was found and stored
     */
    bool apply_environment_sensor_status(const nlohmann::json& params);

    /**
     * @brief Check if this is a Type B MMU (hub topology)
     * @return true if selector_type is VirtualSelector
     */
    [[nodiscard]] bool is_type_b() const;

    /// Whether unit @p unit_index is Type B, from its own mmu_machine
    /// selector_type, else the machine-wide one. Caller holds mutex_.
    [[nodiscard]] bool unit_is_type_b_locked(int unit_index) const;

    /**
     * @brief Update topology on all existing units after selector_type is known
     */
    void update_unit_topologies();

    std::string selector_type_; ///< Unit 0's selector type (e.g., "VirtualSelector" for Type B)
    /// Every unit's machine fields from the connect-time query, in unit order.
    std::vector<happy_hare::MachineUnit> machine_units_;

    /// Version and config layout, from the connect-time configfile query. Until
    /// that answers, the v3 layout.
    happy_hare::MachineLayout machine_layout_;

    // Cached MMU state
    helix::printer::SlotRegistry slots_;    ///< Single source of truth for per-slot state
    int num_units_{1};                      ///< Number of physical units (default 1)
    std::vector<int> per_unit_gate_counts_; ///< Per-unit gate counts for dissimilar multi-MMU (v4)
    int active_unit_{0};                    ///< Currently active MMU unit (v4)

    /// Whether bypass support has been resolved at least once, so the resolved
    /// value gets logged even when it matches our optimistic default.
    bool bypass_support_seen_{false};
    /// Last printer.mmu.has_bypass; the bypass source on v3 only.
    std::optional<bool> status_has_bypass_;
    /// The one v4 predicate: the query's layout, or a status frame carrying a
    /// field only v4 publishes. Caller holds mutex_.
    [[nodiscard]] bool is_v4_locked() const {
        return machine_layout_.v4;
    }
    /// supports_bypass from whichever source the install's layout trusts.
    /// Caller holds mutex_.
    void apply_bypass_support_locked();
    /// Each unit's hub_sensor_triggered from filament_pos_ and the current
    /// gate. Caller holds mutex_.
    void refresh_hub_sensors_locked();

    /// Last printer.mmu.gate_status array, raw Happy Hare values (-1 unknown,
    /// 0 empty, 1 available, 2 from_buffer). Kept because the array and the
    /// gate/filament pair arrive in independent deltas and
    /// refresh_gate_statuses_locked() needs both to derive a status.
    std::vector<int> gate_status_raw_;

    /// Pre-gate sensor state per gate, keyed by global gate index. Cleared by
    /// initialize_slots() together with the registry it mirrors.
    std::unordered_map<int, HappyHareGateSensor> gate_sensors_;
    /// A per-gate sensor object has reported. printer.mmu.sensors' aggregate
    /// `mmu_pre_gate` then adds nothing and must not overwrite the other gates.
    bool entry_sensor_objects_seen_{false};
    /// Toolhead / extruder-entry sensor fitted, from printer.mmu.sensors; nullopt
    /// until a frame carries the dict. v4 refuses the toolhead distance tuned
    /// against a sensor that is not fitted.
    std::optional<bool> toolhead_sensor_fitted_;
    std::optional<bool> extruder_sensor_fitted_;

#if HELIX_HAS_PATH_SENSORS
    /// One path sensor as last read, from the `sensors` dict (the selected gate's and the
    /// unit's) or its own `filament_switch_sensor` object (any gate's).
    struct PathSensorRecord {
        helix::PathSensorPlace place = helix::PathSensorPlace::LaneEntry;
        int gate = -1; ///< per-lane sensors only
        int unit = -1;
        helix::PathSensorState state = helix::PathSensorState::Unknown;
    };
    /// Keyed by the sensor's v4 name ("mmu_entry_2", "toolhead"); a unit's shared exit as
    /// "mmu_shared_exit" with "@<unit>" appended past the first unit.
    std::map<std::string, PathSensorRecord> path_sensor_records_;
    /// Each path sensor object's last filament_detected / enabled, which arrive apart.
    struct SensorObjectRaw {
        bool detected = false;
        bool enabled = true;
    };
    std::map<std::string, SensorObjectRaw> sensor_object_raw_;
    /// `homing` endstops (4.3), as published; empty when no homing move runs.
    std::vector<std::string> homing_endstops_;
    /// Record one reading of @p name (any Happy Hare spelling) against the selected gate.
    /// Caller holds mutex_.
    void apply_path_sensor_reading_locked(const std::string& name, helix::PathSensorState state);
    /// Record a sensor object's last reading as apply_path_sensor_reading_locked() does.
    /// Caller holds mutex_.
    void apply_sensor_object_locked(const std::string& name, const SensorObjectRaw& raw);
    /// What filament_pos_ says @p place should read; nullopt where it says nothing.
    /// Caller holds mutex_.
    [[nodiscard]] std::optional<bool>
    path_sensor_expected_locked(helix::PathSensorPlace place) const;
#endif // HELIX_HAS_PATH_SENSORS

    /// What Happy Hare's gate map says about each gate's identity, keyed by
    /// global gate index and accumulated across frames. Moonraker names only
    /// the keys that changed, so one frame is never the whole map and a record
    /// built from a single frame would blank every field that frame omits.
    ///
    /// Nothing folds a declaration into this, which is what separates it from
    /// SlotInfo: apply_resolved_lane() rewrites that struct in place, so
    /// reading it back would file a user's own choice as something the MMU
    /// remembers.
    std::map<int, helix::ams::Observation> gate_readings_;
    /// Each gate's last gate_name and gate_filament_name, which together name
    /// it (apply_gate_binding_locked()).
    std::vector<std::string> gate_name_raw_;
    std::vector<std::string> gate_filament_name_raw_;

    // Path visualization state
    int filament_pos_{0};     ///< Happy Hare filament_pos value
    int bowden_progress_{-1}; ///< Bowden loading progress 0-100% (-1=unavailable, v4)
    PathSegment error_segment_{PathSegment::NONE}; ///< Inferred error location

    // Dryer state (v4 - KMS/EMU hardware)
    DryerInfo dryer_info_;
    /// printer.mmu.action as Happy Hare spells it ("Preload", "Checking", ...).
    std::string action_word_;
    /// The latest filament op dispatched, and whether the action has left IDLE
    /// since it was sent. Guarded by mutex_.
    uint64_t filament_op_seq_ = 0;
    bool filament_op_left_idle_ = false;
    /// Our filament op is sent and not yet answered. Happy Hare answers only
    /// when the command finishes, and goes Idle between its phases (a select,
    /// then the load), so until the answer a non-filament action publishes
    /// filament_op_action_ instead. Guarded by mutex_.
    bool hh_op_unanswered_ = false;
    /// The filament action an in-flight op publishes through Happy Hare's gaps:
    /// its kind at dispatch, then the latest filament action it reported.
    AmsAction filament_op_action_ = AmsAction::IDLE;
    /// printer.mmu.action as reported, before any in-flight hold.
    AmsAction firmware_action_ = AmsAction::IDLE;
    /// Each gate's LaneMotion from the action word; caller holds mutex_.
    void refresh_lane_motion_locked();
    /// system_info_.bowden_travel from bowden_progress_ and the current gate's
    /// calibrated length; caller holds mutex_.
    void refresh_bowden_travel_locked();
    /// printer.mmu.enabled. Atomic: link_refusal() reads it with mutex_ held.
    std::atomic<bool> mmu_enabled_{true};
    /// Each gate's calibrated bowden length (mm, -1 unknown), from save_variables.
    /// Behind mutex_.
    std::vector<float> bowden_lengths_;
    /// Re-read bowden_lengths_ from a frame's save_variables, which Happy Hare rewrites on
    /// MMU_CALIBRATE_BOWDEN and its automatic adjust; true when they changed.
    bool apply_bowden_lengths(const nlohmann::json& status);
    int next_tool_ = -1;       ///< printer.mmu.next_tool: the change under way, -1 between changes
    bool hh_in_print_ = false; ///< printer.mmu.print_state names a running or paused job
    std::time_t dry_end_epoch_ = 0; ///< HelixScreen-initiated drying end (epoch s), 0 = none
    /// printer.mmu.drying per unit: the cycle Happy Hare is running, whoever
    /// started it. Empty on a Happy Hare that does not publish it.
    std::vector<std::optional<happy_hare::DryingCycle>> drying_cycles_;
    /// The gate map's own weights as last published (4.2+), -1 unknown.
    std::vector<int> gate_map_remaining_raw_;
    std::vector<int> gate_map_initial_raw_;
    /// Gates whose stored weights migrate_record_weights_locked() has handled.
    std::set<int> weights_migrated_;
    /// Seconds left in @p unit's firmware-reported cycle (any unit's when
    /// negative), or nullopt when Happy Hare does not say.
    [[nodiscard]] std::optional<double> firmware_dry_seconds_left_locked(int unit) const;
#if HELIX_HAS_AMS_DEVICE_EXTRAS
    /// Happy Hare's pending-spool timeout in reactor time; nullopt when none.
    std::optional<double> pending_spool_deadline_;
    /// The pending spool's lapse in wall time, 0 when it has none or the
    /// reactor clock is not known yet.
    [[nodiscard]] int64_t pending_spool_expires_at_locked() const;
#endif
    /// Humidity target of the cycle HelixScreen started, carried across a restart
    std::optional<float> dry_humidity_target_;
    /// Gates still drying in a gate-selected cycle HelixScreen started, so a restart or a
    /// temperature change drives those gates and no others. Empty for a whole-unit cycle,
    /// and emptied by a stop or once Happy Hare reports every one of them finished.
    std::vector<int> dry_gates_;
    bool dry_rotate_ = false;
    /// Edits sent per gate, so a refused one never undoes a newer one. Main thread only.
    std::map<int, unsigned> gate_edits_;
    /// Counts drying starts, so a stop's answer never clears a cycle started since.
    unsigned dry_starts_ = 0;
    /// Set once a status frame shows one of dry_gates_ queued or active. Until then a
    /// frame describing the moment before the start must not read as the cycle ending.
    bool dry_gates_seen_live_ = false;
    /// Cycles MMU_HEATER's console report described, by unit (-1: a report that names
    /// no gates), for a Happy Hare that publishes no `drying` status.
    std::map<int, ReportedDryCycle> reported_dry_cycles_;
    /// One unit drying as drying_state shows it, for the query that asks Happy Hare to
    /// describe a cycle nothing has described.
    struct DryUnitWatch {
        bool live = false;                 ///< a gate of the unit is queued or active
        std::time_t undescribed_since = 0; ///< when the query may be considered, 0 = never
        bool asked = false;                ///< the query for this cycle has gone out
        int failed_sends = 0;
    };
    /// Units with a gate drying, by unit index.
    std::map<int, DryUnitWatch> dry_units_;
    /// Unit of the cycle HelixScreen started (-1: every unit).
    int dry_unit_ = -1;
    /// Until then, HelixScreen's own start may still be settling (see kOwnStartSettleS).
    std::time_t own_start_settles_at_ = 0;
    /// Whether a print job holds the machine, in place of PrinterState's answer; unset
    /// asks PrinterState. Called on the main thread only.
    std::function<bool()> job_running_fn_;
    std::function<std::time_t()> now_fn_ = [] { return std::time(nullptr); };
    // Dryer enclosure heaters + environment sensors. Happy Hare supports either a
    // single shared enclosure (scalar filament_heater / environment_sensor) OR a
    // per-gate setup (plural filament_heaters / environment_sensors, one entry per
    // gate, distributed across units for multi-MMU). See [mmu_machine] config and
    // mmu_environment_manager.py. The scalar name (when set) drives the global
    // dryer model (dryer_info_); the maps hold live readings keyed by object name
    // for per-unit resolution in get_system_info().
    std::string filament_heater_name_;    ///< scalar [mmu_machine] filament_heater (primary heater)
    std::string environment_sensor_name_; ///< scalar [mmu_machine] environment_sensor
    std::vector<std::string> filament_heaters_; ///< per-gate heaters (plural), empty if shared
    std::vector<std::string>
        environment_sensors_; ///< per-gate env sensors (plural), empty if shared
    /// Each gate's own sensor, indexed globally: "" for a gate whose unit has
    /// none or one shared by the whole unit, whose reading is the unit's.
    std::vector<std::string> lane_environment_sensors_;
    /// Gate -> when it was last selected (a rising counter), so a unit whose gates
    /// each have a sensor can show the lane last used while none is active.
    std::map<int, uint64_t> gate_selected_order_;
    uint64_t gate_selected_counter_ = 0;
    /// Firmware drying state per gate, indexed globally. Empty on the scalar form.
    std::vector<std::string> gate_drying_states_;
    std::map<std::string, float> heater_temp_; ///< live temp (°C) keyed by heater object name
    std::map<std::string, float>
        sensor_humidity_; ///< live humidity (%RH) keyed by env-sensor object name
    std::map<std::string, float>
        sensor_temp_; ///< live ambient temp (°C) keyed by env-sensor object name

    // Error state tracking
    /// [mmu_parameters] endless_spool_auto_groups: Happy Hare builds the
    /// endless spool groups from the gate map and ignores GROUPS=.
    bool endless_spool_auto_groups_ = false;
#if HELIX_HAS_TOOL_MAP_EDITOR
    /// [mmu_parameters] default_ttg_map / default_endless_spool_groups; empty
    /// when the config gives none.
    std::vector<int> config_default_ttg_map_;
    std::vector<int> config_default_es_groups_;
#endif                             // HELIX_HAS_TOOL_MAP_EDITOR
    std::string reason_for_pause_; ///< Last reason_for_pause from MMU (descriptive error text)
    /// What to do next about reason_for_pause_ (pause_hint, v4.2+); empty
    /// whenever reason_for_pause_ is.
    std::string pause_hint_;
#if HELIX_HAS_PAUSE_COUNTDOWN
    /// A pause's deadlines on Klipper's reactor clock (4.3); nullopt when not counting.
    std::optional<double> hotend_off_time_;
    std::optional<double> idle_timeout_time_;
#endif
#if HELIX_HAS_AMS_STATISTICS
    /// The statistics entries of save_variables as last published, read against
    /// machine_units_ when asked, since the units may arrive after them.
    nlohmann::json statistics_variables_ = nlohmann::json::object();
    /// Keep save_variables' statistics entries; true when they changed.
    bool apply_save_variables(const nlohmann::json& status);
#endif

    // Config defaults from configfile.settings

    /// Cached config defaults parsed from configfile.settings
    struct ConfigDefaults {
        float gear_from_buffer_speed = 150.0f;
        float gear_from_spool_speed = 60.0f;
        float gear_unload_speed = 80.0f;
        float selector_move_speed = 200.0f;
        float extruder_load_speed = 45.0f;
        float extruder_unload_speed = 45.0f;
        float toolhead_sensor_to_nozzle = 62.0f;
        float toolhead_extruder_to_nozzle = 72.0f;
        float toolhead_entry_to_extruder = 0.0f;
        float toolhead_ooze_reduction = 2.0f;
        int sync_to_extruder = 0;
        int clog_detection = 0;
        /// Manual-mode clog detection length, when the config names one
        std::optional<float> detection_length;
        /// v4 [mmu_unit_parameters] autotune_rotation_distance, when the config names it
        std::optional<bool> autotune_rotation_distance;
        /// The temperature Happy Hare gives a gate with no spool, when the
        /// config names one. Clear Spool sends it as the wipe's TEMP.
        std::optional<int> default_extruder_temp;
        bool loaded = false;
    };
    ConfigDefaults config_defaults_;

    /// Tunables Happy Hare does not report: a change goes to the MMU with
    /// MMU_TEST_CONFIG, which lasts until Klipper restarts, so the value is
    /// kept in Moonraker (kHhTuningNamespace / kHhTuningKey, one object of
    /// key: {value, config_default}) where every screen on the printer reads
    /// it, and re-applied at connect. Clog detection is not here: the mmu
    /// status reports its mode.
    struct UserOverrides {
        std::optional<float> gear_from_buffer_speed;
        std::optional<float> gear_from_spool_speed;
        std::optional<float> gear_unload_speed;
        std::optional<float> selector_move_speed;
        std::optional<float> extruder_load_speed;
        std::optional<float> extruder_unload_speed;
        std::optional<float> toolhead_sensor_to_nozzle;
        std::optional<float> toolhead_extruder_to_nozzle;
        std::optional<float> toolhead_entry_to_extruder;
        std::optional<float> toolhead_ooze_reduction;
        std::optional<int> sync_to_extruder;
    };
    UserOverrides user_overrides_;

    // Status-backed values (from printer.mmu.* subscriptions)
    std::string led_exit_effect_;
    std::string espooler_active_; ///< eSpooler operation shown for the selected gate
    /// v4's per-gate `espooler` list. Once a frame carries it, the shown
    /// operation comes from here rather than the deprecated espooler_active.
    std::vector<std::string> espooler_per_gate_;
    int flowguard_encoder_mode_ = -1; ///< -1 = not yet received from Moonraker
    /// v4 `sync_feedback_enabled`; nullopt while the selected unit has no buffer, and
    /// always on v3, which has no MMU_SYNC_FEEDBACK ENABLE=.
    std::optional<bool> sync_feedback_enabled_;
    /// v4 `flowguard.enabled`, the MMU_FLOWGUARD setting of the selected unit,
    /// buffer or encoder alike; nullopt while that unit has neither.
    std::optional<bool> flowguard_setting_;
    /// The selected unit's `flowguard` carries `encoder_mode`: it has an encoder.
    bool flowguard_has_encoder_ = false;
    /// The AUTOTUNE= last sent: Happy Hare does not report it. Cleared when the
    /// configfile is read again, since a Klipper restart drops it.
    std::optional<bool> sync_feedback_autotune_sent_;
    /// v4.1 `fans`: the units whose fans MMU_FAN manages.
    std::vector<happy_hare::MmuFanUnit> fan_units_;

    static constexpr const char* kHhTuningNamespace = "helix-screen";
    static constexpr const char* kHhTuningKey = "hh_tuning";
    /// The tuning document as last read or written. Main thread.
    nlohmann::json hh_tuning_ = nlohmann::json::object();
    /// Moonraker has answered for the document (it was read, or holds none).
    /// Until then nothing is written over it. Main thread.
    bool hh_tuning_read_ = false;
    bool hh_tuning_reading_ = false;
    /// Changes saved before the document was read, merged into it on the read.
    nlohmann::json hh_tuning_unsaved_ = nlohmann::json::object();

    /// Read the tuning document from Moonraker, then adopt it. Main thread.
    void load_persisted_overrides();
    /// Load @p doc into user_overrides_ (dropping an entry whose
    /// config_default no longer matches the configfile), move a leftover
    /// local /hh_overrides record into it when Moonraker holds none, write it
    /// back when either changed it (@p writable: the read succeeded), and
    /// re-apply. Main thread.
    void adopt_hh_tuning(nlohmann::json doc, bool writable);
    void write_hh_tuning();
    /// File @p entry under @p key: written now when the document has been
    /// read, else kept for the read (started here if none is out). Main thread.
    void store_hh_tuning_entry(const std::string& key, nlohmann::json entry);
    void save_override(const std::string& key, float value);
    void save_override(const std::string& key, int value);
    void reapply_overrides();
    /// The MMU_TEST_CONFIG parameter for tunable @p key (v3 spelling) on this
    /// install, uppercased; empty when it has none. Caller holds mutex_.
    [[nodiscard]] std::string test_config_param_locked(std::string_view key) const;
    /// The unit an MMU_TEST_CONFIG of @p key targets: the selected unit when it
    /// takes the parameter, else the first unit that does; nullopt when none
    /// does or the installed version has no such parameter. v3 checks only
    /// names, so there only selector_move_speed depends on the unit.
    /// Caller holds mutex_.
    [[nodiscard]] std::optional<int> test_config_unit_locked(std::string_view key) const;
    /// `MMU_TEST_CONFIG <param>=<value>[ UNIT=n]` for @p key, or nullopt when
    /// no unit takes it. Caller holds mutex_.
    [[nodiscard]] std::optional<std::string>
    test_config_command_locked(std::string_view key, const std::string& value) const;
    /// Whether unit @p unit has @p feature, from its mmu_machine fields, else
    /// the machine-wide selector type. Caller holds mutex_.
    [[nodiscard]] bool unit_supports_locked(int unit, happy_hare::UnitFeature feature) const;
    /// The selected unit when it has @p feature, else the first that does.
    /// Caller holds mutex_.
    [[nodiscard]] std::optional<int> unit_with_locked(happy_hare::UnitFeature feature) const;

    /// Get the config default float for a given action key
    [[nodiscard]] float get_config_default_float(const std::string& key) const;
    /// Get the config default int for a given action key
    [[nodiscard]] int get_config_default_int(const std::string& key) const;
};

} // namespace helix
