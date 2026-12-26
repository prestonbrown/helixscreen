// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::printer {

/// The official K1-family upgrade's cassette sits over the far edge of the bed and costs 5 mm of Y,
/// as its users report it (CREALITY_CFS_K1_INTERNALS.md, "Machine geometry"). A K2's CFS stands
/// beside the printer.
[[nodiscard]] constexpr double cfs_k1_upgrade_y_shrink_mm(bool k1_family) {
    return k1_family ? 5.0 : 0.0;
}

} // namespace helix::printer

#if HELIX_HAS_CFS

#include "ams_cfs_calibration.h"
#include "ams_engine_backend.h"
#include "ams_loaded_lane_key.h"
#include "ams_print_area_intrusion.h"
#include "ams_print_routing.h"
#include "ams_skew_support.h"
#include "ams_slot_material_codes.h"
#include "ams_spoolman_tag_links.h"
#include "ams_step_model.h"
#include "async_lifetime_guard.h"
#include "cfs_daemon_sync.h"
#include "cfs_status_parse.h"
#include "core/observer_guard.h"
#include "core/timer_guard.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"
#include "print_lifecycle_state.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace helix {
class CfsTestAccess;
} // namespace helix

namespace helix::printer {

/// Decode CFS key8xx error codes into human-readable AmsAlerts
class CfsErrorDecoder {
  public:
    /// Decode a CFS error code. Returns nullopt for unknown codes.
    static std::optional<AmsAlert> decode(const std::string& key_code, int unit_index,
                                          int slot_index);

