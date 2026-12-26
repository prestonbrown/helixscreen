// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_HAS_IFS

#include "ad5x_status_parse.h"
#include "ams_engine_backend.h"
#include "ams_insert_signals.h"
#include "ams_print_routing.h"
#include "ams_step_model.h"
#include "ams_unit_link.h"
#include "error_event.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "firmware_lane_writer.h"
#include "slot_registry.h"
#include "vendor_state_push.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace helix {

class Ad5xIfsTestAccess;

/// The FlashForge Adventurer 5X filament switcher (IFS): four lanes on an MCU of its own, more with
/// an IFS Jacker. FILAMENT_BACKEND_AD5X_IFS.md describes the firmware.
/// Two firmwares drive it, and this backend speaks whichever the printer publishes:
/// - Z-Mod: Adventurer5M.json, GET_ZCOLOR / IFS_STATUS or the zmod_ifs and zmod_color objects, and
/// the lessWaste/bambufy plugins' save_variables.
/// - the standalone IFS module (Forge-X): the `ifs` and `ifs_materials` objects and its own macros.
/// ifs_module_live_ latches on the first frame carrying either, and every Z-Mod poll and write
/// stands down.
/// head_filament_ == false is NOT proof of an empty toolhead: ifs_motion_sensor, behind the hub,
/// writes it too and reads false on a loaded idle lane. Proof is head_switch_seen_ &&
/// !head_switch_present_.
/// Ports are 1-based (1..port_count()), slots 0-based.
class AmsBackendAd5xIfs : public AmsEngineBackend,
                          public helix::IStepOperation,
                          public helix::IPrintRouting,
                          public helix::IInsertSignals,
                          public helix::IUnitLink {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IStepOperation>()) {
            return static_cast<helix::IStepOperation*>(this);
        }
        if (tag == helix::type_tag<helix::IPrintRouting>()) {
            return static_cast<helix::IPrintRouting*>(this);
        }
        if (tag == helix::type_tag<helix::IInsertSignals>()) {
            return static_cast<helix::IInsertSignals*>(this);
        }
        if (tag == helix::type_tag<helix::IUnitLink>()) {
            return static_cast<helix::IUnitLink*>(this);
        }
        return AmsEngineBackend::capability(tag);
    }

    /// The port's own reading, nullopt until one was seen: stock Z-Mod publishes none, and a port
    /// that has said nothing is unknown, not empty.
    [[nodiscard]] std::optional<bool> slot_insert_presence(int slot_index) const override;

    /// This backend has no tag reader to wait on.
    [[nodiscard]] InsertIdentity slot_insert_identity(int slot_index) const override;

    AmsBackendAd5xIfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendAd5xIfs() override;

    static constexpr int kDefaultPorts = helix::ad5x::kDefaultPorts;
    static constexpr int kMaxPorts = helix::ad5x::kMaxPorts;
    static constexpr int kToolMapSize = helix::ad5x::kToolMapSize;
    static constexpr int kUnmappedPort = helix::ad5x::kUnmappedPort;

    /// HelixScreen's own lane records on a firmware that writes lane_data itself. Listed in
    /// private_lane_record_namespaces().
    static constexpr const char* kOverrideNamespace = "helix-screen-ifs-overrides";
    /// Waits before asking again who writes lane_data; once they run out, HelixScreen writes it. A
    /// Klipper that is not ready costs no attempt.
    static constexpr std::array<uint32_t, 3> kLaneWriterRetryDelaysMs{2000, 5000, 10000};
    static constexpr std::array<uint32_t, 3> kIfsRefreshRetryDelaysMs{2000, 5000, 10000};
    static constexpr uint32_t kLaneWriterQueryTimeoutMs = 5000;

    /// nullopt until a status frame said so. Main thread.
    [[nodiscard]] std::optional<bool> firmware_writes_lane_records() const {
        return firmware_writes_lane_records_;
    }

    /// kDefaultPorts until a status frame reports a larger `color_limit`.
    [[nodiscard]] int port_count() const {
        return port_count_.load();
    }
    /// The module's _IFS_CLEAR_EXTRUDER refuses below this nozzle temperature.
    static constexpr int kClearToolheadMinTempC = 150;
    /// Z-Mod's own default for the same clear, for when no lane names a material and the nozzle has
    /// no usable target.
    static constexpr int kClearToolheadFallbackTempC = 220;

    /// The macro package that switches lanes on a runout. Stock Z-Mod does it itself, always
    /// (ANALOG_PRUTOK); a plugin adds an on/off setting.
    enum class IfsPlugin : int {
        None = 0,      ///< Stock zMod - no _IFS_VARS macro; ANALOG_PRUTOK runs switchover
        LessWaste = 1, ///< Hrybmo/lessWaste (`less_waste_*` save_variables)
        Bambufy = 2    ///< function3d/bambufy (`bambufy_*` save_variables)
    };

    /// backup_state_locked(). Unknown: the plugin's macro never carried the setting. Only Off
    /// justifies telling the user nothing will switch.
    static constexpr int kBackupUnknown = -1;
    static constexpr int kBackupOff = 0;
    static constexpr int kBackupOn = 1;

    /// How often Adventurer5M.json is read. Slower while printing: each read is an HTTP GET on the
    /// 2-core board that feeds the motion queue. A pause keeps the fast pace, since that is when
    /// spools are swapped.
    static constexpr std::chrono::seconds kJsonPollIdle{5};
    static constexpr std::chrono::seconds kJsonPollPrinting{30};

    /// Whether to read the file now: the pace of the current state has run out, or a print just
    /// ended, so the firmware's own revert of the lane colors shows at once (#965). While the
    /// HelixPrint plugin pushes the file, only kVendorPushBackstop counts.
    static bool should_poll_json(bool printing_now, bool was_printing,
                                 std::chrono::steady_clock::duration since_last,
                                 bool pushing = false);

    /// The types the stock firmware accepts; it refuses any other.
    static constexpr std::array<const char*, 7> kStockWhitelist{"PLA", "PLA-CF", "SILK",   "TPU",
                                                                "ABS", "PETG",   "PETG-CF"};

    static bool owns_filament_sensor(const std::string& bare_name,
                                     const helix::PrinterDiscovery& discovery);

    /// save_variables, plus zmod_ifs and zmod_color where the firmware publishes them: Klipper
    /// lists only objects with a get_status(), so their presence is the whole capability check.
    static std::vector<std::string> required_status_objects(const helix::PrinterDiscovery& hw);

    /// Which of Z-Mod's purge-bin macros the printer defines. Forge-X defines none.
    struct BinPurgeMacros {
        bool home_if_needed = false; ///< gcode_macro _G28
        bool goto_bin = false;       ///< gcode_macro _GOTO_TRASH
        bool stock_purge = false;    ///< gcode_macro PURGE_FILAMENT

        [[nodiscard]] bool bin_route() const {
            return home_if_needed && goto_bin;
        }
    };

    [[nodiscard]] static BinPurgeMacros bin_purge_macros(const helix::PrinterDiscovery& hw);

    /// Home if needed, then go over the bin; empty without the bin macros. Never homes while @p
    /// job_holds_machine: `_G28` probes down into the paused part.
    [[nodiscard]] static std::string bin_purge_preamble(const BinPurgeMacros& macros,
                                                        bool job_holds_machine);

    /// Over the bin with the stock purge when the printer has both, else an extruder move in place
    /// at 10 mm/s, slowed until the strand flows no more than @p max_flow_mm3_s (0 = unknown).
    /// Never homes: a runout is a paused job.
    [[nodiscard]] static std::string runout_purge_gcode(const BinPurgeMacros& macros,
                                                        float max_flow_mm3_s = 0.0f,
                                                        float filament_diameter_mm = 1.75f);

    /// What the runout recovery dialog offers, from the state it is built in.
    struct RunoutRecoveryInputs {
        /// The toolhead switch reads filament: Resume can carry on.
        bool head_has_filament = false;
        /// Empty when no load is safe: no lane to name, or print_blocks_filament_load().
        std::string load_gcode;
        std::string purge_gcode; ///< runout_purge_gcode()
        std::string unlock_gcode;
        /// Neither Load nor Recover is offered.
        bool unit_offline = false;
    };

    /**
     * @brief The runout recovery actions.
     *
     * Head empty: zMod's RESUME refuses while its head switch reads empty, so
     * Load leads when it is offered and Resume never does. Head loaded: Resume
     * leads. Purge and the danger Recover follow in both.
     */
    [[nodiscard]] static std::vector<helix::RecoveryAction>
    runout_recovery_actions(const RunoutRecoveryInputs& in);

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::AD5X_IFS;
    }
    /// A selector whose lanes each keep their own tube through it.
    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::LINEAR;
    }

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // The four tubes meet in a combiner just above the toolhead.
        t.hub_on_toolhead = true;
        // slot_status_locked() marks the seated lane from the same active lane and head sensor
        // filament_loaded comes from, and it survives a runout that empties the lane's port while
        // filament is still at the toolhead (#995, #1199).
        t.has_per_slot_loaded_authority = true;
        // Both toolhead macros open with `_G28`, which homes only an unhomed toolhead, and then
        // cross the bed on their own (`_GOTO_TRASH`, `_SBROS_TRASH`, `_CLEAR_REZINA`). During a job
        // that reaches the part and trips ZCONTROL_AUTO, which shuts Klipper down, so unload and
        // tool change are refused while paused too, and a load unless the toolhead reads homed: it
        // is the way out of a runout.
        t.filament_ops_self_home = true;
        // INSERT_PRUTOK_IFS heats to the lane's own material.
        t.supports_auto_heat_on_load = true;
        t.supports_auto_heat_on_unload = true;
        t.supports_force_eject = true;
        // The extruder-only clear (kClearToolheadSlot), after unload_lane_question().
        t.can_clear_unaccounted_toolhead = true;
        // Only while paused, and 30 to 180 s after the sensor, so the runout toast stays the first
        // notice during a print.
        t.raises_runout_fault = true;
        t.parks_filament_off_toolhead_when_idle = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    /// The module's IFS_LOAD is unverified and keeps the refusal while paused.
    [[nodiscard]] bool self_home_skipped_when_homed() const override {
        return !ifs_module_live_.load();
    }

    /// Every load first takes out whatever the head holds, the seated lane included, and skips that
    /// only on an empty head sensor.
    [[nodiscard]] bool load_unloads_toolhead_now() const override;

    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// The lessWaste tool table; lane per tool without one.
    [[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override;

    [[nodiscard]] AmsError link_refusal() const override;
    void refresh_translated_texts() override;
    [[nodiscard]] bool is_bypass_active() const override;

    /// Stays true for the active lane after a runout emptied the head sensor: that is when the user
    /// needs Unload (#995).
    [[nodiscard]] bool can_unload_from_toolhead(int slot_index) const override;

    [[nodiscard]] bool slot_unloads_to_toolhead(int slot_index, bool loaded_hint) const override;

  protected:
    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;
    void on_job_started_locked(const JobRequest& want, const JobPlan& plan) override;
    void on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) override;
    void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) override;
    [[nodiscard]] AmsSystemInfo system_info_locked() const override;
    void expire_action_locked() override;
    /// The module reports its load and its unload one after the other. A Z-Mod change is one
    /// action from its start to its end.
    [[nodiscard]] std::chrono::seconds action_budget(AmsAction action) const override {
        return action == AmsAction::SELECTING ? kZmodChangeLimit : std::chrono::seconds(90);
    }
    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;
    void record_edit_locked(int slot_index, const SlotInfo& edited) override;
    AmsError send_edit(int slot_index, const std::string& command,
                       helix::SharedCallback<void()> taken,
                       helix::SharedCallback<void(const MoonrakerError&)> refused) override;
    /// Ejects the lane when what was asked for is not at the toolhead.
    AmsError do_unload_filament(int slot_index) override;

  public:
    /// INSERT_PRUTOK_IFS takes the seated lane out by itself, at that lane's own temperature
    /// (zmod_ifs.py cmd_IFS_REMOVE_CURRENT_PRUTOK).
    [[nodiscard]] bool needs_unload_before_load(const AmsSystemInfo& info,
                                                int target_slot) const override {
        (void)info;
        (void)target_slot;
        return false;
    }

    /// A cold retract of one idle lane toward its spool (#996). It ignores the lane's sensor, so it
    /// also frees a snapped piece. Refused for the lane at the toolhead.
    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        return true;
    }

    /// On stock Z-Mod it also releases the operation lock with IFS_UNLOCK, which moves nothing: a
    /// failed operation leaves the IFS locked and the next load would hang. A driver fault of the
    /// module stays until recover().
    AmsError clear_fault(int slot_index) override;
    /// reset() already sends what clear_fault() would.
    [[nodiscard]] bool reset_retires_fault() const override {
        return true;
    }
    void on_klipper_restarted() override;

    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    void set_discovery(const helix::PrinterDiscovery& discovery) override;
    [[nodiscard]] std::string purge_preamble_gcode(bool job_holds_machine) const override;

    /// From the head switch alone; nullopt until it has reported.
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;

    /// Asks when no record names the lane in the toolhead: the lanes holding filament plus an
    /// extruder-only clear, or only the clear.
    [[nodiscard]] UnloadLaneQuestion unload_lane_question() const override;

    /// How a toolhead unload finds its lane (#1324).
    enum class UnloadLaneVerdict {
        NotToolhead, ///< head reads empty: the cold lane-eject routing applies
        UnloadLane,  ///< a record names the lane: unload it, no question
        ConfirmLane, ///< one lane holds filament: ask the user to confirm it
        PickLane,    ///< several lanes hold filament: ask which one
        ConfirmClear ///< no lane holds filament: ask to confirm an extruder-only clear
    };

    /// What native Z-Mod's unload needs before it names the right lane, by what Adventurer5M.json
    /// last said FFMInfo.channel was.
    enum class NativeLaneDispatch {
        AsRecorded,      ///< the file already records this lane
        Declare,         ///< the file records 0: declare the lane first
        RecordUnread,    ///< the file has not been read: nothing is known
        NoRecord,        ///< the file was read and has no FFMInfo.channel
        RecordNamesOther ///< the file records a different lane
    };

    /// @p lane is 0-based; @p file_channel is 1-based, 0 for none, nullopt when the file has no
    /// such record.
    [[nodiscard]] static NativeLaneDispatch native_lane_dispatch(int lane, bool file_read,
                                                                 std::optional<int> file_channel);

    struct UnloadLaneInputs {
        /// Standalone IFS module; false is native ZMOD.
        bool module = false;
        /// The lane a record names: active slot, seated channel, FFMInfo.channel or the remembered
        /// lane. 0-based, -1 for none.
        int recorded_lane = -1;
        /// The module's `ifs_at_hub`, 0-based, -1 for none. Z-Mod keeps no such record.
        int at_hub_lane = -1;
        std::array<bool, kMaxPorts> present{};
        bool head_loaded = false;
    };

    struct UnloadLaneDecision {
        UnloadLaneVerdict verdict = UnloadLaneVerdict::NotToolhead;
        /// The lane for UnloadLane and ConfirmLane, else -1.
        int lane = -1;
    };

    [[nodiscard]] static UnloadLaneDecision decide_unload_lane(const UnloadLaneInputs& in);

    /// None while has_ifs_vars_ is false: rows an uninstalled plugin left behind do not count.
    [[nodiscard]] IfsPlugin get_plugin() const;

    /// The plugin's `variable_backup`; nullopt without a plugin or when its macro never carried it,
    /// which is unknown, not off.
    [[nodiscard]] std::optional<bool> plugin_backup_enabled() const;

    [[nodiscard]] bool runout_active() const;

    // Endless spool
    //
    // The cross-backend view of what get_plugin() / plugin_backup_enabled()
    // already know, and the ONLY path this state takes to the UI. There are no
    // AD5X-specific subjects: AmsState publishes `ams_endless_state` /
    // `ams_endless_text` from these capabilities for every backend, and a
    // per-firmware subject could only ever describe one printer's answer.

    /**
     * @brief IFS auto-switchover as a shared capability.
     *
     * Three modes, all `Available` — switchover exists in stock zMod too:
     *   - stock zMod (`!has_ifs_vars_`): `ANALOG_PRUTOK` runs unconditionally
     *     on head runout. `FirmwareManaged` / `provider="zmod"` / always-on.
     *   - bambufy: `variable_backup` (default on) gates `_RUNOUT_HEAD`.
     *     `PluginReadOnly` / `provider="bambufy"`.
     *   - lessWaste: `variable_backup` (default off) gates `_RUNOUT_HEAD`.
     *     `PluginReadOnly` / `provider="lessWaste"`.
     * `enabled` mirrors `variable_backup` including its genuine Unknown on the
     * two plugin paths; stock zMod has no toggle, so it reports a definite On.
     *
     * Deliberately **read-only** rather than editable: `backup` is never written
     * today, and `write_ifs_var()` rides the same `_IFS_VARS` unknown-command
     * latch that has already been seen to drop out from under us mid-session -
     * an editable toggle would silently stop working with no way to tell.
     *
     * get_endless_spool_config() is deliberately NOT overridden either: the
     * firmware computes the match at runout time (find_backup_slot_locked) and
     * stores no per-slot relation, so the base's empty relation is the honest
     * answer. endless_spool_backup_eligibility() is where the rule is exposed.
     *
     * @note Takes `mutex_`; callers must NOT hold it.
     */
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    /// Read-only on a plugin: _IFS_VARS can stop being a known command in mid-session, and a switch
    /// that silently does nothing is worse than none. The firmware picks the lane when the runout
    /// happens and stores no pairing, so get_endless_spool_config() stays empty. Takes mutex_.
    get_endless_spool_capabilities() const override;

    /**
     * @brief The AD5X switchover rule, not the generic material-compatibility one.
     *
     * Exact material AND exact colour AND the port reporting filament present -
     * the same three conditions find_backup_slot_locked() applies, sharing one
     * implementation so the advertised rule and the enforced rule cannot drift.
     *
     * @note Takes `mutex_`; callers must NOT hold it.
     */
    [[nodiscard]] helix::printer::BackupEligibility
    /// Same material, same color and filament in the port, as the firmware decides it. Takes
    /// mutex_.
    endless_spool_backup_eligibility(int slot_index, int backup_slot) const override;

  protected:
    /// Caller holds mutex_.
    [[nodiscard]] std::vector<helix::RecoveryAction> build_recovery_actions() const override;

  public:
    [[nodiscard]] OperationStepModel get_operation_step_model(StepOperationType op) const override;
    [[nodiscard]] lv_subject_t* get_operation_step_index_subject(StepOperationType op) override;

    void request_resync() override;

    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    /// Empty when neither firmware has a tool table to read.
    [[nodiscard]] std::vector<int> get_tool_mapping() const override;

    /// The IFS reads no spool identity, so a lane's spool link can be stale after a swap;
    /// HelixScreen must not mark it as used in Spoolman by itself (#1071).
    [[nodiscard]] bool manages_active_spool() const override {
        return true;
    }

    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::Native;
    }

    /// A tool table exists (the module's tool_map, or a plugin's _IFS_VARS), or the print start
    /// carries the map itself.
    [[nodiscard]] bool remap_ready() const override;
    [[nodiscard]] bool owns_tool_mapping_table() const override;

    /// Each slot as its 1-based IFS port, where the print start takes the map
    /// (helix::print_start).
    [[nodiscard]] helix::PrintStartParams
    print_start_params(const std::map<int, int>& tool_slots) const override;

    [[nodiscard]] bool auto_unloads_after_print() const override {
        return true;
    }

    [[nodiscard]] std::optional<std::vector<std::string>> get_supported_materials() const override;

    // Firmware-specific aliases for the shared normalize_material() pipeline.
    // AD5X treats SILK as distinct from PLA, but the shared filament DB
    // groups silk variants under compat_group "PLA" (most printers don't
    // make that distinction), so without these aliases "Silk PLA" would
    // collapse to "PLA" instead of "SILK".
    [[nodiscard]] std::vector<std::pair<std::string, std::string>>
    /// Silk is a type of its own here; the shared filament database groups it under PLA.
    get_material_aliases() const override;

    using ZColorSlot = helix::ad5x::ZColorSlot;
    using ZColorSilentResult = helix::ad5x::ZColorSilentResult;

  protected:
    void on_started() override;
    void on_stopping() override;
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS AD5X-IFS]";
    }

    SlotInfo* cached_slot_locked(int slot_index) override;
    SlotInfo* identity_slot_locked(int slot_index) override;
    [[nodiscard]] const SlotInfo* slot_info_locked(int slot_index) const override {
        const auto* entry = slots_.get(slot_index);
        return entry ? &entry->info : nullptr;
    }

    /// Clears what the firmware never states (brand, names, catalog pick, vendor id) before the
    /// records are laid over it, so a dropped record stops showing. The spool link stays:
    /// slot_still_bound_to() needs it to route the server's next answer.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;

  private:
    friend class Ad5xIfsTestAccess;
    friend class Ad5xPerSlotLoadedHelper;

    void apply_save_variables_locked(const helix::ad5x::SaveVariables& parsed);
    /// True when something we publish changed.
    bool apply_ifs_tool_map_locked(const helix::ad5x::ToolMap& parsed);
    /// Put tool_map_ on the slots' mapped_tool.
    void rebuild_slot_tool_mapping_locked();
    /// T0..T3 to lanes 1..4, every higher tool unmapped.
    void install_identity_tool_map_locked();
    /// The plugin is gone: its rows stay in save_variables, so the tool map is worked out again
    /// here.
    void demote_ifs_vars_locked();
    void apply_ifs_vars_macro_absent_locked();
    void parse_port_sensor(int port_1based, bool detected);
    void parse_head_sensor(bool detected);
    /// The head's state from GET_ZCOLOR's "Extruder:" line, for firmware that publishes no head
    /// sensor (#1065). "None" clears it only when the lane's port agrees: some firmware drops the
    /// lane after a runout with filament still seated (#995). True when head_filament_ changed.
    bool derive_head_loaded_from_summary_locked(const ZColorSilentResult& result);
    /// Our own unload ended: the toolhead is empty even though the lane's port still reads
    /// filament, which parks there.
    void clear_head_loaded_after_unload_locked();
    /// The one rule for a toolhead unload against a cold eject, shared by unload_route_locked() and
    /// eject_lane()'s refusal. Leans toward "loaded": a cold eject of seated, uncut filament grinds
    /// it (#981), while a needless unload is a no-op.
    /// The firmware's own check reads the ADC `temperature_sensor filamentValue` (zmod_ifs.py
    /// get_extruder_sensor), which HelixScreen does not subscribe to.
    [[nodiscard]] bool head_empty_for_unload_routing_locked() const;

    /// The remembered seated lane, while it still holds filament.
    [[nodiscard]] std::optional<int> remembered_unload_lane_locked() const;

    [[nodiscard]] UnloadLaneDecision unload_lane_decision_locked() const;

    [[nodiscard]] static std::string clear_toolhead_gcode(bool module_live, int nozzle_target_deci);

    /// The nozzle's own target when the clear accepts it, else the fallback.
    [[nodiscard]] static int clear_toolhead_temp_c(int nozzle_target_deci);

    [[nodiscard]] static std::string no_lane_record_message();
    /// Once: the `filament_<NAME>: <TEMP>` types of [zmod_ifs] in /mod_data/user.cfg.
    void fetch_user_cfg_materials();
    /// Once: /mod_data/filament.json, each type's tube length and feed speed for eject_lane().
    void fetch_filament_json();
    void parse_filament_json(const std::string& content);
    void update_slot_from_state(int slot_index);

    [[nodiscard]] SlotStatus slot_status_locked(int slot_index) const;
    /// A color the firmware changed on its own (its screen, a console command) is copied into the
    /// lane's record, so OrcaSlicer reads the same. Never a sign of a swapped spool: brand, spool
    /// and weights stay. The first reading is only a baseline, and nullopt is "no reading": pure
    /// black is a real color. Called before the record is laid over the slot. True when the record
    /// was updated.
    bool check_external_color_change(int slot_index, std::optional<uint32_t> observed_color,
                                     bool slot_has_filament);
    /// The same for the type, which can change with the color left alone. Empty is "no reading".
    bool check_external_type_change(int slot_index, const std::string& observed_material,
                                    std::optional<uint32_t> observed_color, bool slot_has_filament);
    /// Drop the temperatures a person set once the firmware states another material.
    void drop_outgoing_temps_locked(int slot_index, const std::string& observed_material);
    /// True when the record changed. Counts the sync for the _IFS_VARS push.
    bool sync_override_to_firmware_locked(int slot_index, uint32_t firmware_color,
                                          const std::string& firmware_material);
    void on_lane_records_read_locked() override;
    void configure_lane_record_store_locked(helix::ams::FilamentSlotOverrideStore& store) override;
    [[nodiscard]] static helix::ams::ExtrasFields private_extras_fields();
    void refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) override;
    /// The first answer opens the lane record store; a changed one opens it again on the other
    /// namespace. Main thread, without mutex_.
    void apply_lane_writer_status(const nlohmann::json& status);
    /// @p attempt is 1-based. Main thread.
    void query_lane_writer(int attempt);
    void schedule_lane_writer_query(int attempt, uint32_t delay_ms);
    void register_lane_writer_ready_listener();
    static constexpr const char* kLaneWriterReadyHandler = "ifs_lane_writer_ready_watcher";
    /// Copy HelixScreen's own lane_data notes into an empty private store, once both are read.
    void carry_over_lane_extras_locked();
    /// lane_data, or kOverrideNamespace when the firmware writes lane_data. Main thread, without
    /// mutex_.
    void open_ifs_lane_records(bool firmware_writes);
    void adopt_own_lane_extras(const nlohmann::json& namespace_doc);
    /// True when a slot's reading changed on a firmware that writes lane_data.
    bool apply_firmware_identities_locked(const nlohmann::json& status);
    /// What the module's edit command says about the spool, on a firmware that writes lane_data;
    /// empty elsewhere.
    [[nodiscard]] std::string firmware_identity_params_locked(int slot_index,
                                                              const SlotInfo& before,
                                                              const SlotInfo& edited,
                                                              const std::string& material) const;
    void parse_adventurer_json(const std::string& content);
    void read_adventurer_json();
    void register_zcolor_listener();
    /// True when the line belongs to our own GET_ZCOLOR answer. That answer echoes RUN_ZCOLOR and
    /// CHANGE_ZCOLOR, and taking it for an outside change would ask again without end.
    bool on_gcode_response_line(const std::string& line);
    /// A row of Z-Mod's color menu states one lane's current color and type, ahead of the file
    /// (#1065):
    /// // action:prompt_button 1: SILK|RUN_ZCOLOR SLOT=1 HEX=F330F9 TYPE=SILK|primary|F330F9
    /// True when one was recognized. Caller must NOT hold mutex_.
    bool apply_color_menu_slot_row(const std::string& line);
    void register_klippy_ready_listener();
    /// After a Klipper restart, which can add or remove the plugin.
    void recheck_ifs_vars_macro();
    void unregister_moonraker_listeners();
    void schedule_json_reread();
    /// Remembers the body; true when it differs from the last.
    bool note_json_content(const std::string& content);
    /// Asks the firmware for more only when the file changed: the download is invisible in the
    /// console, GET_ZCOLOR is not.
    void poll_adventurer_json();
    /// True when @p content differed from the last body. Main thread.
    bool apply_json_content(const std::string& content, const char* reason);
    void on_vendor_state(const nlohmann::json& payload);
    /// Reads the file once when the plugin's answer owes a read. Main thread.
    void refresh_vendor_push();
    /// True when the frame carried zmod_ifs or zmod_color. Call without mutex_.
    bool apply_zmod_status_objects(const nlohmann::json& status);

    /// Coming back reads the IFS objects again: a diff frame does not repeat an unchanged value.
    /// Call without mutex_.
    void note_ifs_available(bool available);
    /// Read zmod_ifs and zmod_color whole. Past the last retry the lanes stay unknown until a frame
    /// carries Ports.
    void refresh_zmod_status_objects(int attempt = 1);
    void retry_zmod_status_refresh(int attempt, const std::string& why);
    /// False: presence is unknown and lane actions are refused.
    [[nodiscard]] bool ifs_answering() const {
        return ifs_available_.load() && !ifs_ports_stale_.load();
    }
    [[nodiscard]] bool head_reads_loaded_locked() const {
        return head_filament_ || (head_switch_seen_ && head_switch_present_);
    }
    [[nodiscard]] std::string with_link_note(std::string detail) const;

    /// True when the frame carried `ifs` or `ifs_materials`. Call without mutex_.
    bool apply_ifs_module_objects(const nlohmann::json& status);

    /// END_CHANGE_FILAMENT.last_data.channel names the target tool during a Z-Mod filament change,
    /// its own runout swap included, and 99 otherwise. Meanwhile the backend reports SELECTING and
    /// an emptying head is a change, not a runout.
    void apply_zmod_change_macro_locked(const nlohmann::json& status);

    void query_zcolor_silent();
    void schedule_zcolor_query(const char* reason = "unknown");
    void finalize_zcolor_response();
    void apply_zcolor_result(const ZColorSilentResult& result);

    std::string build_color_list_value() const;
    std::string build_type_list_value() const;
    /// The `_IFS_VARS colors=` / `types=` list. bambufy keeps 4 entries by port, lessWaste
    /// kToolMapSize entries by tool; a short list truncates its arrays (#1247). @p override_slot
    /// takes @p override_value, empty included, in place of the printer's last reading.
    std::string build_ifs_list_value(bool colors, int override_slot = -1,
                                     const std::string& override_value = {}) const;
    std::string build_tool_map_value() const;
    /// Send whole lists after a truncated lessWaste array was read back. Call without mutex_: the
    /// send blocks.
    void dispatch_ifs_vars_repair();
    AmsError write_ifs_var(const std::string& key, const std::string& value);
    /// Send both lists to the plugin's _IFS_VARS. A failure is only logged: the file is what
    /// counts.
    void push_ifs_vars(const std::string& colors, const std::string& types,
                       const std::string& suffix = {});
    /// Put @p fields (ffm_fields_for_slot()) into the file's FFMInfo.
    AmsError write_adventurer_json(int slot_index, const std::string& fields);
    /// The same on the printer itself. Moonraker's upload there renames across mount points and
    /// corrupts the file, and Klipper does not start without it.
    AmsError write_adventurer_json_local(int slot_index, const std::string& fields);
    void detect_local_adventurer_json_path();
    void detect_load_unload_completion(bool head_detected);

    /// Starts head_empty_since_ on a present-to-absent edge only; filament coming back clears the
    /// runout.
    void note_head_switch_reading_locked(bool detected);

    /// A head that empties within kRunoutOpSuppression belongs to this command, not to a runout.
    void note_filament_op_dispatch_locked();

    /// Raises or clears the runout of a paused print nobody is attending (#1250). True when that
    /// changed.
    bool evaluate_runout_locked();

    void clear_runout_locked(const char* why);
    /// Drop the driver fault and the runout.
    void retire_fault_locked(const char* why);
    /// The module's last activity was driver_error. Guarded by mutex_.
    bool module_driver_fault_ = false;

    /// Says whether the printer will switch to a backup spool by itself.
    [[nodiscard]] std::string build_runout_detail_locked() const;

    /// The lane the firmware would pick for @p runout_slot, -1 for none.
    [[nodiscard]] int find_backup_slot_locked(int runout_slot) const;

    [[nodiscard]] bool backup_eligible_locked(int slot, int candidate) const;

    /// Longer with a plugin that switches lanes: its own recovery takes minutes on a paused print.
    [[nodiscard]] std::chrono::seconds runout_confirm_delay_locked() const;

    /// True when something we publish changed.
    bool apply_ifs_vars_macro_locked(const helix::ad5x::IfsVarsMacro& macro);

    [[nodiscard]] int backup_state_locked() const;

    /// What the job of ours under way has been seen to do. The firmware names no phase, so the
    /// extruder's temperature and the head sensors stand in for one:
    ///   Unload: heat, cut once at temperature, retract once the head reads empty.
    ///   Load:   heat, feed once at temperature, purge once the head reads filament.
    /// Guarded by mutex_, like all the state below.
    struct IfsPhaseTracker {
        bool is_unload = false;
        bool swap = false; ///< a load that first takes another lane out
        bool reached_target_once = false;
        bool seen_head_drop = false;
        bool seen_head_rise = false;
        int target_deci = 0; ///< tenths of a degree, 0 = unknown
    };
    IfsPhaseTracker phase_tracker_;
    int last_extruder_temp_deci_ = 0;
    int last_extruder_target_deci_ = 0;

    void set_phase_heat_target_locked(int target_deci, int temp_deci);
    void on_extruder_temp_locked(int temp_deci, int target_deci);
    void on_head_transition_locked(bool detected);

    /// What the firmware does on its own, beside any job of ours: the module's activity, a Z-Mod
    /// filament change (SELECTING), the module's driver fault (ERROR, until it is retired).
    AmsAction reported_action_ = AmsAction::IDLE;
    std::string reported_detail_; ///< a catalog key or the firmware's own words
    std::chrono::steady_clock::time_point reported_since_{};
    void report_firmware_locked(AmsAction action, std::string detail = {});
    /// Works out action, step and status line from the job under way, the runout and
    /// reported_action_, and hands them to the engine.
    void show_action_locked();

    /// Where an unload of one slot goes.
    struct UnloadRoute {
        enum class To : uint8_t {
            Refused,
            Lane,          ///< not at the toolhead: a cold eject of the lane
            Toolhead,      ///< heat, cut, and back into the lane
            ClearToolhead, ///< the extruder alone, touching no lane
        };
        To to = To::Refused;
        int lane = -1; ///< -1 with Toolhead: whichever the firmware has active
        AmsError refusal;
        bool declare_lane = false;  ///< Z-Mod's record has to be given the lane first
        bool record_unread = false; ///< refused until the lane record is read
    };
    /// The one rule for what an unload does, asked by the menu's label and by the unload.
    [[nodiscard]] UnloadRoute unload_route_locked(int slot_index) const;
    [[nodiscard]] AmsError plan_unload_locked(int slot_index, JobPlan& plan) const;
    [[nodiscard]] AmsError plan_bypass_locked(bool on, JobPlan& plan) const;
    /// Keep the user's own feed settings for the way back from direct feed.
    void save_direct_feed_settings_locked();

    int find_first_tool_for_port(int port_1based) const;

    /// active_tool_ through tool_map_ to system_info_.current_slot.
    void recompute_current_slot_locked();

    /// Remember the seated lane across a power cycle, which makes the firmware forget it (#1065).
    /// Negative clears it.
    void persist_seated_slot_locked(int slot0);

    /// The remembered lane never names another lane than the module's record (#1897).
    void sync_remembered_lane_to_module_locked();

    /// The module has published `ifs_loaded` and no plugin owns the tool map.
    bool module_owns_seated_lane_locked() const;

    /// The firmware keeps naming an ejected lane as seated; without this Unload stays offered until
    /// the next poll. True when it changed state.
    bool clear_seated_if_ejected_locked(int slot_index);

    void log_seated_state_locked(const char* where) const;

  private:
    void note_phase_progress_locked();

    /// "less_waste" or "bambufy", by the save_variables rows present.
    std::string var_prefix_ = "less_waste";
    std::array<std::string, kMaxPorts> colors_;    // Hex strings: "FF0000"
    std::array<std::string, kMaxPorts> materials_; // Material names: "PLA"

    /// Type to {tube length, feed speed} from filament.json; the default entry serves any other
    /// type.
    std::map<std::string, std::pair<int, int>> filament_eject_params_;
    std::pair<int, int> filament_eject_default_{1000, 1200};
    /// False for good after a 404.
    std::atomic<bool> filament_json_supported_{true};
    /// Types beyond the stock ones, from bambufy_custom_types and user.cfg. A mutex of its own,
    /// because normalize_material() reads them with mutex_ held; taken after mutex_.
    mutable std::mutex custom_types_mutex_;
    std::vector<std::string> custom_material_types_;
    std::array<int, kToolMapSize> tool_map_;    // tool_map_[tool] = port, kUnmappedPort for none
    std::array<bool, kMaxPorts> port_presence_; // Per-port filament sensor state
    /// Written under mutex_ by apply_port_count_locked().
    std::atomic<int> port_count_{kDefaultPorts};
    /// True when the count changed.
    bool apply_port_count_locked(int count);
    [[nodiscard]] bool valid_port(int port) const {
        return port >= 1 && port <= port_count_.load();
    }
    [[nodiscard]] bool valid_slot(int slot_index) const {
        return slot_index >= 0 && slot_index < port_count_.load();
    }
    /// A port's first reading is a baseline, never an insert.
    std::array<bool, kMaxPorts> presence_observed_{};

    /// Offers the spool a port held before when filament goes back in. Not on an edge read from the
    /// file (@p sensor_edge false): its colors outlive an eject, and our own edit writes it.
    void note_presence_transition_locked(int slot_index, bool was_present, bool now_present,
                                         bool sensor_edge = true);
    /// An ejected lane's port reads occupied for another 25 to 100 s, which must not pass for a new
    /// spool. The hold ends at the first empty reading, or at an occupied one after the eject
    /// finished: the filament never left.
    enum class EjectHold : uint8_t { None, Running, Finished };
    std::array<EjectHold, kMaxPorts> eject_hold_{};
    // The silk sensor lags the end of the retract by about a second.
    static constexpr uint32_t kEjectSettleMs = 1500;
    /// An occupied reading is the eject still running. An empty one releases the hold.
    bool eject_holds_reading_locked(size_t idx, bool detected);
    void on_eject_finished(int slot_index);
    void judge_ejected_port(int slot_index);
    int active_tool_ = -1; // -1 = none
    /// IFS_STATUS Chan, 1-based, 0 for none. Kept apart from current_slot, which comes through the
    /// tool table and can disagree on a plugin.
    int seated_chan_ = 0;
    /// FFMInfo.channel, 1-based, 0 for none: the record the firmware's own unload reads. It
    /// outranks Chan, which also moves when a lane is only picked in the color menu (#1065).
    int ffm_channel_ = 0;
    bool ffm_file_read_ = false;
    /// The same exactly as the file last said it: an eject zeroes ffm_channel_ here while the file
    /// keeps the lane. nullopt without a record.
    std::optional<int> ffm_file_channel_;
    /// The last lane seen at the toolhead (0-based), restored after a power cycle when the head is
    /// loaded and that port still reads filament.
    std::optional<int> persisted_seated_slot_;
    /// The module's `ifs_at_hub` (1-based): the lane in the shared path, claimed before the feed,
    /// so a failed load leaves it.
    int module_at_hub_ = 0;
    /// The module's `ifs_loaded` (1-based, 0 = none); nullopt while never published. Read before
    /// the module latch, since that frame can come first.
    std::optional<int> module_loaded_;
    /// False: a Chan of 0 with a loaded head is a firmware that forgot its lane in the power cycle.
    /// True: it means nothing is seated.
    bool seated_resolved_since_boot_ = false;
    /// IFS_STATUS has reported Ports. From then on the file's colors never stand for presence, and
    /// IFS_STATUS is asked even where GET_ZCOLOR is not (#981).
    std::atomic<bool> ifs_status_ports_seen_{false};
    bool external_mode_ = false;
    /// Stock Z-Mod's direct-feed settings from the latest save_variables frame.
    std::optional<zmod_direct_feed::Settings> zmod_feed_;
    /// SAVE_ZMOD_DATA is defined. Set once by set_discovery().
    bool has_zmod_settings_macro_ = false;
    /// The plugin's macro is defined, so it owns bypass. Set once by set_discovery().
    bool has_ifs_vars_macro_ = false;
    /// What a bypass command asked for, shown until a frame shows it, the command fails, or a frame
    /// after its answer shows otherwise.
    std::optional<bool> bypass_pending_;
    bool bypass_write_answered_ = false;
    [[nodiscard]] bool firmware_bypass_locked() const;
    /// False on the module and before either firmware mode is seen: bypass is then only a flag
    /// here.
    [[nodiscard]] bool firmware_switches_bypass_locked() const;
    void settle_bypass_pending_locked();
    /// Where the user's settings wait while direct feed is on. Main thread.
    std::unique_ptr<zmod_direct_feed::SavedSettingsStore> direct_feed_store_ =
        std::make_unique<zmod_direct_feed::ConfigSavedSettingsStore>();
    [[nodiscard]] bool zmod_direct_feed_applies_locked() const;
    bool head_filament_ = false;
    /// The head switch alone, latched once it reports; without one (motion sensor only) the head
    /// never counts as proven empty.
    bool head_switch_seen_ = false;
    bool head_switch_present_ = false;

    /// Set on an edge, not a level: a printer that starts up paused with an empty toolhead has no
    /// runout.
    std::optional<std::chrono::steady_clock::time_point> head_empty_since_;
    std::chrono::steady_clock::time_point last_filament_op_dispatch_{};
    bool runout_active_ = false;
    /// The lane seated when the toolhead emptied, taken as the fault is raised: the firmware drops
    /// its pointer on a runout.
    int runout_slot_ = -1;
    static constexpr std::chrono::seconds kRunoutConfirmDelay{30};
    static constexpr std::chrono::seconds kRunoutConfirmDelayWithBackup{180};
    static constexpr std::chrono::seconds kRunoutOpSuppression{30};

    helix::printer::SlotRegistry slots_;

    bool has_per_port_sensors_ = false;

    /// The plugin's _IFS_VARS works. False on native Z-Mod, which keeps color and type in the file.
    bool has_ifs_vars_ = false;

    /// A `printer.ifs` frame carried tool_map: that table is then the one read and written.
    bool ifs_tool_map_live_ = false;

    /// True until the plugin's macro is seen, so rows it left in save_variables cannot arm
    /// has_ifs_vars_. Set again when a Klipper restart or an unknown-command answer shows it gone.
    /// Klipper answers `{}` for a missing object.
    bool ifs_macro_confirmed_missing_ = true;

    std::optional<bool> ifs_backup_variable_;

    /// The plugin releases the lane clamps after a restart by itself. Only logged (#1247).
    std::optional<bool> ifs_unlock_after_boot_;

    /// handle_status() sends the repair once it has let go of mutex_.
    bool ifs_vars_repair_staged_ = false;

    std::atomic<bool> reread_pending_{false};

    /// One edit repeats its trigger lines two dozen times, so they are logged as one count. Menu
    /// renders are counted apart: nobody has picked anything yet. Main thread.
    int external_change_burst_count_ = 0;
    int menu_render_burst_count_ = 0;

    /// So "Loaded N slots" is logged at INFO only when the lanes changed.
    std::string last_parsed_signature_;

    std::atomic<bool> zcolor_query_active_{false};
    std::atomic<bool> zcolor_query_pending_{false};
    /// One debounce worker at a time; later callers only set zcolor_query_pending_.
    std::atomic<bool> zcolor_schedule_armed_{false};
    /// Cleared for the session by an answer in dialog form.
    std::atomic<bool> zcolor_silent_supported_{true};
    /// A real silent answer was seen, so a later dialog is the user's own color menu (#981).
    std::atomic<bool> zcolor_silent_confirmed_{false};
    std::mutex zcolor_buffer_mutex_;
    std::vector<std::string> zcolor_response_buffer_;
    /// Read by tests, like the next.
    std::atomic<uint32_t> zcolor_schedule_count_{0};
    std::atomic<uint32_t> zcolor_worker_submit_count_{0};
    /// Which operation asked, for the log. Main thread.
    const char* zcolor_query_reason_pending_ = "unknown";
    const char* zcolor_query_reason_active_ = "unknown";

    std::atomic<bool> json_poll_in_flight_{false};
    std::atomic<bool> json_poll_supported_{true};
    std::string last_json_content_; // protected by mutex_
    helix::VendorStateTracker vendor_push_;
    static constexpr const char* kVendorPushFeature = "vendor_ad5x";
    static constexpr const char* kVendorPushVendor = "ad5x";
    static constexpr int kVendorPushMinVersion = 1;

    /// How long a job of ours may show no progress before "Working…" replaces the temperature.
    static constexpr std::chrono::seconds kNoProgressLimit{8};
    std::chrono::steady_clock::time_point last_phase_progress_time_;
    int last_progress_temp_deci_ = 0;

    std::chrono::steady_clock::time_point last_json_poll_kick_{};

    // RAW_PRINT_STATE_OK: names the wire state this member caches.
    // PrintJobState::PRINTING at the previous status frame.
    bool json_poll_was_printing_ = false;
    /// A frame carried zmod_ifs or zmod_color: the firmware pushes, and the file and GET_ZCOLOR
    /// polls stand down.
    std::atomic<bool> zmod_status_live_{false};
    /// zmod_ifs `available`; true where the firmware does not publish it. While false, Ports and
    /// Chan are old readings.
    std::atomic<bool> ifs_available_{true};
    /// From the IFS going down to the first port reading after it is back.
    std::atomic<bool> ifs_ports_stale_{false};
    /// The last Chan a frame carried: a diff frame omits an unchanged one, and
    /// apply_zcolor_result() reads presence only beside a Chan.
    std::optional<int> zmod_last_chan_;
    /// A frame carried `ifs` or `ifs_materials`: the standalone module owns the printer.
    std::atomic<bool> ifs_module_live_{false};
    /// Set once by set_discovery() before start(), then read without a lock.
    BinPurgeMacros bin_purge_macros_;
    /// Set once by set_discovery().
    bool print_start_takes_tool_slots_ = false;
    /// Z-Mod's own AFC emulation is on, so a pick also updates its lane map with SET_MAP. Set by
    /// set_discovery().
    bool keeps_afc_lane_map_ = false;
    /// The firmware may write lane_data itself, so the lane record store waits for its answer. Set
    /// by set_discovery().
    bool lane_writer_awaited_ = false;
    std::vector<std::string> lane_writer_objects_;
    /// The answer the store was opened for. Main thread.
    std::optional<bool> firmware_writes_lane_records_;
    /// The spool each slot's status states.
    std::map<int, helix::lane_writer::SlotIdentity> firmware_identities_;
    /// Counts starts and stops of the ask, so an answer from an earlier one does nothing. Main
    /// thread.
    uint64_t lane_writer_session_ = 0;
    bool lane_writer_waits_for_klippy_ = false;
    /// nullopt until lane_data is read, and until the private store's first read lands.
    std::optional<std::unordered_map<int, helix::ams::FilamentSlotOverride>> own_lane_extras_;
    std::optional<bool> private_store_empty_;
    bool lane_extras_carried_ = false;
    /// Like zmod_last_chan_, for `active_channel`.
    std::optional<int> module_last_chan_;
    /// How long a Z-Mod filament change may stay unfinished before it counts as abandoned.
    static constexpr std::chrono::seconds kZmodChangeLimit{180};
    /// Whether the Z-Mod change under way started while a job held the machine. Guarded by mutex_.
    bool zmod_change_in_job_ = false;
    /// Klipper's idle_timeout has read Printing since that change started.
    /// Guarded by mutex_.
    bool zmod_change_saw_busy_ = false;
    /// A change that aborts mid-chain never reaches END_CHANGE_FILAMENT, so
    /// last_data.channel stays set. Once released for that, the channel is
    /// ignored until it next reads idle. Guarded by mutex_.
    bool zmod_change_stale_ = false;

    void release_zmod_change_locked(const char* reason);

    // Resolved on-disk path of Adventurer5M.json when helix-screen runs on the
    // same host as Moonraker. Empty string means "fall back to Moonraker HTTP
    // upload" — either we're remote, the file isn't where we expect it, or the
    // path isn't writable. Set once during on_started() via
    // detect_local_adventurer_json_path(); never mutated thereafter.
    std::string local_adventurer_json_path_;

    // Per-slot previous firmware color (NOT the override-masked value).
    // Used to detect external color/material edits (Mainsail console, AD5X
    // LCD, native zmod dialog) so we can refresh the Moonraker DB lane_data
    // entry that OrcaSlicer reads. Empty = first observation (baseline,
    // never triggers a sync). observed_color == 0 is ignored as "no reading"
    // and does not update the baseline.
    //
    // Startup safety: on_started() loads overrides_ from Moonraker DB BEFORE
    // any firmware parse runs, and last_firmware_color_ stays empty until the
    // first parse — so the startup window can't flag the initial observation
    // as an external edit. The map records only what parses read; an edit
    // never touches it. When firmware echoes an edit back, that delta copies
    // the edit's colour and type into the record like any other firmware change.
    //
    // Access is always under mutex_ (written/read from update_slot_from_state
    // -> check_external_color_change, which runs under the lock).
    std::unordered_map<int, uint32_t> last_firmware_color_;
    // Per-slot previous firmware MATERIAL, mirroring last_firmware_color_.
    // Drives check_external_type_change so a type-only firmware edit refreshes
    // a non-locked override. Same lock discipline and baseline semantics as
    // last_firmware_color_; empty string = first observation / no reading.
    std::unordered_map<int, std::string> last_firmware_material_;

    // Bumped by sync_override_to_firmware_locked on every accepted external
    // edit (color or material delta detected for a present slot, lane_data
    // save_async issued). parse_adventurer_json snapshots the count around
    // its per-slot loop and uses the delta to decide whether to also mirror
    // colors_/materials_ into the lessWaste/bambufy plugin's _IFS_VARS
    // save_variables — those don't self-sync against zmod's
    // Adventurer5M.json, so without the mirror the plugin's runout-recovery
    // and smart-purge logic operate on stale data. Wraps on overflow which
    // is fine — the comparison is `>`, not equality. Always accessed under
    // mutex_.
    size_t external_sync_count_ = 0;

    // Slots whose firmware change was seen before the first lane record read,
    // when the record could not take it; on_lane_records_read_locked() copies
    // the current reading then. Under mutex_.
    std::set<int> record_copy_owed_;
    // A copy made at the record read changed the record, so the next
    // Adventurer5M.json parse pushes _IFS_VARS. Under mutex_.
    bool ifs_vars_push_owed_ = false;

    // Note: uses inherited lifetime_ from AmsSubscriptionBackend (not shadowed).
};

} // namespace helix

#endif // HELIX_HAS_IFS