    /// Message and hint for a code, for a raw `!! {"code":"key849","values":[1,"B"],"msg":"..."}`
    /// line. Splices @p values in where the code's format is known. @p fw_msg, the firmware's own
    /// wording, replaces the message of a code whose causes vary
    /// (KlipperErrorEntry::prefer_fw_msg).
    static std::optional<std::pair<std::string, std::string>>
    lookup_message_with_values(const std::string& key_code, const nlohmann::json& values,
                               const std::string& fw_msg = "");
};

/// Which commands the box takes (FILAMENT_BACKEND_CFS.md, "Macro dialect comparison").
///
/// K2: CR_BOX_* primitives and BOX_* helpers. K1: the official upgrade's BOX_* set, without the
/// fan-save and mode-wait helpers. Fork: community box.py modules, whose BOX_SELECT_SLOT (or
/// `T<n>`) and BOX_UNLOAD own the whole sequence, so they get no envelope.
enum class CfsMacroVariant {
    K2,
    K1,
    Fork,
};

/// Shape of the `box` status object, which varies independently of the dialect.
///
/// Stock: `T1`..`T4` objects of parallel arrays, with material codes. Flat: one `slots[]` array of
/// self-describing objects, with material names. Read from the payload: a printer with the
/// community module still reports itself as a stock K2 Plus.
enum class CfsSchema {
    Stock,
    Flat,
};

/// CFS (Creality Filament System) backend — K1 + K2 series printers with RS-485 CFS units
class AmsBackendCfs : public helix::AmsEngineBackend,
                      public ICfsCalibration,
                      public IPrintRouting,
                      public IPrintAreaIntrusion,
                      public ISpoolmanTagLinks,
                      public helix::ISlotMaterialCodes,
                      public helix::ILoadedLaneKey,
                      public helix::IStepOperation,
                      public helix::ISkewSupport {
  public:
    AmsBackendCfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ISkewSupport>()) {
            return static_cast<helix::ISkewSupport*>(this);
        }
        if (tag == helix::type_tag<ICfsCalibration>()) {
            return static_cast<ICfsCalibration*>(this);
        }
        if (tag == helix::type_tag<IPrintRouting>()) {
            return static_cast<IPrintRouting*>(this);
        }
        if (tag == helix::type_tag<IPrintAreaIntrusion>()) {
            return static_cast<IPrintAreaIntrusion*>(this);
        }
        if (tag == helix::type_tag<ISpoolmanTagLinks>()) {
            return static_cast<ISpoolmanTagLinks*>(this);
        }
        if (tag == helix::type_tag<helix::ISlotMaterialCodes>()) {
            return static_cast<helix::ISlotMaterialCodes*>(this);
        }
        // Creality's own box status has no `loaded_slot`; only the community box.py's does.
        if (tag == helix::type_tag<helix::ILoadedLaneKey>() &&
            schema_.load(std::memory_order_relaxed) == CfsSchema::Flat) {
            return static_cast<helix::ILoadedLaneKey*>(this);
        }
        // Only a box that publishes `operation` has a step list to show; every
        // other box keeps the coarse bar.
        if (tag == helix::type_tag<helix::IStepOperation>() &&
            box_operation_reported_.load(std::memory_order_relaxed)) {
            return static_cast<helix::IStepOperation*>(this);
        }
        return AmsSubscriptionBackend::capability(tag);
    }

    /// The steps of the command the box module reports, as it names them; empty while none runs. @p
    /// op, the sidebar's guess of the operation, says less and is not consulted.
    [[nodiscard]] helix::OperationStepModel
    get_operation_step_model(StepOperationType op) const override;
    /// AmsState's operation-phase subject, which carries the active step's index.
    [[nodiscard]] lv_subject_t* get_operation_step_index_subject(StepOperationType op) override;
    /// The operation the module's `kind` names while that command runs, so a panel
    /// opened mid-run, a print's change and a macro's are all followed.
    [[nodiscard]] std::optional<StepOperationType> running_step_operation() const override;

    /// The status objects the CFS backend pushes (`box`, `motor_control`).
    /// Empty unless @p hw detected CFS.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    /// The K2's toolhead switch is named plain "filament_sensor", which other printers use too,
    /// so it is the box's only where CFS is the backend (#1054).
    static bool owns_filament_sensor(const std::string& bare_name,
                                     const helix::PrinterDiscovery& discovery);

    /// CorrectsOwnMoves when the printer shows both that it has the code that aims service
    /// moves under skew correction and that its box module is new enough to use it.
    [[nodiscard]] helix::ams::SkewSupport skew_support() const override;

    /// Records what the printer's object list says it has.
    void set_discovery(const helix::PrinterDiscovery& discovery) override;

    void refresh_translated_texts() override;
    [[nodiscard]] AmsType get_type() const override {
        return AmsType::CFS;
    }

    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    [[nodiscard]] PathSegment get_filament_segment() const override;

    [[nodiscard]] double printable_y_shrink_mm() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // The seated bay is stamped LOADED (apply_seated_slot_stamp_locked()).
        t.has_per_slot_loaded_authority = true;
        t.supports_auto_heat_on_load = true;
        // Not on unload: no CFS unload script of ours is sure to heat.
        t.has_environment_sensors = true;
        // bypass_unload_gcode() clears the toolhead without naming a bay.
        t.can_clear_unaccounted_toolhead = true;
        // classify_error() raises the auto-refill give-up messages as a fault, and it
        // does so while a job runs.
        t.raises_runout_fault = true;
        t.raises_runout_fault_during_job = true;
        // The box answers a runout only after Klipper's PAUSE has parked the head and the runout
        // gcode has purged (FILAMENT_BACKEND_CFS.md, "A runout with no box fault").
        t.runout_fault_grace_s = 30;
        // The style for a CFS printer the printer database does not cover.
        t.toolhead_style_hint = helix::ToolheadStyle::CREALITY_K2;
        // The CFS cuts at the end of a print and retracts into the box, so the toolhead sensor of
        // an idle printer reads empty.
        t.parks_filament_off_toolhead_when_idle = true;
        t.firmware_owns_lane_identity = true;
        // The action is set when the script is sent, which an unload's UI
        // preheat comes before: nothing is published through that wait.
        t.holds_optimistic_action = true;
        return t;
    }();
    /// kTraits, plus the pre-print send on Fork firmware with BOX_PRINT_MAP.
    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = kTraits;
        t.requires_preprint_send = fork_print_map_;
        return t;
    }

    /// The bay's label on the box: box number then bay letter, "1A".."4D".
    [[nodiscard]] std::string lane_name(int global_slot) const override {
        const std::string tnn = CfsMaterialDb::slot_to_tnn(global_slot);
        return tnn.empty() ? std::string() : tnn.substr(1);
    }

  protected:
    [[nodiscard]] AmsError plan_job_locked(const helix::JobRequest& want,
                                           helix::JobPlan& plan) const override;
    void on_job_started_locked(const helix::JobRequest& want, const helix::JobPlan& plan) override;
    [[nodiscard]] helix::JobVerdict judge_job_locked(const helix::JobPlan& plan,
                                                     helix::JobOutcome outcome) override;
    void on_job_ended_locked(helix::JobKind kind, const helix::JobPlan& plan,
                             helix::JobOutcome outcome) override;
    /// A box.py load names a slot, and its external spool has one.
    [[nodiscard]] bool loads_external_spool_locked() const override {
        return macro_variant_ != CfsMacroVariant::Fork;
    }
    [[nodiscard]] AmsSystemInfo system_info_locked() const override;
    AmsError do_cancel() override;

  public:
    /// Unavailable both ways while uncalibrated_cutter_reason_locked() holds.
    [[nodiscard]] HeadFilamentOps head_filament_ops(int head) const override;
    void note_operation_pending() override;
    void note_operation_abandoned() override;

    /// Every CFS operation is one Klipper script holding the gcode queue to its end, so
    /// cancel()'s CANCEL_PRINT can only run after it: no Abort is offered.
    [[nodiscard]] bool can_cancel_operation() const override {
        return false;
    }
    /// Also ends the phase tracking, so a later sensor or heater edge cannot
    /// synthesize a sub-phase of an operation the restart already ended.
    void on_klipper_restarted() override;

    // A K1 reports a bay staged in the cassette as its current slot while the nozzle is still
    // empty, so there only filament at the toolhead calls for a cut (#968).
    [[nodiscard]] bool needs_unload_before_load(const AmsSystemInfo& info,
                                                int target_slot) const override {
        if (macro_variant_ != CfsMacroVariant::K1) {
            return AmsBackend::needs_unload_before_load(info, target_slot);
        }
        return info.filament_loaded;
    }

    // Slot management (user overrides persisted via shared FilamentSlotOverrideStore)
    /// A stock box publishes each bay's whole tag record; the flat schema
    /// publishes no record to read a spool id from.
    [[nodiscard]] bool tags_name_spoolman_spools() const override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    // The lane half of Clear Spool: the box's own clear went out with the cleared edit before it.
    void clear_slot_override(int slot_index) override;

    // A Fork's own command feeds the external spool. Stock firmware has none, so there enabling is
    // a declaration the toolhead sensor confirms (FILAMENT_BACKEND_CFS.md, "Bypass / external
    // spool").
    AmsError enable_bypass() override;
    [[nodiscard]] bool is_bypass_active() const override;
    /// The Flat payload's `external: true` entry: its presence and whatever
    /// spool data the box holds for it. nullopt on the stock schema.
    [[nodiscard]] std::optional<SlotInfo> external_spool_reading() const override;

    /// The firmware runs auto-refill. On when `box.auto_refill` (a Fork's `runout_swap_enabled`)
    /// is, OnWithoutBackup when the box also says no two lanes match (#1391): a runout would stop
    /// the print all the same. Takes `mutex_`.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /// The fork's swap plan as one edge, loaded slot to chain head. Empty on stock, which states
    /// only groups. Takes `mutex_`.
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;
    /// The fork's swap chain where it publishes one; otherwise another loaded
    /// slot in this slot's same_material group, -1 when none is loaded.
    [[nodiscard]] std::optional<int> runout_backup_for(int slot) const override;

    /// The record names a material this box has no code for, its recycled base included, and the
    /// box reports none for the bay: its same_material groups leave the slot out.
    [[nodiscard]] bool firmware_lacks_slot_material(int slot) const override;

  protected:
    /// The auto-refill setter: BOX_ENABLE_AUTO_REFILL, or the fork's _BOX_SET_RUNOUT_SWAP.
    AmsError apply_endless_spool_enabled(bool enabled) override;

  public:
    /// True except on K1, where BOX_MODIFY_TN no-ops (#968) so no confirming
    /// box frame ever arrives. See the definition for the full rationale.
    [[nodiscard]] bool reports_firmware_tool_mapping() const override;

    [[nodiscard]] uint64_t firmware_tool_mapping_generation() const override;
    [[nodiscard]] bool manages_active_spool() const override {
        return false;
    }
    /// box.py registers no BOX_MODIFY_TN and exposes no tool table; with BOX_PRINT_MAP it takes the
    /// map of the next print instead (build_preprint_gcode()).
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        if (macro_variant_ != CfsMacroVariant::Fork) {
            return RemapStrategy::Native;
        }
        return fork_print_map_ ? RemapStrategy::PrePrintSend : RemapStrategy::None;
    }

    /// Fork firmware loads file tool n from slot n unless a print map says
    /// otherwise (box.py's default T<n> = slot n).
    [[nodiscard]] bool default_print_routing_is_identity() const override {
        return macro_variant_ == CfsMacroVariant::Fork;
    }

    /// The slot number, which the community box.py status names as `loaded_slot`.
    [[nodiscard]] std::string loaded_lane_key(int slot, int /*tool*/) const override {
        return std::to_string(slot);
    }

    /// `BOX_PRINT_MAP MAP=<tool>:<slot>,...` for the next print, "" without that command. With
    /// nothing to map, or a map check_preprint_remap() refuses, it clears the pending map, which a
    /// start that never loaded may have left.
    [[nodiscard]] std::string build_preprint_gcode(const std::set<int>& tools_used,
                                                   const std::map<int, int>& remap) const override;

    /// Refuses a target slot a manual load could not feed, one in a box that does not answer, and
    /// the external spool where the firmware reports no slot for it. Checks only the entries
    /// print_map_gcode() would send. Takes `mutex_`.
    [[nodiscard]] AmsError check_preprint_remap(const std::set<int>& tools_used,
                                                const std::map<int, int>& remap) const override;

  private:
    /// check_preprint_remap() against @p external_slot, the external slot index
    /// the caller read under the same hold of `mutex_`. Caller holds `mutex_`.
    [[nodiscard]] AmsError check_preprint_remap_locked(const std::set<int>& tools_used,
                                                       const std::map<int, int>& remap,
                                                       int external_slot) const;

  public:
    /// The next print's map as file tool to firmware slot. With @p tools_used known it names
    /// exactly those tools, unmapped ones at their own slot: the firmware refuses a map that
    /// disagrees with the file, and a full map replaces a pending one. With it empty, the remap's
    /// entries alone, "" when none moves a tool. kExternalSpoolSlot goes out as @p external_slot,
    /// or not at all below 0.
    [[nodiscard]] static std::string print_map_gcode(const std::set<int>& tools_used,
                                                     const std::map<int, int>& remap,
                                                     int external_slot = -1);

    /// True on Fork firmware with BOX_PRINT_MAP that reports an `external: true`
    /// slot: the print map can then put a tool on the external spool.
    [[nodiscard]] bool print_map_reaches_external_spool() const override;

    /// Whether the print map carries @p tool: every tool when the file's
    /// tools are unknown, else only the ones it uses.
    [[nodiscard]] static bool print_map_names_tool(const std::set<int>& tools_used, int tool);

    /// BOX_PRINT_MAP with its clearing form, from kForkPrintMapRevision on. The command is
    /// registered in Python, so no macro lookup sees it.
    [[nodiscard]] static bool fork_has_print_map(const nlohmann::json& box_json);

    /// Revision 3 has BOX_PRINT_MAP without the clear, so mapping is off there.
    static constexpr int kForkPrintMapRevision = 4;

    /// Drops whatever map is pending for the next print.
    static constexpr const char* kClearPrintMapGcode = "BOX_PRINT_MAP MAP=";

    /// The CFS owns its own tool->slot table and get_tool_mapping() returns it.
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }
    // Stock unloads the toolhead at the end of a print and reloads at the next start, so an empty
    // toolhead there needs no warning. A Fork makes it an option (box.unload_after_print_enabled).
    [[nodiscard]] bool auto_unloads_after_print() const override {
        return unload_after_print_.load() != 0;
    }
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;
    /// Communication Test answers once a fresh `box` read has come back.
    AmsError do_run_device_action(const std::string& action_id, const std::any& value,
                                  DeviceActionDone on_done) override;

    /// What a fresh Fork `box` reading says of the RS-485 link: success, NOT_CONNECTED naming the
    /// silent boxes, or WRONG_STATE while there is no status to judge. user_msg is the headline,
    /// suggestion the detail.
    [[nodiscard]] static AmsError comm_test_verdict(const nlohmann::json& box_json);

    /// How long the Communication Test waits for the printer's reply.
    static constexpr uint32_t kCommTestTimeoutMs = 10000;

    // Calibration (FILAMENT_BACKEND_CFS.md, "Calibration section")

    /// Calibrates the cutter. On a K1 @p on_result gets the final "Found cut
    /// position" line, empty when none was captured; a K2's macro reports none. Main thread.
    AmsError calibrate_cutter(
        std::function<void(bool ok, const std::string& line)> on_result = nullptr) override;

    /// The printer's BELT_TENSION macro with no AXES, which tensions both belts. @p on_result once,
    /// on the main thread.
    AmsError tension_belts(
        std::function<void(bool ok, const std::string& detail)> on_result = nullptr) override;

    /// The K1's BOX_FIND_CUT_POS sweep only; a K2's CALIBRATE_CUT_POS was never timed.
    [[nodiscard]] bool cutter_calibration_takes_a_minute() const override;

    /// Homes, then parks Y at the box's safe position (COORDINATES_ADJUST_PREPARE). @p on_ready:
    /// jogging may start. @p cancel_requested is polled between steps; once set, neither callback
    /// runs. On @p on_failed Y has been re-parked if PREPARE had run. Main thread.
    AmsError
    start_chute_calibration(std::function<void()> on_ready = nullptr,
                            ChuteStepFailed on_failed = nullptr,
                            std::shared_ptr<std::atomic<bool>> cancel_requested = nullptr) override;

    /// Jog X by @p delta_mm with the same script form as jog_chute_y.
    AmsError jog_chute_x(float delta_mm) override;

    /// In the stock screen's script form. The caller clamps the delta (ChuteJogGuard). Refused
    /// while a print holds the machine.
    AmsError jog_chute_y(float delta_mm) override;

    /// COORDINATES_ADJUST_SAVE_POS, for which the firmware reads the live toolhead position, then
    /// Y_SAFE to re-park. Refused during a print and while X or Y is unhomed. A failed park after a
    /// good save reports position_saved. Main thread.
    AmsError save_chute_position(std::function<void()> on_saved = nullptr,
                                 ChuteSaveFailed on_failed = nullptr) override;

    /// Re-parks Y. Needed once PREPARE has run.
    AmsError exit_chute_calibration() override;

    /// What the last good save reported; false when no line was captured.
    [[nodiscard]] bool last_chute_saved_position(double& x_mm, double& y_mm) const override;

    /// The wiper box.cfg's clean positions place, from the configfile query
    /// each Klipper start makes (cfs::parse_chute_wiper). Main thread.
    [[nodiscard]] std::optional<ChuteWiperLine> chute_wiper() const override {
        return chute_wiper_;
    }

    /// Reads "cmd_save_extrude_pos x=.. y=.." or the SAVE_BOX_CFG echo.
    [[nodiscard]] static bool parse_chute_save_line(const std::string& line, double& x_mm,
                                                    double& y_mm);

    /// Parse a "Found cut position y: 304.0" sweep result into @p axis and
    /// @p value_mm. False when the line is not a found-position report.
    [[nodiscard]] static bool parse_cut_found_line(const std::string& line, char& axis,
                                                   double& value_mm);

    // Static parsers (public for testing)

    /// Stock for anything ambiguous: the flat parser would report such a box as having no slots.
    [[nodiscard]] static CfsSchema detect_schema(const nlohmann::json& box_json);

    /// @p own_labels: the caller's pushed_material_codes_, which only ever removes a false tag
    /// signal (cfs::parse_stock_box).
    static AmsSystemInfo
    parse_box_status(const nlohmann::json& box_json,
                     const std::unordered_map<int, std::string>* own_labels = nullptr);

    /// Flat (`slots[]`) parse — community Kalico box.py reimplementations.
    static AmsSystemInfo parse_flat_box_status(const nlohmann::json& box_json);

    /// The fork's swap plan (`box.runout`): edges[bay] is the bay a runout there swaps to, or -1
    /// (#1464). nullopt when the frame states no usable plan; an empty chain is all -1, a real "no
    /// backup".
    static std::optional<std::vector<int>> parse_flat_runout_edges(const nlohmann::json& box_json);

    /// Folds a stored "material|brand|product|color" fingerprint onto "material|color", so an
    /// upgrade does not read every spool as swapped. Anything else is returned as found.
    static std::string normalize_legacy_flat_fingerprint(const std::string& stored);

    /// The schema that spells a fingerprint this way, nullopt when either could: stock joins a
    /// material code and "0RRGGBB", flat a material name and six hex digits.
    static std::optional<CfsSchema> fingerprint_schema(const std::string& fingerprint);

    /// The payload is the community box.py's: `api_version == 1`. The `slots[]` layout alone proves
    /// no command set, and the commands are registered in Python, out of has_macro()'s sight.
    [[nodiscard]] static bool detect_fork_dialect(const nlohmann::json& box_json);

    /// `_BOX_SLOT_SET`, or "" when the module would reject it. SLOT, MATERIAL and COLOR are all
    /// required. The material goes out uppercase, as the module stores and echoes it.
    static std::string slot_set_gcode(int global_slot_index, const std::string& material,
                                      uint32_t color_rgb, const std::string& brand,
                                      const std::string& name, int spoolman_id);

    /// `BOX_SELECT_SLOT SLOT=<n>` when @p select_slot, else `T<n>`, which firmware with print
    /// mapping reads as the file's tool during a mapped print.
    static std::string fork_slot_gcode(int slot, bool select_slot);

    /// The payload's `api_revision`, 1 when absent (the revision that predates
    /// the field).
    [[nodiscard]] static int fork_api_revision(const nlohmann::json& box_json);

    /// BOX_SELECT_SLOT and print mapping: from revision 2, and on revision 1 with
    /// `print_mapping_version` 1.
    [[nodiscard]] static bool fork_has_print_mapping(const nlohmann::json& box_json);

    // GCode helpers (public for testing)
    /// @param fork_select_slot Fork only: see fork_slot_gcode().
    static std::string load_gcode(int global_slot_index,
                                  CfsMacroVariant variant = CfsMacroVariant::K2,
                                  bool fork_select_slot = false);
    static std::string unload_gcode(CfsMacroVariant variant = CfsMacroVariant::K2);

    /// A purge over the chute, in the envelope the stock operations use. No bay command and no
    /// nozzle clean: what is in the nozzle may be a bypass spool.
    static std::string chute_purge_gcode(int length_mm, int feedrate_mm_min);

    /// chute_purge_gcode() where the box has a configured chute and X and Y are homed, else "": the
    /// caller extrudes in place.
    [[nodiscard]] std::string manual_purge_gcode(int length_mm, int feedrate_mm_min) const override;

    /// Unloads the external spool on the stock dialects: QUIT_MATERIAL where the printer defines
    /// it. unload_gcode() cannot: its retract is keyed on a bay, and without one it does nothing
    /// (FILAMENT_BACKEND_CFS.md, "Bypass / external spool").
    static std::string bypass_unload_gcode(CfsMacroVariant variant, bool has_quit_material);

    /// Loads the external spool on the stock dialects: LOAD_MATERIAL where the printer defines it.
    /// That macro heats and feeds only with filament at the toolhead switch; without it, it reports
    /// success having loaded nothing.
    static std::string bypass_load_gcode(CfsMacroVariant variant, bool has_load_material);
    static std::string swap_gcode(int global_slot_index,
                                  CfsMacroVariant variant = CfsMacroVariant::K2,
                                  bool fork_select_slot = false);
    /// Clear a latched box error, or "" where the dialect has no such command
    /// (the Fork's box.py registers none; its faults clear with the box state).
    static std::string reset_gcode(CfsMacroVariant variant = CfsMacroVariant::K2);

    /// K1 and Fork modules register no BOX_ERROR_RESUME_PROCESS.
    static std::string recover_gcode(CfsMacroVariant variant = CfsMacroVariant::K2);

    /// Result of checking a finished operation against what it was supposed to
    /// achieve. See `verify_phase_outcome()`.
    enum class PhaseVerdict {
        Ok,                    ///< End state matches the operation's intent
        Unverifiable,          ///< No toolhead filament-sensor reading has ever arrived
        LoadDidNotReachNozzle, ///< Load/swap finished with no filament at the nozzle
        UnloadLeftFilament,    ///< Unload finished with filament still at the nozzle
    };

    /// Whether a finished operation did what it was asked, by the toolhead switch. BOX_* primitives
    /// queue their errors instead of raising them, so a script that ran proves nothing
    /// (CREALITY_CFS_K1_INTERNALS.md, "Failures are deferred").
    ///
    /// @p op is the operation asked for, not the phase on show. No reading gives Unverifiable: a
    /// false "load failed" is worse than silence. @p bypass_unload may end with filament at the
    /// switch, since nothing reels an external spool back.
    [[nodiscard]] static PhaseVerdict verify_phase_outcome(AmsAction op, bool sensor_ever_read,
                                                           bool filament_at_end,
                                                           bool bypass_unload = false);

    /// Untranslated catalog key, empty for Ok and Unverifiable. @p spool_used_up turns
    /// UnloadLeftFilament into hand-removal guidance: the strand has left the box, so a retry
    /// cannot help.
    [[nodiscard]] static std::string phase_verdict_message(PhaseVerdict verdict,
                                                           bool spool_used_up = false);

    /// The switch now contradicts what the failed @p verdict reported: the user fixed it by hand.
    [[nodiscard]] static bool phase_fault_resolved(PhaseVerdict verdict, bool filament_detected);

    /// A `filament_useup` edge in a running job with filament still at the toolhead: the firmware
    /// says nothing and prints on from the tube. With an empty toolhead its own runout fault
    /// speaks.
    [[nodiscard]] static bool box_runout_needs_notice(int prev_useup, int useup, bool job_running,
                                                      bool toolhead_has_filament);

    /// The end of a job that latched a box error. The firmware keeps one error until
    /// BOX_ERROR_CLEAR, and a later fault that finds it set does not re-arm the runout sensor
    /// (#2250).
    [[nodiscard]] static bool job_end_clears_box_error(PrintState prev, PrintState now,
                                                       bool box_fault_reported);

    /// True when @p raw_line is a `!!` line carrying a box fault code (`key8xx`).
    [[nodiscard]] static bool is_box_fault_line(const std::string& raw_line);

    /// Surface a verification failure to `AmsErrorBridge`, which polls this on
    /// the rising edge into `AmsAction::ERROR`.
    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// Turns the box's messages that it will not swap spools into a runout fault with recovery
    /// buttons. They come through respond_info() as `// ` lines; every `!!` line goes back to the
    /// generic classifier, which owns the key8xx codes (CREALITY_CFS_K2_INTERNALS.md, "Runout and
    /// auto-refill").
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// Filament at the toolhead switch while no bay is named as seated (#1199); nullopt before the
    /// switch's first reading. Includes bypass: the gate that asks sorts that out.
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;
    /// The lane-free clear is the bypass unload, which Fork routes through its
    /// own BOX_UNLOAD and an unverified flat module refuses.
    [[nodiscard]] bool can_clear_unaccounted_toolhead() const override;
    /// bypass_unload_gcode(), reached through the bypass slot.
    [[nodiscard]] int unaccounted_toolhead_clear_slot() const override;

  protected:
    /// Recovery buttons for a CFS runout. Caller holds mutex_.
    [[nodiscard]] std::vector<helix::RecoveryAction> build_recovery_actions() const override;

    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS CFS]";
    }
    /// A new session: resets the merged frames, restores persisted state,
    /// starts the unit settle window and queries the box.
    void on_started() override;
    /// Queries box, motor, sensor and extruder state; the answer is applied as
    /// a status frame. Not a new session.
    void query_box_state();
    SlotInfo* cached_slot_locked(int slot_index) override;
    /// The attached bay count, or the whole TNN alphabet while the box size
    /// is still unknown. Caller holds mutex_.
    [[nodiscard]] int slot_index_bound_locked() const override;
    /// OrcaSlicer sends the lane as the tool. A Fork registers `T<n>` for its external slot; stock
    /// has none and takes 16, past the highest bay a chain numbers. Caller holds mutex_.
    [[nodiscard]] int bypass_lane_index_locked() const override;

    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;
    AmsError send_edit(int slot_index, const std::string& command,
                       helix::SharedCallback<void()> taken,
                       helix::SharedCallback<void(const MoonrakerError&)> refused) override;

    /// What one edit writes to the box, which holds a bay's color and material
    /// (FILAMENT_BACKEND_CFS.md, "Slot edits"). A malformed stock write shuts Klipper down, so only
    /// a checked slot reaches this.
    struct BoxWrite {
        std::optional<AmsError> refusal;
        std::string command; ///< empty: the lane record alone holds the edit
        std::string uid;     ///< the fingerprint the box reports once it has taken the write
        /// Stock: the material_type code, "-1" for an emptied material, "" when the box has no
        /// code for it.
        std::string material_code;
        std::optional<helix::cfs::DaemonMaterial> notice;
    };
    [[nodiscard]] BoxWrite box_write_locked(int slot_index, const SlotInfo& before,
                                            const SlotInfo& edited) const;
    [[nodiscard]] BoxWrite fork_write_locked(int slot_index, const SlotInfo& edited) const;
    /// The material_type code the box last reported for the bay.
    [[nodiscard]] std::string reported_material_code_locked(int slot_index) const;

    /// The 6-character material_type code to write for @p material, "" when the box has none. In
    /// order: the catalog product, a code this box reported for the brand, the catalog's generic
    /// code, any code it reported for the material. OrRecycledBase lets "RePETG" take PETG's code;
    /// no other name takes its base polymer's, which would pair it with plain stock for a refill.
    /// Caller holds mutex_.
    enum class MaterialCodeReach { ExactOnly, OrRecycledBase };
    [[nodiscard]] std::string
    material_code_locked(const std::string& material, const std::string& brand,
                         const std::string& catalog_id,
                         MaterialCodeReach reach = MaterialCodeReach::OrRecycledBase) const;

    /// Which fields of a bay's Firmware reading stand beside @p record, whichever of the two came
    /// first.
    struct FirmwareYield {
        bool keep_material = false;
        bool keep_brand = false;
    };
    [[nodiscard]] FirmwareYield
    firmware_yields_to_record_locked(bool box_has_material_code, std::string_view box_brand,
                                     const std::optional<helix::ams::Observation>& record) const;

    /// @p record names a material this stock box has no code for, so whatever code the box still
    /// carries is not what the lane shows. Caller holds mutex_.
    [[nodiscard]] bool
    record_material_stands_locked(const std::optional<helix::ams::Observation>& record) const;

    /// Tells Creality's local daemon what an accepted write set (cfs_daemon_sync.h). Queues the
    /// notice and returns. Virtual so a test can capture it.
    virtual void notify_slot_daemon(const helix::cfs::DaemonMaterial& material);

    /// Where notify_slot_daemon() sends; a test points it at its own port.
    helix::cfs::DaemonEndpoint daemon_endpoint_;

  private:
    friend class helix::CfsTestAccess;

    // The box frame and its sibling objects, one named step each.
    struct BoxFrame;
    /// Classifies, merges and parses a `box` object, then applies it under mutex_. Inserts to probe
    /// go to @p insert_probes, for the caller to send without the lock.
    void handle_box_frame(const nlohmann::json& box, bool print_holds_machine,
                          std::map<int, int>& insert_probes);
    /// Files firmware's own account of every bay the frame described as lane
    /// readings; takes mutex_ itself.
    void file_box_readings(const AmsSystemInfo& new_info, const nlohmann::json& box_state);
    void apply_box_frame_locked(BoxFrame& frame);
    /// Applies the endless-spool enable bit, then replaces the unit list, tool
    /// map and grouping with the parse.
    void apply_box_units_locked(BoxFrame& frame);
    /// Records a BOX_ENABLE_AUTO_REFILL Klipper completed as the current state
    /// and announces it. Takes mutex_ itself; main thread.
    void record_auto_refill_sent(bool enable);
    /// Bypass capability and the cross-UI drop of a stale declaration.
    void converge_box_bypass_locked(BoxFrame& frame);
    /// The runout latch; true when the frame carried the field.
    bool apply_box_runout_locked(BoxFrame& frame);
    /// Defers insert probes while the box is busy and releases them when idle.
    void gate_insert_probes_locked(BoxFrame& frame);
    void apply_box_active_slot_locked(BoxFrame& frame);
    /// A fatal fault the module latched puts an idle machine in ERROR with its
    /// text outside a print, and its clearing returns it to IDLE.
    void apply_box_fault_locked(const BoxFrame& frame);
    /// What the box says of itself, as the action and the status line: the command it runs,
    /// else a fault it holds outside a print.
    void report_box_locked();
    /// The status line a running or stopped box command asks for, "" for none.
    [[nodiscard]] std::string box_line_locked() const;
    /// The lane resolve convergence point, once per bay.
    void converge_box_lanes_locked(BoxFrame& frame);
    void apply_filament_sensor(const cfs::FilamentSensorDelta& sensor);
    /// True when the extruder temperature moved the action.
    bool apply_extruder_telemetry(const cfs::ExtruderTempDelta& extruder);
    void apply_motor_control(const cfs::MotorControlDelta& motor);

    std::string current_tnn_;
    bool motor_ready_ = true;

    /// The stock `box` frames merged, since one carries only the units that changed. Main thread.
    nlohmann::json stock_box_state_ = nlohmann::json::object();
    /// The flat `box` frames merged by top-level field, for the same reason. Main thread.
    nlohmann::json flat_box_state_ = nlohmann::json::object();

    // K1 vs K2 macro dialect, latched in ctor from PrinterDetector. Most
    // callers pull the macro string from the static helpers.
    CfsMacroVariant macro_variant_ = CfsMacroVariant::K2;
    /// The dialect the ctor read from the model, which macro_variant_ returns
    /// to when a box that spoke the Fork dialect reports stock units again.
    CfsMacroVariant model_macro_variant_ = CfsMacroVariant::K2;

    /// The firmware has a command that re-reads spool tags. The Fork reads tags
    /// on insert and at startup only.
    [[nodiscard]] bool offers_rfid_refresh() const {
        return macro_variant_ != CfsMacroVariant::Fork;
    }

    /// One chute jog on @p axis ('X' or 'Y').
    AmsError jog_chute_axis(char axis, float delta_mm);

    /// Save-response line captured by the last chute save (main thread only:
    /// written when the save completes, read by last_chute_saved_position).
    std::string last_chute_save_line_;

    /// The last configfile answer's wiper; a failed query keeps it. Main thread.
    std::optional<ChuteWiperLine> chute_wiper_;

    /// Y_SAFE, unless a print holds the machine: every chute re-park goes here.
    AmsError repark_chute();

    /// One calibration flow at a time owns the machine: set once its first command is out, cleared
    /// by every terminal callback.
    bool calibration_in_flight_ = false;

    /// The command the cutter button sends: BOX_FIND_CUT_POS on a K1, the
    /// CALIBRATE_CUT_POS macro on a K2 that defines it, empty otherwise.
    [[nodiscard]] std::string cutter_calibration_gcode() const;

    /// A K2 (stock or the Kalico port) with motorized belt tensioners (its
    /// `belt_mdl` objects) that defines the BELT_TENSION macro.
    [[nodiscard]] bool can_tension_belts() const;

    /// The printer publishes `belt_mdl` objects, the K2's tensioner motors.
    /// Set by set_discovery() before start(); read on the main thread.
    bool has_belt_motors_ = false;

    /// The firmware offers CALIBRATE_CUT_POS (a K2's stock macro or the Kalico
    /// port's command). Set by set_discovery() before start().
    bool has_k2_cutter_calibration_ = false;

    /// The printer has an `extended_zone_transform` object. Set by set_discovery()
    /// before start().
    bool has_extended_zone_transform_ = false;
    /// The flat box status's `api_revision`; 0 until a flat frame reports one.
    std::atomic<int> box_api_revision_{0};

    /// Refused during a print or another calibration. @p on_done once, on the main thread, with
    /// Klipper's message on failure.
    AmsError
    run_calibration_command(const std::string& gcode,
                            std::function<void(bool ok, const std::string& detail)> on_done);

    /// Counts box.map parses, so only the firmware's word moves it (#1270).
    uint64_t firmware_map_generation_ = 0;

    /// The last Flat payload's external-holder entry (external_spool_reading()).
    std::optional<SlotInfo> external_spool_reading_;

    /// The status shape last seen, Stock until a payload says otherwise. Atomic so capability() can
    /// ask without the lock.
    std::atomic<CfsSchema> schema_{CfsSchema::Stock};

    /// slots[] index of the last flat payload's `external: true` entry, -1 for none. It moves with
    /// the configured box count.
    int external_slot_index_ = -1;

    /// The Fork has BOX_SELECT_SLOT. Written on the main thread, like the two below.
    std::atomic<bool> fork_select_slot_{false};

    /// Fork firmware registers BOX_PRINT_MAP (fork_has_print_map() of the
    /// merged flat state). Same writer and lifetime as fork_select_slot_.
    std::atomic<bool> fork_print_map_{false};

    /// The Fork reports each box's link in `boxes[]`, which a Communication Test needs.
    std::atomic<bool> fork_box_links_{false};
    /// box.unload_after_print_enabled as last reported: -1 when the firmware
    /// reports no such option (stock, which always unloads), else 0 or 1.
    std::atomic<int> unload_after_print_{-1};

    /// Stock only: the user said an external spool is on the holder. Kept in Moonraker, since the
    /// box's own `enable` can return to 1 across a restart with that spool still feeding
    /// (FILAMENT_BACKEND_CFS.md, "Bypass / external spool").
    bool bypass_declared_ = false;

    /// The key (FilamentSlotOverrideStore::save_key_async()) holding the bypass
    /// declaration.
    static constexpr const char* kBypassDeclaredKey = "cfs_bypass_declared";

    /// Write or withdraw the declaration in Moonraker. Caller holds mutex_.
    void persist_bypass_declared_locked(bool declared);
    /// Makes or withdraws the declaration, here and in Moonraker.
    void declare_bypass_locked(bool declared);
    [[nodiscard]] bool bypass_active_locked() const;

    [[nodiscard]] AmsError plan_load_locked(int slot_index, helix::JobPlan& plan) const;
    [[nodiscard]] AmsError plan_tool_change_locked(int tool, helix::JobPlan& plan) const;
    [[nodiscard]] AmsError plan_bypass_on_locked(helix::JobPlan& plan) const;
    [[nodiscard]] AmsError plan_bypass_off_locked(helix::JobPlan& plan) const;
    /// What every script that moves filament has in common.
    void plan_filament_move(AmsAction action, helix::JobPlan& plan) const;

    /// The declaration this client last wrote, until a read returns it or the write fails: a read
    /// that disagrees meanwhile is older. Under mutex_.
    std::optional<bool> bypass_declared_unconfirmed_;

    /// Reads of the declaration issued so far, and the count when the pending write was acked: a
    /// read numbered past it is newer than the write. Under mutex_.
    uint64_t bypass_reads_issued_ = 0;
    std::optional<uint64_t> bypass_write_acked_at_read_;

    /// This session wrote the missing declaration key as false. Under mutex_.
    bool bypass_key_seeded_ = false;

    /// Read the declaration with every lane-record refresh and poll.
    void refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) override;

    /// Adopts the declaration a read found, @p read being its number. True when it changed. Caller
    /// holds mutex_.
    bool adopt_bypass_declaration_locked(bool declared, uint64_t read = 0);

    /// SUCCESS for stock schemas and the identified Fork dialect; returns
    /// not_supported for an unidentified Flat implementation.
    [[nodiscard]] AmsError reject_if_flat_schema(const char* operation) const;
    /// Whether the box speaks a command set we have verified: any non-flat box,
    /// or a flat one paired with the Fork dialect.
    [[nodiscard]] bool flat_schema_verified() const;

    /// Stock only: filament at the toolhead with no active bay is the external spool, slot -2,
    /// until the sensor clears. Skipped while an action runs, when it is the bay's own feed. Caller
    /// holds mutex_.
    void derive_stock_bypass_locked();

    /// Puts back the status the parse wrote under the LOADED stamp. Runs first in handle_status, so
    /// the swap check, the mirror and the lane overlay see what the firmware said. Caller holds
    /// mutex_.
    void clear_seated_slot_stamp_locked();

    /// Stamps the seated bay LOADED: the box names the bay, the toolhead switch says whether
    /// anything arrived, and the two come in separate frames. Runs last in handle_status and after
    /// an optimistic slot change. An EMPTY bay is stamped too: a spool pulled while threaded leaves
    /// filament the user must be able to unload. Caller holds mutex_.
    void apply_seated_slot_stamp_locked();

    /// Where the stamp sits (-1: nowhere) and the status it covered.
    int seated_stamp_slot_ = -1;
    SlotStatus seated_stamp_prev_ = SlotStatus::UNKNOWN;

    /// Clears the lane's record when the bay's RFID fingerprint (material and color) changes:
    /// another spool went in. An empty reading is no signal, and a first one only a baseline. Our
    /// own edits come back as such a change, so none counts while an edit is in flight or the last
    /// write is unconfirmed (FILAMENT_BACKEND_CFS.md, "Swap detection"). Call it before the lane
    /// overlay.
    ///
    /// True when it cleared: the caller then skips the lane_data mirror, whose POST would race the
    /// DELETE.
    [[nodiscard]] bool check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                                  const std::string& observed_uid,
                                                  bool edit_in_flight);

    /// Clears a record that only mirrors the firmware once its bay reads EMPTY; the fingerprint
    /// latches after a removal and never would. A record with anything a user chose stays (#1071).
    /// Caller holds mutex_ and calls it before the lane overlay. True when it cleared.
    [[nodiscard]] bool clear_stale_override_on_removal_locked(SlotInfo& slot, int slot_index);

    /// Brand is kept: the RFID material database names it.
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.brand = true};
    }

    /// Notes the lane that ran out (#1390). The box's runout latch covers all bays and outlasts the
    /// active-lane report, so the lane is taken at the rise, and only at one this session saw. Ends
    /// when the latch clears. Caller holds mutex_; runs after the frame's active slot is settled
    /// and before the lanes converge.
    void update_runout_episode_locked();

    /// Drops the Spoolman link, and only that, once the lane that ran out reads EMPTY (#1390): the
    /// next spool there is another one, while brand, material and color still describe the lane.
    /// Saves the stripped record rather than deleting it. Once per runout. Caller holds mutex_ and
    /// calls it before the lane overlay.
    void strip_spoolman_link_on_runout_locked(SlotInfo& slot, int slot_index);

    // -1 never observed, 0 clear, 1 tripped. Under mutex_.
    int runout_latch_seen_ = -1;
    // The lane that ran out, -1 for none. Under mutex_.
    int runout_lane_ = -1;

    /// parse_flat_runout_edges() as last published; a frame without `runout` keeps it. Under
    /// mutex_.
    std::optional<std::vector<int>> flat_backup_edges_;

    /// A frame has stated the auto-refill bit, so endless_spool_enabled is the firmware's answer.
    /// Under mutex_.
    bool endless_spool_enable_reported_ = false;

    /// How long a unit printer.cfg registers may stay unreported before the bus counts as empty. A
    /// K2 Plus booting with its CFS reports "disconnect" from about 7 s after ready until 38 s.
    static constexpr std::chrono::seconds kRegisteredUnitSettle{90};

    /// What printer.cfg's saved address table says about the bus
    /// (cfs::has_registered_unit). Unknown while the query is out.
    enum class UnitRegistration { Unknown, None, Registered };
    /// None with no query to make (no client), so the empty-bus verdict
    /// follows the frames alone. Guarded by mutex_.
    UnitRegistration unit_registration_ = UnitRegistration::None;
    /// `[box] has_extrude_pos` in configfile; false until read. Under mutex_.
    bool has_chute_extrude_pos_ = false;
    /// configfile's `[box] cut_pos_x` is set (cfs::has_cut_position), read with
    /// the unit registration. nullopt until that answer lands. Guarded by mutex_.
    std::optional<bool> configured_cut_position_;
    /// CALIBRATE_CUT_POS reported a saved cut position on the console this
    /// session, whoever ran it: configfile shows it only after a restart.
    mutable std::atomic<bool> cut_position_saved_{false};
    /// True once kRegisteredUnitSettle has passed this session without the
    /// frames showing a unit. Guarded by mutex_.
    bool unit_settle_expired_ = false;
    /// The merged stock frames' box state last read "disconnect" rather than
    /// "connect". Guarded by mutex_.
    bool bus_reported_empty_ = false;
    /// The wait for a registered unit has been logged this settle window.
    /// Guarded by mutex_.
    bool empty_bus_wait_logged_ = false;
    /// Fires finish_unit_settle(). Main thread.
    helix::ui::LvglTimerGuard unit_settle_timer_;

    /// Starts a settle window: the registration query and its timer. Keeps the
    /// registration already known until the query answers. Main thread.
    void begin_unit_settle();
    void apply_unit_registration(UnitRegistration registration);
    /// Adopt what box.cfg says about the purge chute: the wiper behind it and
    /// whether it declares an extrude position. Main thread.
    void apply_chute_config(const std::optional<ChuteWiperLine>& wiper, bool chute);
    /// Why a load or unload must not start, or "": on a Fork with filament in the toolhead and no
    /// cutter position, both skip the cut and stall. Main thread.
    [[nodiscard]] std::string uncalibrated_cutter_reason_locked() const;
    /// The refusal a command that cuts gets while that reason holds.
    [[nodiscard]] AmsError refuse_uncalibrated_cut_locked() const;
    void finish_unit_settle();
    /// Re-runs the empty-bus verdict outside a frame and announces a change.
    /// Main thread; takes mutex_.
    void refresh_external_spool_only();
    /// Sets AmsSystemInfo::external_spool_only from the bus, the seen units
    /// and the registration; true when it changed. **Caller must hold mutex_.**
    bool converge_external_spool_only_locked();
    /// supports_bypass for the stock dialect, which follows the empty bus.
    /// **Caller must hold mutex_.**
    void converge_stock_supports_bypass_locked();

    /// The firmware's number for @p bay: its global index, or -1 for a bay in an absent unit and,
    /// on a Fork, one not reported yet. Caller holds mutex_.
    [[nodiscard]] int firmware_slot_locked(int bay) const;

    /// Fold legacy fingerprints onto the current shape and re-seed the swap
    /// tracker's baselines from the records just read. Caller holds mutex_.
    void on_lane_records_read_locked() override;

    /// Drops the box's brand and material readings @p record supersedes, without waiting for the
    /// next frame.
    void reconcile_firmware_for_record(int slot_index,
                                       const helix::ams::Observation& record) override;

    // By bay, the raw material_type and color_value last seen. Under mutex_.
    helix::ams::SlotFingerprintTracker rfid_tracker_;

    // By bay, what was last read off the spool in it (docs/specs/filament_slots.md §6), nullopt
    // for a bay first seen empty. Under mutex_.
    std::unordered_map<int, std::optional<helix::ams::SpoolEvidence>> bay_evidence_;

    // A stock insert waiting for its RFID probe. The arrays latch the pulled spool's values, so the
    // first frame that states something else is the answer. Under mutex_.
    struct PendingInsert {
        // The reading to compare the answer against (the pulled spool's).
        std::optional<helix::ams::SpoolEvidence> before;
        // The latched statement the edge frame made, raw: change from it is
        // the probe answering, whatever the values are.
        std::string edge_material;
        std::optional<uint32_t> edge_color;
        // Edge-following frames that restated the edge values unchanged.
        int quiet_frames = 0;
    };
    std::unordered_map<int, PendingInsert> pending_inserts_;

    // Frames to wait for the probe before the reader is taken to have nothing to say.
    static constexpr int kInsertProbeWaitFrames = 3;

    // Runs one frame's occupancy of a bay through the insert rule. True when it cleared the lane's
    // record. Caller holds mutex_.
    bool note_insert_edge_locked(SlotInfo& slot, int slot_index);
    /// Another frame on a bay whose insert may still wait for its probe. True when the
    /// verdict cleared the lane's record.
    bool judge_pending_insert_locked(SlotInfo& slot, int slot_index,
                                     const helix::ams::SpoolEvidence& stated);

    /// The bay's probe waits in deferred_probes_ for an idle box. Caller holds mutex_.
    bool insert_probe_deferred_locked(int slot_index) const;

    // A different spool clears the lane's record, no evidence asks the user, the same spool keeps
    // it. True when it cleared. Caller holds mutex_.
    bool judge_insert_locked(SlotInfo& slot, int slot_index,
                             const std::optional<helix::ams::SpoolEvidence>& before,
                             const helix::ams::SpoolEvidence& after);

    /// By bay, the material_type code an edit of ours wrote. The box echoes it like a tag's own,
    /// and a tag's code keeps an untagged spool from counting as present by its remain_len, so
    /// without this a labeled untagged bay would read EMPTY (#1077). Only for a bay that had no
    /// code of its own: there remain_len latches after a removal. Not kept across restarts. Under
    /// mutex_.
    std::unordered_map<int, std::string> pushed_material_codes_;

    /// Bays whose last frame carried no material code the parse could read.
    /// All access under mutex_.
    std::unordered_set<int> bays_without_material_;

    /// A bay's last write until the box restates it, or kPendingWriteTimeout passes: a fingerprint
    /// change meanwhile is that write. Under mutex_.
    struct UnconfirmedWrite {
        std::string uid;
        std::chrono::steady_clock::time_point deadline;
        std::optional<helix::cfs::DaemonMaterial> notice; ///< for Creality's daemon
    };
    std::unordered_map<int, UnconfirmedWrite> unconfirmed_writes_;

    /// By bay, whether the last frame's `vender` showed a spool. The firmware reads no tag on
    /// insert, so the rise is the moment to ask for one.
    std::unordered_map<int, bool> bay_occupied_;

    /// By bay, whether the reader has finished with the spool: `vender` past "unknown". Tells
    /// values it re-read from values left latched. Under mutex_.
    std::unordered_map<int, bool> bay_tag_resolved_;

    /// Probes held back while the box is busy, unit number to bay bits. Sent once, on the first
    /// idle frame. Under mutex_.
    std::map<int, int> deferred_probes_;

    /// The bays whose insert needs an RFID read, unit number to bay bits, for sending after the
    /// lock. Caller holds mutex_.
    std::map<int, int> collect_insert_probes_locked(const std::vector<cfs::BayVender>& bays);

    // Full 6-character material_type codes this box has reported, by catalog id, "brand|type" and
    // type. Only these forms are ever written back. The first seen for a key stands. Under mutex_.
    std::unordered_map<std::string, std::string> observed_material_id_codes_;
    std::unordered_map<std::string, std::string> observed_material_codes_;
    std::unordered_map<std::string, std::string> observed_material_type_codes_;

    // What the sensors have shown of the script under way, for report_phase_locked().
    struct PhaseTracker {
        // The operation asked for; the shown action moves through its phases.
        AmsAction intent = AmsAction::IDLE;
        bool started_with_filament = false; // filament_detected at op start
        // Latched alongside intent: this UNLOADING is the external/bypass spool,
        // whose end state legitimately still shows filament at the toolhead.
        bool bypass_unload = false;
        bool seen_filament_drop = false;  // true→false transition (cut completed)
        bool seen_filament_rise = false;  // false→true transition after a drop (new filament fed)
        bool reached_target_once = false; // current_temp ever within 5°C of target this op
        bool pending_purge_target = false; // target rose >10°C above baseline (waits for rise)
        bool seen_purge_signal = false;    // pending_purge_target gated by seen_filament_rise
        int baseline_target_deci = 0;      // extruder target when heating first completed
    };
    PhaseTracker phase_tracker_;

    /// The module publishes `box.operation` (the key is present, null or not).
    /// Written by handle_status on the main thread; read by capability() from any.
    std::atomic<bool> box_operation_reported_{false};
    /// The command the module reports now; nullopt between commands. Under mutex_.
    std::optional<cfs::BoxOperation> box_operation_;
    /// Moves whenever the step list the sidebar draws changes. Under mutex_.
    int box_operation_revision_ = 0;
    /// Step names already logged as unknown, so each is logged once. Under mutex_.
    std::set<std::string> box_unknown_steps_logged_;

    /// The running command's temperature step cools the nozzle: the purge ran hotter than the
    /// print. Decided when the step turns active. Under mutex_.
    bool box_temperature_cooling_ = false;

    /// A command outside a print ended for the user to act: what the status line asks for.
    /// Under mutex_.
    std::string user_stop_text_;
    /// The fatal fault the module holds in boxes[i].fault, as the last flat frame
    /// listed it (parse_fatal_box_fault). Under mutex_.
    std::optional<cfs::FatalBoxFault> box_fault_;
    /// The fault that stood when the user started an operation. The box holds it until a command
    /// takes the path, so it raises no ERROR until then. Under mutex_.
    std::optional<cfs::FatalBoxFault> acknowledged_box_fault_;
    /// The stopped command on show belongs to an earlier operation than the one this app just sent.
    /// Under mutex_.
    bool box_stop_predates_dispatch_ = false;
    /// A step only the user can do (pull out, insert) was still ahead in a change's last running
    /// frame. The module stops in the slice that activates it, so a change that ends then stopped
    /// there. Under mutex_.
    struct BoxUserStep {
        cfs::BoxStepName step;
        int target;
    };
    std::optional<BoxUserStep> box_user_step_;
    /// `!! [BOX]:` lines seen, and the count at the last running frame. A command that fails
    /// outside a print ends on a null operation, told from a success only by such a line.
    mutable std::atomic<uint32_t> box_error_lines_{0};
    uint32_t box_error_lines_at_frame_ = 0;

    /// Takes a box frame's `operation` value. Main thread; takes mutex_.
    void apply_box_operation(const nlohmann::json& operation);
    /// Forgets the module's operation, as when the box speaks the stock schema.
    /// Caller holds mutex_.
    void drop_box_operation_locked();
    /// The active step's index, or the heat step a command that has begun none starts with; -1 for
    /// none. Caller holds mutex_.
    [[nodiscard]] int box_shown_step_locked() const;
    /// A pull outside a print is the External -> bay change that wants a second
    /// tap: the status line and a toast say so. Caller holds mutex_.
    void note_user_stop_locked();

    /// A frame that reports no loaded slot leaves the current slot alone.
    /// Caller holds mutex_.
    [[nodiscard]] bool keeps_optimistic_slot_locked() const;
    /// The module is running a command whose steps drive the action. Caller holds mutex_.
    [[nodiscard]] bool box_operation_running_locked() const {
        return box_operation_ && box_operation_->running;
    }
    [[nodiscard]] std::optional<AmsAction> step_action_locked() const override;
    // The verdict behind a phase-verification ERROR, so a later sensor edge can
    // tell whether it resolves that fault. Ok when no such fault is raised.
    PhaseVerdict phase_fault_ = PhaseVerdict::Ok;
    // The box reported its spool used up when phase_fault_ was raised, which
    // picks the fault's wording (phase_verdict_message()).
    bool phase_fault_spool_used_up_ = false;
    // The fault's text as raised.
    std::string phase_fault_text_;
    /// The ERROR on show is phase_fault_.
    [[nodiscard]] bool phase_fault_stands_locked() const;
    /// Drop a phase-verification fault the toolhead switch shows is fixed.
    /// **Caller must hold mutex_.**
    void retire_resolved_phase_fault_locked(bool filament_detected);
    int last_extruder_target_deci_ = 0;
    int last_extruder_temp_deci_ = 0;
    bool last_filament_detected_ = false;
    // The toolhead switch has given a real reading; until then last_filament_detected_ is a default
    // and proves nothing.
    bool filament_sensor_seen_ = false;

    // box.filament_useup as last seen, -1 before the first. It rises with the runout pause and
    // clears on reload.
    int last_filament_useup_ = -1;

    // The box reported a fault it may still hold latched. Cleared by the job-end BOX_ERROR_CLEAR.
    // Mutable: classify_error() sets it.
    mutable std::atomic<bool> box_fault_reported_{false};
    // Bays box.py said ran out while printing on from the tube, already warned about (-1: a line
    // that named none). Re-armed when the bay loads again, its runout ends or the job does. Main
    // thread.
    mutable std::set<int> tube_runout_warned_;
    // box.py's status showed a runout open on the last flat frame. Main thread.
    bool flat_runout_open_ = false;
    /// Ends the tube-runout warning when box.py closes a runout while the bay
    /// still feeds the print, and says the print carries on normally.
    void watch_flat_runout_episode(const nlohmann::json& state);
    PrintState last_lifecycle_ = PrintState::Idle;
    ::ObserverGuard print_lifecycle_observer_;
    void watch_print_lifecycle();
    void on_print_lifecycle_changed(PrintState now);

    // Drive phase machine on signal changes. Caller must hold mutex_.
    void on_filament_transition_locked(bool new_detected);
    void on_extruder_temp_change_locked(int new_temp_deci, int new_target_deci);

    /// The phase phase_tracker_ shows our own script to be in.
    void report_phase_locked();
};

} // namespace helix::printer

#endif // HELIX_HAS_CFS
