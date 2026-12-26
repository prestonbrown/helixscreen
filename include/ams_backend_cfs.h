// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::printer {

/// The official K1-family CFS upgrade's cassette sits over the far edge of the
/// bed, so the printable area loses 5 mm of Y (#968; the number is what the
/// upgrade's users report, pending a K1/K1C measurement with and without the
/// box — see CREALITY_CFS_K1_INTERNALS.md, Machine geometry, where a K1 Max
/// with CFS caps gcode Y 12.5 mm below its own stepper travel). The K2's CFS
/// is a separate enclosure beside the printer and costs no bed space.
[[nodiscard]] constexpr double cfs_k1_upgrade_y_shrink_mm(bool k1_family) {
    return k1_family ? 5.0 : 0.0;
}

} // namespace helix::printer

#if HELIX_HAS_CFS

#include "ams_cfs_calibration.h"
#include "ams_loaded_lane_key.h"
#include "ams_print_area_intrusion.h"
#include "ams_print_routing.h"
#include "ams_skew_support.h"
#include "ams_slot_material_codes.h"
#include "ams_spoolman_tag_links.h"
#include "ams_step_model.h"
#include "ams_subscription_backend.h"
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

    /// Look up the message+hint for a code, without slot/unit context. Used by the
    /// global gcode-error toast handler to translate raw Klipper
    /// `!! {"code":"key***","msg":"..."}` lines into friendly text. Splices the
    /// `values` array (e.g. `[1,"B"]` from
    /// `!! {"code":"key849","values":[1,"B"]}`) into the user-facing
    /// message when the code's value-format is known. Returns full
    /// `std::string` so the caller doesn't have to mix const-char + string
    /// concatenation. Falls back to the un-augmented message+hint when
    /// the values shape is unknown for that code.
    ///
    /// `fw_msg` is the firmware's own `msg` from the same JSON error. For a
    /// table entry that prefers it (see KlipperErrorEntry::prefer_fw_msg) and a
    /// non-empty msg, that wording replaces the table message: the code's
    /// causes vary and the firmware names the one that fired (#1387).
    static std::optional<std::pair<std::string, std::string>>
    lookup_message_with_values(const std::string& key_code, const nlohmann::json& values,
                               const std::string& fw_msg = "");
};

/// Macro dialect emitted by the CFS backend.
///
/// K2 stock firmware exposes the CR_BOX_* primitives (CR_BOX_PRE_OPT,
/// CR_BOX_EXTRUDE, CR_BOX_WASTE, CR_BOX_FLUSH, CR_BOX_END_OPT,
/// CR_BOX_RETRUDE) plus the BOX_* envelope (BOX_SAVE_FAN, BOX_MODE_WAIT,
/// BOX_GO_TO_EXTRUDE_POS, BOX_NOZZLE_CLEAN, BOX_MOVE_TO_SAFE_POS,
/// BOX_RESTORE_FAN). Its cut is BOX_CUT_MATERIAL, the firmware's positioned
/// cut: the bare CR_BOX_CUT primitive strikes from wherever the toolhead
/// stands and needs the caller at [box] pre_cut_pos first. Selected when the
/// printer is detected as a non-K1 Creality with a `box` Klipper object.
///
/// K1 official CFS upgrade firmware (≥ v2.3.5.33) exposes a different,
/// non-prefixed set: BOX_EXTRUDE_MATERIAL, BOX_MATERIAL_FLUSH,
/// BOX_NOZZLE_CLEAN, BOX_CUT_MATERIAL, BOX_RETRUDE_MATERIAL,
/// BOX_GO_TO_EXTRUDE_POS, BOX_MOVE_TO_SAFE_POS. The K2-only fan-save and
/// mode-wait helpers are absent. Selected when PrinterDetector reports a
/// K1-series printer. Issue #968.
///
/// Fork — community Kalico ports of the K2 whose reimplemented `box` module
/// replaces Creality's closed one. `BOX_SELECT_SLOT` (`T<n>` on firmware
/// without print mapping) and `BOX_UNLOAD` are high-level and
/// self-contained: box.py owns the whole feed/purge/park sequence, so
/// HelixScreen sends no stock envelope. Detected by `api_version` in the box
/// payload. See docs/devel/printer-research/CREALITY_CFS_K2_INTERNALS.md §
/// "Community Kalico port".
enum class CfsMacroVariant {
    K2,
    K1,
    Fork,
};

/// Shape of the `box` Moonraker object, which varies INDEPENDENTLY of the macro
/// dialect above.
///
/// Stock — Creality's own module (K1 and K2 both): per-unit `T1`..`T4` objects,
/// each holding four parallel arrays (`color_value`, `material_type`, `vender`,
/// `remain_len`), plus top-level `filament` / `map` / `same_material` /
/// `auto_refill`. Material codes need the CfsMaterialDb/FilamentCatalog decode.
///
/// Flat — community Kalico ports carrying a reimplemented box.py: a single
/// `slots[]` array of self-describing objects, plus `loaded_slot`,
/// `slot_filament_mask`, `load_path`, `materials`, `temp_c`, `humidity_pct`.
/// Zero key overlap with Stock. Materials and colors are already resolved, so
/// no code table is involved.
///
/// Detected from the PAYLOAD, never from PrinterDetector: the affected printers
/// report as stock K2 Plus hardware by every model signal, so the firmware swap
/// is invisible to model detection.
enum class CfsSchema {
    Stock,
    Flat,
};

/// CFS (Creality Filament System) backend — K1 + K2 series printers with RS-485 CFS units
class AmsBackendCfs : public AmsSubscriptionBackend,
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

    /// The step list of the command the box module reports, in the order it
    /// reports it; empty while none runs. @p op is not consulted: the module
    /// names its own steps, and the sidebar's guess of the operation says less.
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

    /**
     * @brief Bare filament-sensor name CFS owns: "filament_sensor".
     *
     * K2 CFS exposes one filament_switch_sensor at the toolhead with the bare
     * name "filament_sensor". This name is conventional elsewhere, so it is
     * only claimed when CFS is the detected backend. Static and discovery-free;
     * @p discovery is accepted for signature uniformity. See
     * AmsBackend::sensor_belongs_to_backend (#1054).
     */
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

    [[nodiscard]] AmsSystemInfo get_system_info() const override;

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
        // handle_status() stamps SlotStatus::LOADED on the seated bay —
        // the lane a unit names in T{n}.filament, once the toolhead switch says
        // filament actually arrived - so the per-slot status answers the
        // per-slot question (#1199).
        t.has_per_slot_loaded_authority = true;
        t.supports_auto_heat_on_load = true;
        // supports_auto_heat_on_unload stays false: no CFS unload script we send
        // shows a heat. The bay scripts are cut-and-retract primitives, and the
        // bypass unload ends in a raw extruder retract (bypass_unload_gcode()).
        t.has_environment_sensors = true;
        // True: the CFS clears the toolhead without a lane. bypass_unload_gcode()
        // is exactly that script - QUIT_MATERIAL (heat, cut, retract) plus the
        // retract Creality's macro leaves out, or a BOX_CUT_MATERIAL fallback -
        // and it is built deliberately WITHOUT the bay envelopes,
        // because a stood-down box has no answer for a bay operation. An
        // unaccounted toolhead is that same lane-free situation.
        t.can_clear_unaccounted_toolhead = true;
        // classify_error() raises the auto-refill give-up messages as a fault, and it
        // does so while a job runs.
        t.raises_runout_fault = true;
        t.raises_runout_fault_during_job = true;
        // The box answers a runout only after Klipper's PAUSE has parked the head
        // and the runout gcode has purged: 11.2 s of measured motion plus the
        // untimed park and wipe (FILAMENT_BACKEND_CFS.md, "A runout with no box
        // fault").
        t.runout_fault_grace_s = 30;
        // The style for a CFS printer the printer database does not cover.
        t.toolhead_style_hint = helix::ToolheadStyle::CREALITY_K2;
        // The CFS cuts the filament at the end of a print and retracts it into
        // the box, and the next print feeds it back from there, so the toolhead
        // sensor reads empty for the whole time the printer sits idle.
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
    // Operations. Gated by AmsSubscriptionBackend's NVI wrapper.
    // select_slot_moves_toolhead() stays false: CFS has no select at all
    // (do_select_slot returns not_supported — it loads directly).
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;

  public:
    /// Unavailable both ways while uncalibrated_cutter_reason() holds.
    [[nodiscard]] HeadFilamentOps head_filament_ops(int head) const override;
    void note_operation_pending() override;
    void note_operation_abandoned() override;
    [[nodiscard]] bool failure_reported_by_firmware() const override;

  protected:
    AmsError do_change_tool(int tool_number) override;

  public:
    AmsError reset() override;
    /// False on Jacobean's module: it has no error-clear command. Its latched
    /// fault clears when the next command takes the path, when the box answers
    /// OK again, or on a Klipper restart.
    [[nodiscard]] bool reset_available() const override {
        return !reset_gcode(macro_variant_).empty();
    }
    AmsError recover() override;

  protected:
    AmsError do_cancel() override;

  public:
    /// Every CFS operation is one Klipper script holding the gcode queue to its end, so
    /// cancel()'s CANCEL_PRINT can only run after it: no Abort is offered.
    [[nodiscard]] bool can_cancel_operation() const override {
        return false;
    }
    /// Also ends the phase tracking, so a later sensor or heater edge cannot
    /// synthesize a sub-phase of an operation the restart already ended.
    void on_klipper_restarted() override;

    // Load-vs-swap decision. K1 official CFS upgrade firmware reports a
    // *preloaded* (cassette-staged) slot via current_slot with the nozzle still
    // empty, so on K1 only filament_loaded implies a cut-before-load is needed.
    // K2 keeps the base behavior (filament_loaded OR current_slot >= 0). (#968)
    //
    // Every CFS bay merges into one extruder, so the base class's per-lane
    // independence arm can never fire here — deferring to it on K2 keeps that
    // path in one place without changing the answer.
    [[nodiscard]] bool needs_unload_before_load(const AmsSystemInfo& info,
                                                int target_slot) const override {
        if (macro_variant_ != CfsMacroVariant::K1) {
            return AmsBackend::needs_unload_before_load(info, target_slot);
        }
        return info.filament_loaded;
    }

    // Slot management (user overrides persisted via shared FilamentSlotOverrideStore)
    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;

    /// The box's record of the bay's tag, kept while our own write-back holds
    /// the box record (helix::ams::fold_tag_frame).
    [[nodiscard]] std::optional<helix::ams::TagReading> tag_reading(int slot_index) const override;
    /// A stock box publishes each bay's whole tag record; the flat schema
    /// publishes no record to read a spool id from.
    [[nodiscard]] bool tags_name_spoolman_spools() const override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    // Explicit user-initiated override clear (e.g. "Clear slot metadata" button
    // in the AMS edit modal). Erases overrides_[slot_index], resets the
    // override-exclusive fields on the live SlotInfo, and fires
    // override_store_->clear_async. CFS firmware populates brand / color_name /
    // total_weight_g from its RFID material database, so those fields are
    // preserved. Only spool_name / spoolman_* / remaining_weight_g are zeroed.
    // Fork firmware also owns a persisted per-slot profile, cleared here with
    // _BOX_SLOT_CLEAR; stock K1/K2 dialects have no equivalent command.
    void clear_slot_override(int slot_index) override;

    // Bypass / external spool. Fork firmware owns the flow (selecting the
    // external slot to feed, BOX_UNLOAD to eject — box.py numbers the external
    // slot alongside the bays); stock K1/K2 firmware has no command for the holder,
    // so enabling is a declaration backed by toolhead-sensor confirmation and
    // the state is derived from the sensor + active-lane pair.
    AmsError enable_bypass() override;
    AmsError disable_bypass() override;
    [[nodiscard]] bool is_bypass_active() const override;
    /// The Flat payload's `external: true` entry: its presence and whatever
    /// spool data the box holds for it. nullopt on the stock schema.
    [[nodiscard]] std::optional<SlotInfo> external_spool_reading() const override;

    /**
     * @brief CFS auto-refill: available, firmware-managed, read-only.
     *
     * Stock firmware picks the refill spool itself from its own `same_material`
     * groups and exposes no per-slot mapping, so get_endless_spool_config()
     * answers empty there - that is what keeps the UI from drawing a backup
     * dropdown that could only ever read "None". The flat fork publishes its
     * swap plan (`runout.chain`), and that one edge is the relation (#1464).
     *
     * `enabled` comes from `box.auto_refill` (stock) / `box.runout_swap_enabled`
     * (flat fork) via AmsSystemInfo::endless_spool_enabled, so on and off are
     * distinguishable. When auto-refill is on
     * AND the frame carried `same_material` AND no group pairs two lanes,
     * `enabled` degrades to OnWithoutBackup (#1391): a runout would stop the
     * print despite the setting, and advertising plain On is a promise the box
     * cannot keep. Frames without the field (the flat dialect never sends it)
     * keep the plain On answer - no data is not a negative - and a stock delta
     * that omits the field retains the last known grouping (presence-gated
     * like filament_runout); only a schema switch to flat clears it. On the
     * fork, a published plan with an empty chain is the same OnWithoutBackup.
     *
     * @note Takes `mutex_`; callers must NOT hold it.
     */
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;

    /// The fork's swap plan as one directed edge (loaded slot -> chain head);
    /// empty on stock, with no plan published, or with swapping off.
    /// @note Takes `mutex_`; callers must NOT hold it.
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;
    /// The fork's swap chain where it publishes one; otherwise another loaded
    /// slot in this slot's same_material group, -1 when none is loaded.
    [[nodiscard]] std::optional<int> runout_backup_for(int slot) const override;

    /// The lane record names a material this box has no code for, its
    /// recycled base included, and the box reports none for the bay: its
    /// same_material groups leave the slot out.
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
    /// Native via BOX_MODIFY_TN, except on the Fork dialect: box.py registers
    /// no such command and exposes no tool->slot table to write. Fork firmware
    /// with BOX_PRINT_MAP takes the map for the next print as a pre-print send
    /// (build_preprint_gcode()); without it Fork has no remap route.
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

    /// `BOX_PRINT_MAP MAP=<tool>:<slot>,...` for the next print, or "" when
    /// the firmware has no BOX_PRINT_MAP. A start with nothing to map, or one
    /// check_preprint_remap() refuses, gets kClearPrintMapGcode so a map a
    /// start that never loaded left pending cannot apply to it. A full map
    /// needs no clear in front: it replaces the pending one. See
    /// print_map_gcode().
    [[nodiscard]] std::string build_preprint_gcode(const std::set<int>& tools_used,
                                                   const std::map<int, int>& remap) const override;

    /// Refuses a remap whose target slot is not one a manual load could
    /// feed (firmware_slot_locked()) or sits in a box that is not answering.
    /// A tool on kExternalSpoolSlot is refused when the firmware reports no
    /// external slot while it has BOX_PRINT_MAP.
    /// Only entries print_map_gcode() would send are checked: a tool left at
    /// its own slot, or one the file does not use, cannot refuse the print.
    /// @note Takes `mutex_`; callers must NOT hold it.
    [[nodiscard]] AmsError check_preprint_remap(const std::set<int>& tools_used,
                                                const std::map<int, int>& remap) const override;

  private:
    /// check_preprint_remap() against @p external_slot, the external slot index
    /// the caller read under the same hold of `mutex_`. Caller holds `mutex_`.
    [[nodiscard]] AmsError check_preprint_remap_locked(const std::set<int>& tools_used,
                                                       const std::map<int, int>& remap,
                                                       int external_slot) const;

  public:
    /// The Fork map for the next print, in BOX_PRINT_START's MAP= format: file
    /// tool, then global slot (our bay index). A tool remapped to
    /// kExternalSpoolSlot goes out as @p external_slot, the `index` the
    /// firmware reports for its `external: true` slot; with none reported
    /// (@p external_slot < 0) that entry is dropped, as any other negative
    /// slot is.
    ///
    /// With @p tools_used known the map names exactly those tools, a tool
    /// @p remap leaves out at its own slot (box.py's default T<n> = slot n),
    /// and it goes out even when nothing is remapped. The firmware keeps a map
    /// for the next print loaded within 10 minutes, and a full map overwrites
    /// one a start that never loaded left pending. Remap entries for tools the
    /// file does not use are dropped: the firmware refuses a start whose map
    /// disagrees with the file's tools.
    ///
    /// With @p tools_used empty (the file's tools are unknown) the map is the
    /// remap's entries alone, and "" when none moves a tool off its own slot.
    [[nodiscard]] static std::string print_map_gcode(const std::set<int>& tools_used,
                                                     const std::map<int, int>& remap,
                                                     int external_slot = -1);

    /// True on Fork firmware with BOX_PRINT_MAP that reports an `external: true`
    /// slot: the print map can then put a tool on the external spool.
    [[nodiscard]] bool print_map_reaches_external_spool() const override;

    /// Whether the print map carries @p tool: every tool when the file's
    /// tools are unknown, else only the ones it uses.
    [[nodiscard]] static bool print_map_names_tool(const std::set<int>& tools_used, int tool);

    /// The firmware registers BOX_PRINT_MAP with its empty-MAP= clearing form:
    /// kForkPrintMapRevision and later. The command is registered in Python, so
    /// no gcode_macro lookup can see it, and the revision is the only positive
    /// evidence the app has.
    [[nodiscard]] static bool fork_has_print_map(const nlohmann::json& box_json);

    /// Revision 3 has BOX_PRINT_MAP without the clear, so mapping is off there.
    static constexpr int kForkPrintMapRevision = 4;

    /// Drops whatever map is pending for the next print.
    static constexpr const char* kClearPrintMapGcode = "BOX_PRINT_MAP MAP=";

    /// The CFS owns its own tool->slot table and get_tool_mapping() returns it.
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }
    // Stock CFS firmware unloads filament from the toolhead at end-of-print and
    // reloads it as part of the next print-start sequence, so the toolhead is
    // expected to be empty at print-start and the pre-print runout warning is
    // suppressed. Fork firmware makes that unload an option and reports it as
    // box.unload_after_print_enabled; with it off, filament stays in the
    // toolhead and an empty one is worth the warning.
    [[nodiscard]] bool auto_unloads_after_print() const override {
        return unload_after_print_.load() != 0;
    }
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;
    /// Communication Test answers once a fresh `box` read has come back.
    AmsError do_run_device_action(const std::string& action_id, const std::any& value,
                                  DeviceActionDone on_done) override;

    /// What a fresh Fork `box` reading says about the RS-485 link: success when
    /// every box the firmware enumerated answered within its last polls, a
    /// NOT_CONNECTED failure naming the boxes that did not (or that none was
    /// found), and WRONG_STATE while the firmware has no status to judge by.
    /// user_msg is the headline, suggestion the detail.
    [[nodiscard]] static AmsError comm_test_verdict(const nlohmann::json& box_json);

    /// How long the Communication Test waits for the printer's reply.
    static constexpr uint32_t kCommTestTimeoutMs = 10000;

    // Cutter / purge-chute calibration and K2 belt tensioning
    //
    // K1 choreography verified against a K1 Max klippy.log, fw 2.3.5.33
    // (prestonbrown/helixscreen#1282); the chute flow is K1-only. A K2 has
    // none of the BOX_* calibration commands. Its stock firmware defines the
    // gcode_macros CALIBRATE_CUT_POS (wrapping MOTOR_CHECK_CUT_POS) and
    // BELT_TENSION (BELT_MDL_SET per axis); the Kalico port defines
    // BELT_TENSION too, and registers CALIBRATE_CUT_POS as a Python command
    // from [motor_control], not a macro (#2059). The belt button exists only
    // when the printer defines BELT_TENSION and has the tensioner motors; the
    // cutter button when helix::calibration::k2_cutter_calibration_available()
    // says the firmware offers CALIBRATE_CUT_POS.

    /// Cutter calibration, one result through @p on_result (main thread). On a
    /// K1, BOX_FIND_CUT_POS: the firmware homes X/Y, sweeps the cutter and
    /// rewrites cut_pos_y in box.cfg (~60s); ok carries the final "Found cut
    /// position" line (empty when none was captured). On a K2, the printer's
    /// CALIBRATE_CUT_POS macro, which reports no line HelixScreen parses. The
    /// failure that ended either early arrives with ok false.
    AmsError calibrate_cutter(
        std::function<void(bool ok, const std::string& line)> on_result = nullptr) override;

    /// K2 motorized belt tensioning: the printer's BELT_TENSION macro with no
    /// AXES, which tensions X and Y on both the stock and the Kalico macro.
    /// Refused during a print, while another calibration runs, and on a printer
    /// without the macro. @p on_result fires once on the main thread.
    AmsError tension_belts(
        std::function<void(bool ok, const std::string& detail)> on_result = nullptr) override;

    /// The K1's BOX_FIND_CUT_POS sweep only; a K2's CALIBRATE_CUT_POS was never timed.
    [[nodiscard]] bool cutter_calibration_takes_a_minute() const override;

    /// Chute steps 1+2: XYZ_ZERO (~55s full home) then
    /// COORDINATES_ADJUST_PREPARE (parks Y at the box's safe position).
    /// on_ready fires on the main thread once both completed and jogging may
    /// start. @p cancel_requested is polled at each step boundary: once set,
    /// remaining steps are dropped without on_ready (the caller has already
    /// left the flow). @p on_failed fires on the main thread when any step's
    /// gcode fails, with its error; the backend has already re-parked Y when
    /// PREPARE had run.
    AmsError
    start_chute_calibration(std::function<void()> on_ready = nullptr,
                            ChuteStepFailed on_failed = nullptr,
                            std::shared_ptr<std::atomic<bool>> cancel_requested = nullptr) override;

    /// Jog X by @p delta_mm with the same script form as jog_chute_y.
    AmsError jog_chute_x(float delta_mm) override;

    /// Jog Y by @p delta_mm using the stock screen's exact script form
    /// (SAVE_GCODE_STATE/G91/G0/M400/RESTORE_GCODE_STATE). The caller clamps
    /// the delta (ChuteJogGuard); the stepper's own position_min/max is the
    /// hard limit either way. Refused while a print owns the machine.
    AmsError jog_chute_y(float delta_mm) override;

    /// Chute save: COORDINATES_ADJUST_SAVE_POS (the firmware reads the LIVE
    /// toolhead position and rewrites extrude_pos_x/y in box.cfg; HelixScreen
    /// sends no coordinate) followed by Y_SAFE to re-park. Refused while a print
    /// holds the machine or X or Y is unhomed. on_saved fires on
    /// the main thread after both completed; @p on_failed when either gcode
    /// fails. A failed save is followed by Y_SAFE, an idempotent park; a failed
    /// park after a good save reports position_saved, keeps the pair the
    /// firmware wrote for last_chute_saved_position(), and sends nothing more.
    AmsError save_chute_position(std::function<void()> on_saved = nullptr,
                                 ChuteSaveFailed on_failed = nullptr) override;

    /// Abort path: re-park Y with CMD=Y_SAFE. Required once PREPARE has run,
    /// which is the point from which the toolhead is left off-park. Refused
    /// while a print holds the machine.
    AmsError exit_chute_calibration() override;

    /// The position pair the last successful save reported on the response
    /// stream ("cmd_save_extrude_pos x=.. y=..", or the SAVE_BOX_CFG echo).
    /// False when no line was captured, so the caller can fall back to a
    /// plain confirmation.
    [[nodiscard]] bool last_chute_saved_position(double& x_mm, double& y_mm) const override;

    /// The wiper box.cfg's clean positions place, from the configfile query
    /// each Klipper start makes (cfs::parse_chute_wiper). Main thread.
    [[nodiscard]] std::optional<ChuteWiperLine> chute_wiper() const override {
        return chute_wiper_;
    }

    /// Parse one save-response line into @p x_mm / @p y_mm. Accepts both the
    /// cmd_save_extrude_pos form and the SAVE_BOX_CFG ok echo. False when the
    /// line carries no pair.
    [[nodiscard]] static bool parse_chute_save_line(const std::string& line, double& x_mm,
                                                    double& y_mm);

    /// Parse a "Found cut position y: 304.0" sweep result into @p axis and
    /// @p value_mm. False when the line is not a found-position report.
    [[nodiscard]] static bool parse_cut_found_line(const std::string& line, char& axis,
                                                   double& value_mm);

    // Static parsers (public for testing)

    /// Decide which `box` shape this payload is. Stock is the default for
    /// anything ambiguous — every shipped CFS is stock, and misrouting one to
    /// the flat parser would report zero slots.
    [[nodiscard]] static CfsSchema detect_schema(const nlohmann::json& box_json);

    /// Parse a `box` object, dispatching on detect_schema().
    ///
    /// `own_labels` is the caller's snapshot of pushed_material_codes_ (nullptr
    /// when unavailable, e.g. from tests). It only ever REMOVES a false tag
    /// signal — see cfs::parse_stock_box.
    static AmsSystemInfo
    parse_box_status(const nlohmann::json& box_json,
                     const std::unordered_map<int, std::string>* own_labels = nullptr);

    /// Flat (`slots[]`) parse — community Kalico box.py reimplementations.
    static AmsSystemInfo parse_flat_box_status(const nlohmann::json& box_json);

    /// The fork's runout-swap plan (`box.runout`) as per-bay directed edges:
    /// edges[bay] = the bay a runout on it swaps to, or -1 (#1464). nullopt when
    /// the frame states nothing usable: no plan (null/absent, nothing loaded) or
    /// a chain head that names no other bay. An empty chain is engaged all -1,
    /// the one real negative.
    static std::optional<std::vector<int>> parse_flat_runout_edges(const nlohmann::json& box_json);

    /// Fold a persisted flat-schema fingerprint with exactly three pipes
    /// (material|brand|product|colour, the legacy four-field composite) onto
    /// the current two-field shape, so an upgrade does not read every stored
    /// spool as a swap at its first poll. Fewer or more pipes is already
    /// current or a value no build of ours wrote, and is left as found.
    static std::string normalize_legacy_flat_fingerprint(const std::string& stored);

    /// The schema whose feed builds a fingerprint of this shape, or nullopt
    /// when either could have: stock joins the raw material_type code and
    /// "0RRGGBB" colour_value, flat joins a material name and six hex digits.
    /// A baseline of one schema's shape never equals a reading of the other's,
    /// so check_hardware_event_clear compares only their colours across it.
    static std::optional<CfsSchema> fingerprint_schema(const std::string& fingerprint);

    /// True when this `box` payload comes from the community box.py, i.e. the
    /// firmware speaks CfsMacroVariant::Fork.
    ///
    /// Requires `api_version == 1`, the explicit version for this command
    /// dialect. Do not infer commands from the `slots[]` status layout alone;
    /// another firmware may expose the same flat layout. The Fork commands are
    /// registered in Python, so PrinterDiscovery::has_macro() cannot see them.
    [[nodiscard]] static bool detect_fork_dialect(const nlohmann::json& box_json);

    /// `_BOX_SLOT_SET` — the Fork counterpart to the stock BOX_MODIFY_TN_DATA
    /// color write. Returns "" when the module would reject the command.
    ///
    /// SLOT, MATERIAL and COLOR are all required by box.py's cmd_slot_set, so
    /// unlike the stock path this cannot be a color-only write; the caller must
    /// supply the slot's material. Material is uppercased here to match the
    /// module's own `str(material).strip().upper()` normalization, so a later
    /// status frame echoes back exactly what we sent.
    static std::string slot_set_gcode(int global_slot_index, const std::string& material,
                                      uint32_t color_rgb, const std::string& brand,
                                      const std::string& name, int spoolman_id);

    /// The Fork command that loads firmware slot @p slot as one operation.
    ///
    /// `BOX_SELECT_SLOT SLOT=<n>` when @p select_slot, else `T<n>`. Firmware
    /// with print mapping reads `T<n>` as the file's tool during a mapped
    /// print, so a manual load sent as `T<n>` would feed the slot that tool is
    /// mapped to; BOX_SELECT_SLOT always names the slot. Firmware without print
    /// mapping registers no BOX_SELECT_SLOT, and there `T<n>` is the slot.
    static std::string fork_slot_gcode(int slot, bool select_slot);

    /// The payload's `api_revision`, 1 when absent (the revision that predates
    /// the field).
    [[nodiscard]] static int fork_api_revision(const nlohmann::json& box_json);

    /// The firmware registers BOX_SELECT_SLOT and the rest of print mapping:
    /// always from revision 2, and on revision 1 when `print_mapping_version`
    /// is 1.
    [[nodiscard]] static bool fork_has_print_mapping(const nlohmann::json& box_json);

    // GCode helpers (public for testing)
    /// @param fork_select_slot Fork only: see fork_slot_gcode().
    static std::string load_gcode(int global_slot_index,
                                  CfsMacroVariant variant = CfsMacroVariant::K2,
                                  bool fork_select_slot = false);
    static std::string unload_gcode(CfsMacroVariant variant = CfsMacroVariant::K2);

    /// A manual purge of @p length_mm at @p feedrate_mm_min, made over the purge
    /// chute: the same go-to-extrude-position / fan save / park / state restore
    /// the stock dialect's own operations use, around a relative extrude. No
    /// bay command (BOX_CHECK_MATERIAL, BOX_MODE_WAIT): a purge pushes whatever
    /// is in the nozzle, which may be a bypass spool the box has no answer for.
    /// No BOX_NOZZLE_CLEAN either, matching the load, which ends at its extrude.
    static std::string chute_purge_gcode(int length_mm, int feedrate_mm_min);

    /// chute_purge_gcode() when the stock dialect reports a configured chute
    /// (`[box] has_extrude_pos`) and X and Y are homed; "" otherwise, so the
    /// caller keeps its in-place extrude.
    [[nodiscard]] std::string manual_purge_gcode(int length_mm, int feedrate_mm_min) const override;

    /// Unload the external / bypass spool on the stock (K1/K2) dialect.
    ///
    /// Not a variant of unload_gcode(). That script ends in the box's own
    /// retract primitive — `CR_BOX_RETRUDE` / `BOX_RETRUDE_MATERIAL` — which is
    /// keyed on a bay: `box_wrapper.cpython-39.so` carries the literal
    /// `[box] retrude, no tnn`. A bypass spool is hand-fed straight into the
    /// toolhead with the box stood down (`BOX_ENABLE_CFS_PRINT ENABLE=0`), so
    /// there is no bay to reel into and the retract silently no-ops. Observed on
    /// a K2 Plus 2026-08-18: the cut ran (`[box] cut to return OK`), nothing
    /// else did, and the filament stayed in the extruder.
    ///
    /// Creality's own answer is the `QUIT_MATERIAL` macro — the non-CFS spool
    /// holder unload that ships in the same config as the `BOX_*` family:
    /// go to the extrude position, heat if filament is present, cut, retract
    /// 10 mm with the extruder, park. Preferred whenever the printer defines it.
    ///
    /// @param variant           Macro dialect; Fork never reaches here (its
    ///                          `BOX_UNLOAD` picks the external branch itself).
    /// @param has_quit_material `QUIT_MATERIAL` is defined on this printer.
    static std::string bypass_unload_gcode(CfsMacroVariant variant, bool has_quit_material);

    /// Load the external / bypass spool on the stock (K1/K2) dialect.
    ///
    /// The mirror of bypass_unload_gcode(), and broken for the same reason
    /// before it existed: load_gcode() resolves a slot through
    /// CfsMaterialDb::slot_to_tnn(), which has no answer for the bypass
    /// sentinel, so do_load_filament() refused with invalid_slot and there was
    /// no way to load an external spool through the app at all.
    ///
    /// Creality's own answer is `LOAD_MATERIAL`, the non-CFS spool-holder load
    /// that ships beside QUIT_MATERIAL: go to the extrude position, save the
    /// fan, pre-flush, then heat and flush — both flush steps gated on the
    /// toolhead switch, so the vendor's workflow is exactly "the user feeds to
    /// the sensor and the macro pulls it in from there". That gating is also the
    /// trap: with nothing at the sensor the macro moves, cools and parks without
    /// touching the extruder, so it reports success having loaded nothing.
    ///
    /// @param variant           Macro dialect; Fork never reaches here (its own
    ///                          T<external> command owns the attended load).
    /// @param has_load_material `LOAD_MATERIAL` is defined on this printer.
    static std::string bypass_load_gcode(CfsMacroVariant variant, bool has_load_material);
    static std::string swap_gcode(int global_slot_index,
                                  CfsMacroVariant variant = CfsMacroVariant::K2,
                                  bool fork_select_slot = false);
    /// Clear a latched box error, or "" where the dialect has no such command
    /// (the Fork's box.py registers none; its faults clear with the box state).
    static std::string reset_gcode(CfsMacroVariant variant = CfsMacroVariant::K2);

    /// Resume the box after an error. Dialect-dependent: K1's box extension
    /// and the Fork's box.py register no `cmd_error_resume_process`, so
    /// `BOX_ERROR_RESUME_PROCESS` is an unknown command there. See the
    /// implementation for the evidence.
    static std::string recover_gcode(CfsMacroVariant variant = CfsMacroVariant::K2);

    /// Result of checking a finished operation against what it was supposed to
    /// achieve. See `verify_phase_outcome()`.
    enum class PhaseVerdict {
        Ok,                    ///< End state matches the operation's intent
        Unverifiable,          ///< No toolhead filament-sensor reading has ever arrived
        LoadDidNotReachNozzle, ///< Load/swap finished with no filament at the nozzle
        UnloadLeftFilament,    ///< Unload finished with filament still at the nozzle
    };

    /// Decide whether a completed CFS operation actually did what it was asked.
    ///
    /// The `BOX_*` primitives are workflow internals, not an API with clean
    /// success semantics: on failure they *record and queue* an error rather
    /// than raising at the failing command, so the gcode script drains
    /// normally and every RPC reports success while nothing moved. Gcode
    /// acceptance therefore proves only that Klipper parsed our text. The
    /// toolhead filament switch is the one independent physical witness, and
    /// this is the rule that reads it. See
    /// docs/devel/printer-research/CREALITY_CFS_K1_INTERNALS.md § "Failures are deferred".
    ///
    /// Pure: no locking, no member access, so the policy is testable on its
    /// own. `op` is the latched intent (`PhaseTracker::intent`), never
    /// `system_info_.action`, which by completion holds a synthesized
    /// sub-phase instead.
    ///
    /// Deliberately conservative — it reports a failure only on unambiguous
    /// evidence. Without a sensor reading it answers `Unverifiable`, because a
    /// false "load failed" modal on a printer that loaded fine is worse than
    /// staying quiet.
    /// `bypass_unload` exempts the external-spool unload from the
    /// filament-must-be-gone rule. That unload ends with filament still at the
    /// toolhead switch by design: nothing reels a bypass spool back down a lane,
    /// so both QUIT_MATERIAL and our fallback retract clear of the melt zone and
    /// stop, leaving the user to pull the rest out (ui_manual_pull_prompt says
    /// so). Judging it by the bay rule turned every bypass unload into
    /// UnloadLeftFilament, which then disarmed the very prompt that was supposed
    /// to fire.
    [[nodiscard]] static PhaseVerdict verify_phase_outcome(AmsAction op, bool sensor_ever_read,
                                                           bool filament_at_end,
                                                           bool bypass_unload = false);

    /// Untranslated catalog key for a non-Ok verdict, or empty for `Ok` /
    /// `Unverifiable`. Separate from the rule so the wording can move without
    /// touching the policy or its tests. @p spool_used_up (box.filament_useup)
    /// turns UnloadLeftFilament into hand-removal guidance: the strand has left
    /// the box, so no box retract can pull it back and retrying cannot help.
    [[nodiscard]] static std::string phase_verdict_message(PhaseVerdict verdict,
                                                           bool spool_used_up = false);

    /// True when the toolhead switch now contradicts the condition a failed
    /// verdict reported: filament gone after UnloadLeftFilament, or arrived
    /// after LoadDidNotReachNozzle. The user fixing it by hand is the usual
    /// way out, and nothing else would retire the fault.
    [[nodiscard]] static bool phase_fault_resolved(PhaseVerdict verdict, bool filament_detected);

    /// True when a `filament_useup` edge means the box ran a spool dry while a
    /// job is running and the toolhead still has filament. The firmware stays
    /// silent then and the print carries on with what is left in the tube, so
    /// this is the only notice the user gets before the toolhead runs dry. An
    /// empty toolhead is excluded: the firmware's own runout fault speaks then.
    [[nodiscard]] static bool box_runout_needs_notice(int prev_useup, int useup, bool job_running,
                                                      bool toolhead_has_filament);

    /// True when the lifecycle moving from @p prev to @p now ends a job, so a box
    /// error the job latched has to be cleared before the next one starts. The
    /// stock firmware's `BoxSave` keeps one error until `BOX_ERROR_CLEAR`, and a
    /// later fault that finds it set returns early without re-arming the toolhead
    /// runout sensor, so the next print's runout is never caught (#2250). Stock
    /// Creality screens clear it themselves; nothing does once HelixScreen runs
    /// instead of them.
    [[nodiscard]] static bool job_end_clears_box_error(PrintState prev, PrintState now,
                                                       bool box_fault_reported);

    /// True when @p raw_line is a `!!` line carrying a box fault code (`key8xx`).
    [[nodiscard]] static bool is_box_fault_line(const std::string& raw_line);

    /// Surface a verification failure to `AmsErrorBridge`, which polls this on
    /// the rising edge into `AmsAction::ERROR`.
    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// Recognize the CFS runout handler's give-up messages and turn them into a
    /// CRITICAL runout fault with recovery buttons.
    ///
    /// Unlike AFC's and Happy Hare's overrides this deliberately claims
    /// **non-`!!`** lines: the box announces that it will not swap spools with
    /// `respond_info()`, which reaches us as a `// `-prefixed response. `!!`
    /// lines are handed straight back so the generic classifier keeps owning
    /// every `key8xx` code (including key840's "Reset CFS" action) exactly as
    /// before — that separation is what stops a runout double-surfacing.
    ///
    /// See docs/devel/printer-research/CREALITY_CFS_K2_INTERNALS.md § "Runout and auto-refill"
    /// for the firmware sequence these strings come from.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// The #1199 pair read together for the pre-print unaccounted gate:
    /// toolhead switch detected while no bay letter (T{n}.filament) names the
    /// seated lane. nullopt until the switch has ever published a reading.
    /// current_slot < 0 deliberately includes the bypass sentinel (-2):
    /// bypass suppression is centralized in the gate layer's
    /// any_bypass_active early-out (gate_unaccounted_toolhead_filament,
    /// print_start_checks.cpp) — do not narrow to == -1.
    [[nodiscard]] std::optional<bool> toolhead_filament_unaccounted() const override;
    /// The lane-free clear is the bypass unload, which Fork routes through its
    /// own BOX_UNLOAD and an unverified flat module refuses.
    [[nodiscard]] bool can_clear_unaccounted_toolhead() const override;
    /// bypass_unload_gcode(), reached through the bypass slot.
    [[nodiscard]] int unaccounted_toolhead_clear_slot() const override;

  protected:
    /// Recovery buttons for a CFS runout. **Caller must hold mutex_** (base
    /// contract; this override takes no lock of its own and mutex_ is not
    /// recursive).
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
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override {
        apply_record_temps_locked(slot_index, slot);
    }
    /// The attached bay count, or the whole TNN alphabet while the box size
    /// is still unknown. Caller holds mutex_.
    [[nodiscard]] int slot_index_bound_locked() const override;
    /// OrcaSlicer sends the lane as the tool, so on Fork the bypass record sits
    /// at the firmware's own external slot (box.py registers T<that>); stock
    /// has no external T command, and takes 16 (lane17), past the highest bay
    /// a chain numbers. Caller holds mutex_.
    [[nodiscard]] int bypass_lane_index_locked() const override;

    /// Write a person's edit of @p global_index to the box, which holds the
    /// slot's colour and material.
    ///
    /// Stock: `BOX_MODIFY_TN_DATA ADDR=<1..4> NUM=<A|B|C|D> PART=<field>
    /// DATA=<value>` (registered by the box_wrapper C extension, not in
    /// `gcode/help`; format from K2's master-server binary, confirmed against
    /// the K1 module), persisting to the box's tn_data.json:
    ///  - `color_value`: `0RRGGBB`, or `-1` for a cleared colour.
    ///  - `material_type`: the 6-char code material_code_locked() finds, `-1`
    ///    for an emptied material, or no write when the box has no code for
    ///    it (the lane record holds that material).
    /// Then `BOX_UPDATE_SAME_MATERIAL_LIST`, as Creality's own UI sends.
    ///
    /// Fork: `_BOX_SLOT_SET` with every field the module holds, or
    /// `_BOX_SLOT_CLEAR` when the edit empties the material it requires.
    /// An unidentified flat module has no write and refuses.
    ///
    /// **CRITICAL:** invalid args (ADDR=0, a malformed payload) raise a
    /// `TypeError` in box_wrapper that Klipper escalates to `invoke_shutdown`,
    /// so the slot is validated before any gcode is formatted.
    ///
    /// Returns the dispatch's error when the write did not go out, so the
    /// caller refuses the edit. Virtual + protected so test subclasses can
    /// capture the gcode without a live Moonraker connection.
    /// @p on_written and @p on_rejected are execute_gcode()'s answers for the
    /// identity write itself.
    virtual AmsError push_slot_identity_to_firmware(
        int global_index, const SlotInfo& info, helix::SharedCallback<void()> on_written = nullptr,
        helix::SharedCallback<void(const MoonrakerError&)> on_rejected = nullptr);

    /// The 6-char material_type code to write for @p material: the catalog
    /// product @p catalog_id names, then a code this box reported for
    /// @p brand (Generic when empty) and the material, then the catalog's
    /// generic code for it, then any code this box reported for the material.
    /// A catalog code is written in the full form the box reported it, and an
    /// unreported one only when it is generic (prefix 0, the form a K1's
    /// tn_data.json carries). With none for the material itself and
    /// MaterialCodeReach::OrRecycledBase, a recycled grade takes the code of
    /// the material it recycles ("RePETG" takes PETG's); every other name stays
    /// without one ("Silk PLA", "PETG-CF15"), since its base polymer's code
    /// would pair it with plain stock. "" when the box has no code for it.
    /// Caller holds mutex_.
    enum class MaterialCodeReach { ExactOnly, OrRecycledBase };
    [[nodiscard]] std::string
    material_code_locked(const std::string& material, const std::string& brand,
                         const std::string& catalog_id,
                         MaterialCodeReach reach = MaterialCodeReach::OrRecycledBase) const;

    /// Which fields of a bay's Firmware observation stand beside @p record.
    /// Shared by file_box_readings() (Firmware arriving after Record) and
    /// reconcile_firmware_for_record() (Record arriving after Firmware) so both
    /// apply the exact same record-stands, vender-guess and Generic-code rules.
    struct FirmwareYield {
        bool keep_material = false;
        bool keep_brand = false;
    };
    [[nodiscard]] FirmwareYield
    firmware_yields_to_record_locked(bool box_has_material_code, std::string_view box_brand,
                                     const std::optional<helix::ams::Observation>& record) const;

    /// Whether @p record names a material this stock box has no code of its own
    /// for. The box then carries the previous label's code or its polymer's,
    /// and the record's material is what the lane shows. Caller holds mutex_.
    [[nodiscard]] bool
    record_material_stands_locked(const std::optional<helix::ams::Observation>& record) const;

    /// Tells Creality's local daemon what an acknowledged slot-identity write set
    /// (cfs_daemon_sync.h). Best effort and non-blocking: it queues the notice and
    /// returns. Virtual so a test can capture the record instead of sending it.
    virtual void notify_slot_daemon(const helix::cfs::DaemonMaterial& material);

    /// Where notify_slot_daemon() sends; a test points it at its own port.
    helix::cfs::DaemonEndpoint daemon_endpoint_;

  private:
    friend class helix::CfsTestAccess;

    // The box frame and its sibling objects, one named step each.
    struct BoxFrame;
    /// A `box` object: classify, latch the schema, merge stock deltas, parse,
    /// then apply the full frames under mutex_. Inserts to probe land in
    /// @p insert_probes for dispatch after the lock.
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
    /// Shows the latched box fault as ERROR, outside a job and between
    /// commands. Under mutex_.
    void raise_box_fault_locked();
    /// The lane resolve convergence point, once per bay.
    void converge_box_lanes_locked(BoxFrame& frame);
    void apply_filament_sensor(const cfs::FilamentSensorDelta& sensor);
    /// True when the extruder temperature moved the action.
    bool apply_extruder_telemetry(const cfs::ExtruderTempDelta& extruder);
    void apply_motor_control(const cfs::MotorControlDelta& motor);

    std::string current_tnn_;
    bool motor_ready_ = true;

    /// Every stock `box` frame since the last flat one, merged: what the stock
    /// parse reads, since one frame carries only the units that changed.
    /// handle_status runs on the main thread only.
    nlohmann::json stock_box_state_ = nlohmann::json::object();
    /// Every flat `box` frame since the session began or the last stock one,
    /// merged per top-level field: what the flat parse reads, since a frame
    /// carries only the fields that changed (a slot edit sends `slots` and no
    /// temp_c). Main thread only, like stock_box_state_.
    nlohmann::json flat_box_state_ = nlohmann::json::object();

    // K1 vs K2 macro dialect, latched in ctor from PrinterDetector. Most
    // callers route through dispatch_action_script and pull the macro string
    // from the static helpers (load_gcode/unload_gcode/swap_gcode), so this
    // is read on the script-build side, not in hot paths.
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

    /// Every calibration flow moves the machine; only one may own it at a
    /// time. Set once a flow's first gcode is on the wire, cleared in every
    /// terminal callback (ready, saved, result, failed, cancelled).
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

    /// Sends one long-running calibration command under calibration_in_flight_:
    /// refused during a print or while another calibration runs. @p on_done
    /// fires once on the main thread, (true, "") on completion or (false,
    /// Klipper's message) on failure, after the lock is released.
    AmsError
    run_calibration_command(const std::string& gcode,
                            std::function<void(bool ok, const std::string& detail)> on_done);

    /// Monotonic count of box.map parses — firmware-sourced by construction,
    /// since the optimistic path writes system_info_ via assign_tool_slot()
    /// and never touches this (#1270).
    uint64_t firmware_map_generation_ = 0;

    /// The last Flat payload's external-holder entry (external_spool_reading()).
    std::optional<SlotInfo> external_spool_reading_;

    /// Box schema last seen on the wire, latched by handle_status.
    ///
    /// Separate axis from macro_variant_ above: the dialect is latched once in
    /// the constructor from the printer model, but the schema cannot be — the
    /// affected printers report as stock K2 hardware, so it is only knowable
    /// from a payload. Stock until a payload says otherwise.
    ///
    /// Payload layout only. The command dialect is selected independently;
    /// Flat + Fork is supported, while an unidentified Flat implementation is
    /// kept off stock command paths. Atomic so capability() can ask it without the lock.
    std::atomic<CfsSchema> schema_{CfsSchema::Stock};

    /// slots[] index of the `external: true` entry in the last Flat payload,
    /// -1 when none was seen. The Fork firmware registers `T<external_slot>`
    /// itself (external_slot = max_physical_slot + 1, so it moves with the
    /// configured box_count) — this records what the payload actually said
    /// rather than recomputing the arithmetic.
    int external_slot_index_ = -1;

    /// Fork firmware registers BOX_SELECT_SLOT (fork_has_print_mapping() of the
    /// merged flat state), so manual loads name the slot rather than T<n>.
    /// Written by handle_status on the main thread; read by command builders.
    std::atomic<bool> fork_select_slot_{false};

    /// Fork firmware registers BOX_PRINT_MAP (fork_has_print_map() of the
    /// merged flat state). Same writer and lifetime as fork_select_slot_.
    std::atomic<bool> fork_print_map_{false};

    /// Fork firmware reports each box's link in `boxes[]` (revision 2 and later),
    /// the only reading a Communication Test can judge by. Same writer and
    /// lifetime as fork_select_slot_.
    std::atomic<bool> fork_box_links_{false};
    /// box.unload_after_print_enabled as last reported: -1 when the firmware
    /// reports no such option (stock, which always unloads), else 0 or 1.
    std::atomic<int> unload_after_print_{-1};

    /// Stock dialect only: a client has declared bypass intent (sidebar toggle
    /// ON after the chained unload). Held in Moonraker as kBypassDeclaredKey in
    /// HelixScreen's own namespace and read with every lane-record refresh,
    /// since the box cannot
    /// hold it: its `enable` can return to 1 by itself across a restart with
    /// the external spool still feeding. Paired with BOX_ENABLE_CFS_PRINT ENABLE=0
    /// on enable (the box must stand down or it can drive bay filament into a
    /// tube the external spool occupies) and ENABLE=1 on disable. The engaged
    /// display state is confirmed by the toolhead sensor. The Fork dialect
    /// never sets it — its firmware owns the external slot natively.
    bool bypass_declared_ = false;

    /// The key (FilamentSlotOverrideStore::save_key_async()) holding the bypass
    /// declaration.
    static constexpr const char* kBypassDeclaredKey = "cfs_bypass_declared";

    /// Write or withdraw the declaration in Moonraker. Caller holds mutex_.
    void persist_bypass_declared_locked(bool declared);

    /// The declaration this client last wrote, until a lane-record read
    /// returns it or the write fails; reads disagreeing with it meanwhile are
    /// older than the write. Under mutex_.
    std::optional<bool> bypass_declared_unconfirmed_;

    /// Declaration-key reads issued so far, and the count when this client's
    /// pending write was acked. A read numbered past it is newer than the
    /// write. Under mutex_.
    uint64_t bypass_reads_issued_ = 0;
    std::optional<uint64_t> bypass_write_acked_at_read_;

    /// Counts enable_bypass() and disable_bypass() requests, so the answer to a
    /// disable cannot withdraw a declaration made after it. Under mutex_.
    uint64_t bypass_request_ = 0;

    /// This session wrote the missing declaration key as false. Under mutex_.
    bool bypass_key_seeded_ = false;

    /// Read the declaration with every lane-record refresh and poll.
    void refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) override;

    /// Adopt the declaration a read found (this client's or another's).
    /// Returns true when it changed. Caller holds mutex_.
    /// @p read is the refresh_backend_keys() read that returned it (0: none).
    bool adopt_bypass_declaration_locked(bool declared, uint64_t read = 0);

    /// SUCCESS for stock schemas and the identified Fork dialect; returns
    /// not_supported for an unidentified Flat implementation.
    [[nodiscard]] AmsError reject_if_flat_schema(const char* operation) const;
    /// Whether the box speaks a command set we have verified: any non-flat box,
    /// or a flat one paired with the Fork dialect.
    [[nodiscard]] bool flat_schema_verified() const;

    /// Stock-dialect bypass derivation: filament at the toolhead with no
    /// active CFS lane means the user hand-fed the external holder — map
    /// current_slot to the -2 sentinel, and back to -1 when the filament
    /// leaves the sensor. Caller must hold mutex_. Flat/Fork is excluded
    /// (that firmware reports the external slot itself) as is any non-IDLE
    /// action (a mid-load sensor rise is the bay feed, not a bypass engage).
    void derive_stock_bypass_locked();

    /// The bay @p slot_index names, or nullptr when it names none. Caller
    /// holds mutex_.
    SlotInfo* bay_locked(int slot_index);

    /// Whether @p edited is the bay as it stands, less the link to its spool. Takes mutex_.
    [[nodiscard]] bool only_unlinks_bay(int slot_index, const SlotInfo& edited) const;

    /// Dispatch a load/unload/swap CR_BOX_* script with proper completion
    /// semantics: ensures the toolhead is homed, sends the gcode, and flips
    /// `system_info_.action` back to IDLE *only when Klipper finishes the
    /// entire script* (success or error). The previous design relied on the
    /// `filament_switch_sensor` flipping to declare "done" — but that sensor
    /// triggers at the toolhead extruder, which is reached at the *end of
    /// CR_BOX_EXTRUDE* (step 2 of 5). The remaining `CR_BOX_WASTE` and
    /// `CR_BOX_FLUSH` (~3 min of nozzle-at-240 °C extrusion) ran while the
    /// UI told the user the load was idle.
    /// Marked virtual so test subclasses can capture the assembled load/swap/
    /// unload script (and the WITH/WITHOUT-material selection that produced it)
    /// without a live Moonraker connection. Private -- test access to call the
    /// real implementation directly goes through the helix::CfsTestAccess friend
    /// shim (tests/test_helpers/cfs_test_access.h), not a `using` declaration.
    virtual AmsError dispatch_action_script(std::string gcode);

    /// Undo the derived LOADED stamp, putting back whatever the last parse
    /// wrote there. Caller must hold mutex_. Runs at the TOP of
    /// handle_status so check_hardware_event_clear, the lane_data mirror
    /// and apply_resolved_lane all see firmware truth rather than a synthesized
    /// seat; restoring the saved status (rather than assuming AVAILABLE) is
    /// what keeps a bay firmware called EMPTY from acquiring a phantom spool
    /// when the toolhead clears. A no-op when the slot vector was rebuilt
    /// underneath the stamp, since the fresh parse already wrote truth there.
    void clear_seated_slot_stamp_locked();

    /// Re-derive the LOADED stamp from the aggregate pair and apply it. Caller
    /// must hold mutex_. CFS publishes the seated bay across two signals that
    /// arrive on separate frames — the per-unit T{n}.filament letter names the
    /// lane, the toolhead filament_switch_sensor says whether anything reached
    /// the nozzle — so this runs at the END of handle_status, after both
    /// branches have had their say, and again after the optimistic current_slot
    /// writes in load_filament()/change_tool().
    ///
    /// The stamp is applied even over an EMPTY bay: a spool pulled while still
    /// threaded leaves filament at the toolhead that the user must be able to
    /// unload, and refusing to stamp there would blank the active-lane
    /// highlight in exactly that case.
    void apply_seated_slot_stamp_locked();

    /// Global index the LOADED stamp currently sits on, and the status the
    /// parse had written there before it was overwritten. -1 / UNKNOWN when no
    /// stamp is outstanding.
    int seated_stamp_slot_ = -1;
    SlotStatus seated_stamp_prev_ = SlotStatus::UNKNOWN;

    /// Layer a configured FilamentSlotOverride for `slot_index` over `slot`,
    /// mutating `slot` in place. Override wins for every non-default field;
    /// default sentinels (empty strings, spoolman_id 0, weights -1, color_rgb 0)
    /// fall through to firmware-reported data. Callers must hold mutex_.
    /// Called from handle_status AFTER firmware parse populates the slot
    /// and AFTER check_hardware_event_clear, so the final SlotInfo visible via
    /// get_slot_info reflects the override layer.

    /// Hardware-event detection: CFS exposes per-slot RFID material data. The
    /// composite (material_type + color_value) raw RFID strings form a
    /// per-slot fingerprint. When the fingerprint changes between parses, the
    /// physical spool was swapped — clear the stored override so stale
    /// spool_name / spoolman_id / remaining_weight_g from the previous user
    /// don't bleed onto the new spool.
    ///
    /// Empty observed_uid (no tag / sentinel `-1` / `None`) is treated as
    /// "no signal" — never updates the baseline and never clears. First
    /// observation for a slot establishes the baseline and NEVER fires a
    /// clear. Must be called BEFORE apply_resolved_lane so the clear's field
    /// reset isn't masked by a stale declaration.
    ///
    /// CFS-specific field policy on clear: CFS firmware populates
    /// brand/color_name/total_weight_g from its material database via RFID
    /// lookup, so those fields are NOT zeroed here — the parse has already
    /// written firmware-truth for the newly-inserted spool. Only strictly
    /// override-exclusive fields (spool_name / spoolman_id /
    /// spoolman_vendor_id / remaining_weight_g) are reset.
    ///
    /// Our own edits write color_value and material_type, so the box echoes
    /// an edit back as a fingerprint change. A change on a lane with an edit
    /// of ours in flight (@p edit_in_flight, read before the frame's readings
    /// were filed, since a reading that echoes the edit withdraws it), or
    /// while the bay's last write is unconfirmed (unconfirmed_writes_), is
    /// that echo and clears nothing.
    ///
    /// Returns true iff the override was cleared, so the caller can skip the
    /// lane_data mirror for this parse (a DELETE and a POST against the same
    /// lane_data key in one pass is a write race — see handle_status).
    [[nodiscard]] bool check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                                  const std::string& observed_uid,
                                                  bool edit_in_flight);

    /// Clear a stale auto-mirrored override when firmware reports the bay
    /// EMPTY. CFS has no other ejection path: the RFID fingerprint LATCHES
    /// after a spool is pulled, so check_hardware_event_clear sees Unchanged
    /// forever and the lane_data record would keep advertising a spool that
    /// isn't there: stale color/material published to OrcaSlicer, and a lane
    /// that goes on declaring an identity for a bay holding nothing.
    ///
    /// Overrides that declare a colour or material, or carry identity, are
    /// RETAINED across an empty bay: a deliberate assignment means "this is
    /// what lives in this slot", and a slot that is merely unloaded must not
    /// lose it. Only records that declare nothing and carry no identity, which
    /// by construction came from the firmware auto-mirror, are erased. Matches
    /// the AD5X IFS policy of retaining the lane->Spoolman override across
    /// empty (#1071).
    ///
    /// Caller must hold mutex_ and must call this BEFORE apply_resolved_lane.
    /// Returns true iff the override was cleared.
    [[nodiscard]] bool clear_stale_override_on_removal_locked(SlotInfo& slot, int slot_index);

    /// Brand is kept: the RFID material database names it.
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.brand = true};
    }

    /// Runout-episode bookkeeping (#1390). filament_runout is a box-wide
    /// STICKY latch (set by "spool used up", cleared only by a successful
    /// extrude), so an EMPTY bay alone cannot tell a transient unreadable-tag
    /// read from a confirmed runout. This helper observes the latch per full
    /// box frame and, on a 0 -> 1 rise it actually witnessed, captures
    /// system_info_.current_slot as the lane that ran out - the active-lane
    /// signal is gone (-1) by the time the exhausted spool is pulled, so the
    /// lane must be latched at the edge, not read at the empty poll.
    ///
    /// Mirrors the AmsState runout-indicator discipline (ams_state.cpp
    /// sync_from_backend): a first sighting already at 1 seeds the
    /// observation but is NOT an edge - there is no before-state to rise
    /// from, so a session that starts mid-runout arms nothing and the link
    /// survives. The episode ends when the latch is observed clearing again
    /// (whatever empties the lane next is a deliberate unload, not this
    /// runout) or when strip_spoolman_link_on_runout_locked consumes it.
    ///
    /// Caller must hold mutex_. Runs inside handle_status AFTER the
    /// current_slot update (the capture reads the settled active lane) and
    /// BEFORE the override convergence loop (the strip reads runout_lane_).
    void update_runout_episode_locked();

    /// One-shot #1390 strip. When the lane captured at the runout edge reads
    /// EMPTY and its override still remembers a Spoolman link, drop ONLY the
    /// Spoolman handles (spoolman_id / spoolman_filament_id /
    /// spoolman_vendor_id) - brand, material, color, catalog pick,
    /// declarations and temperatures describe the lane's contents and
    /// survive ("unlinking means stop tracking this in Spoolman, not forget
    /// what is in the lane", SlotInfo::clear_spoolman_link semantics applied
    /// to the persisted record; spool_name stays too, as lane identity).
    /// The exhausted spool's id must not survive a
    /// confirmed runout: the early return in clear_stale_override_on_
    /// removal_locked kept it alive, and it was re-asserted onto whatever
    /// fresh spool the user loaded next. Declarations do not protect the id -
    /// they guard color and material, and the link carries none.
    ///
    /// Persists with save_async (POST of the whole stripped record), NOT
    /// clear_override_locked, whose clear_async DELETEs the record the
    /// identity fields must keep. One episode strips at most one lane:
    /// runout_lane_ is consumed here, so a later transient EMPTY read of the
    /// same bay cannot strip a freshly relinked spool.
    ///
    /// Caller must hold mutex_ and must call this BEFORE apply_resolved_lane,
    /// which re-paints from the lane sources, so the retraction this performs
    /// has to be in place first or the old id lands on the live slot for this
    /// poll.
    void strip_spoolman_link_on_runout_locked(SlotInfo& slot, int slot_index);

    // Runout-episode state (see the two helpers above). All access under
    // mutex_. Tri-state latch observation: -1 = never observed (startup),
    // 0 = last observation clear, 1 = last observation tripped.
    int runout_latch_seen_ = -1;
    // Lane captured at the witnessed 0 -> 1 runout rise; -1 = no live
    // episode. -2 (bypass sentinel) is never stored: the external spool is
    // not a bay and has no lane override.
    int runout_lane_ = -1;

    /// parse_flat_runout_edges() as last published. Presence-gated: a delta
    /// omitting `runout` keeps it, an explicit null clears it, a stock frame
    /// clears it. Guarded by mutex_.
    std::optional<std::vector<int>> flat_backup_edges_;

    /// True once a frame carried the auto-refill enable bit, so
    /// AmsSystemInfo::endless_spool_enabled holds the firmware's answer rather
    /// than its constructed default. Guarded by mutex_.
    bool endless_spool_enable_reported_ = false;

    /// How long after Klipper is ready a unit printer.cfg registers may stay
    /// unreported before the bus is taken as empty. A K2 Plus booting with its
    /// CFS reports the box "disconnect" with every address "None" from about
    /// 7 s after ready until its unit answers at about 38 s.
    static constexpr std::chrono::seconds kRegisteredUnitSettle{90};

    /// What printer.cfg's saved address table says about the bus
    /// (cfs::has_registered_unit). Unknown while the query is out.
    enum class UnitRegistration { Unknown, None, Registered };
    /// None with no query to make (no client), so the empty-bus verdict
    /// follows the frames alone. Guarded by mutex_.
    UnitRegistration unit_registration_ = UnitRegistration::None;
    /// configfile's `[box] has_extrude_pos` (cfs::has_chute_extrude_pos), read
    /// with the unit registration. False until that answer lands. Guarded by
    /// mutex_.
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
    /// Why a load or unload must not start: on Jacobean's module with filament
    /// in the toolhead and no cutter position, both skip the cut and stall.
    /// Empty when nothing stands in the way. Main thread.
    [[nodiscard]] std::string uncalibrated_cutter_reason() const;
    /// The refusal a command that cuts gets while uncalibrated_cutter_reason()
    /// holds; success otherwise. Main thread.
    [[nodiscard]] AmsError refuse_uncalibrated_cut() const;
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

    /// The slot number a command names for @p bay. A bay's global index is the
    /// firmware's own slot number on every dialect; -1 for a bay in an absent
    /// unit, and on Fork for any bay not reported (no frame yet), which
    /// callers refuse rather than guess.
    /// **Caller must hold mutex_.**
    [[nodiscard]] int firmware_slot_locked(int bay) const;

    /// Fold legacy fingerprints onto the current shape and re-seed the swap
    /// tracker's baselines from the records just read. Caller holds mutex_.
    void on_lane_records_read_locked() override;

    /// Retract stale Firmware brand/material fallbacks superseded by @p record
    /// so an edit echo resolves to the record at once without waiting for the
    /// next box status frame.
    void reconcile_firmware_for_record(int slot_index,
                                       const helix::ams::Observation& record) override;

    // Per-slot last-observed RFID fingerprint (material_type + "|" +
    // color_value, using the raw pre-strip_code strings). Shared with the
    // other fingerprint backends (QIDI, Snapmaker). All access under mutex_.
    helix::ams::SlotFingerprintTracker rfid_tracker_;

    // Insert-edge bookkeeping for docs/specs/filament_slots.md §6: the last
    // presence this backend derived for each bay, and the tag evidence it
    // last read there. All access under mutex_.
    std::unordered_map<int, bool> bay_present_;
    std::unordered_map<int, helix::ams::SpoolEvidence> bay_evidence_;

    /// Each bay's tag reading, folded frame by frame from the box record so a
    /// field our own write replaced keeps the tag's value. All access under
    /// mutex_.
    std::unordered_map<int, helix::ams::TagReading> tag_readings_;

    // A stock-schema insert whose RFID probe has not answered yet. The stock
    // arrays latch the pulled spool's colour and material, so the edge frame
    // restates them and says nothing about the new spool; the probe's answer
    // is the first later frame stating something DIFFERENT from what the
    // edge captured. All access under mutex_.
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

    // Frames an insert may wait for the probe's answer before the reader is
    // taken to have none. The probe fires on the first idle poll after the
    // edge, so this only bounds the wait, it does not race it.
    static constexpr int kInsertProbeWaitFrames = 3;

    // Feeds one frame's occupancy for a bay through the insert rule. On the
    // flat schema the edge is judged at once; on the stock schema it opens a
    // pending insert judged by the probe's answering frame. Returns true when
    // the override was cleared. Caller must hold mutex_.
    bool note_insert_edge_locked(SlotInfo& slot, int slot_index);

    /// True while this slot's insert probe is parked in deferred_probes_
    /// waiting for an idle box (unit number and bay mask derived from the
    /// global slot index the same way collect_insert_probes_locked keys it).
    /// Caller must hold mutex_.
    bool insert_probe_deferred_locked(int slot_index) const;

    // Applies one classified insert verdict: a different spool drops what
    // described the old one through the Clear Spool funnel, no evidence keeps
    // everything and asks the user, the same spool keeps everything silently.
    // Returns true when the override was cleared. Caller must hold mutex_.
    bool judge_insert_locked(SlotInfo& slot, int slot_index,
                             const std::optional<helix::ams::SpoolEvidence>& before,
                             const helix::ams::SpoolEvidence& after);

    /// material_type codes THIS app wrote to a bay via
    /// push_slot_identity_to_firmware, keyed by global slot index.
    ///
    /// `material_type` is user-writable (BOX_MODIFY_TN_DATA PART=material_type,
    /// #968) and the firmware echoes our write back on every later frame,
    /// byte-identical to a real RFID read. The presence derivation treats a
    /// non-sentinel code as proof of a tag and suppresses the untagged
    /// remain_len fallback on that basis, so without this map labeling a bay
    /// flipped a seated untagged spool to EMPTY on any firmware whose `vender`
    /// stays sentinel for untagged spools — the exact population the fallback
    /// exists for (#1077).
    ///
    /// Recorded ONLY when the bay's pre-push code was a sentinel or one of
    /// ours, and dropped when an edit or a clear writes the sentinel. A bay
    /// that already reported a real code of its own is genuinely tagged, and relabeling it must
    /// not unsuppress the fallback: remain_len latches after removal, so the
    /// pulled spool would ghost as AVAILABLE forever.
    ///
    /// Session-scoped by design — it records something we observed happening,
    /// not something we can re-derive. After a restart a labeled untagged bay
    /// reads EMPTY-with-retained-identity again until the label is rewritten.
    /// All access under mutex_.
    std::unordered_map<int, std::string> pushed_material_codes_;

    /// Bays whose last frame carried no material code the parse could read.
    /// All access under mutex_.
    std::unordered_set<int> bays_without_material_;

    /// A bay's last identity write the box has not restated yet: the
    /// fingerprint it will report once it has, and when the expectation lapses
    /// (kPendingWriteTimeout after the write). check_hardware_event_clear()
    /// reads a fingerprint change while one stands as our own write coming
    /// back. All access under mutex_.
    struct UnconfirmedWrite {
        std::string uid;
        std::chrono::steady_clock::time_point deadline;
    };
    std::unordered_map<int, UnconfirmedWrite> unconfirmed_writes_;

    /// Record @p uid as @p slot_index's unconfirmed write, replacing an earlier
    /// one. Caller holds mutex_.
    void expect_box_to_restate_locked(int slot_index, std::string uid);

    /// Per-bay occupancy from the previous poll, keyed by global slot index.
    /// `vender` is the CFS's live occupancy signal (see parse_box_status), so a
    /// false -> true edge here IS a physical spool insert. Firmware does not
    /// probe RFID on insert (verified on a K2 Plus: a genuine Creality tag sat
    /// at vender "unknown" / material_type "unknown" indefinitely), so the edge
    /// is the only moment we get to ask for one.
    std::unordered_map<int, bool> bay_occupied_;

    /// Whether the bay's RFID reader has finished with the seated spool, from
    /// the same `vender` walk that tracks occupancy: "unknown" is a spool
    /// seated whose tag has not been read, a real vendor name the read having
    /// landed (it drops back to a sentinel the moment the spool is pulled).
    /// The insert rule reads it to tell a completed read that restated the
    /// latched values from a reader that said nothing at all. All access
    /// under mutex_.
    std::unordered_map<int, bool> bay_tag_resolved_;

    /// Insert probes blocked by the busy gate in handle_status
    /// (#1387): unit number -> bay bitmask, OR-merged so a bay re-inserted
    /// while still deferred keeps one entry. Entries leave the set on the
    /// first idle poll's dispatch: one deferred probe is retried exactly
    /// once, never looped. Guarded by mutex_ like bay_occupied_ beside it,
    /// and like it has no reset path.
    std::map<int, int> deferred_probes_;

    /// Collect the bays whose insert edge needs an RFID read. Called under
    /// mutex_ with the frame's parsed bays; returns unit number -> bay bitmask
    /// so the caller can dispatch one command pair per unit AFTER releasing the
    /// lock (execute_gcode must not run under mutex_).
    std::map<int, int> collect_insert_probes_locked(const std::vector<cfs::BayVender>& bays);

    // Firmware-observed material_type code vocabulary, harvested from box
    // status by handle_status and consulted by
    // push_slot_identity_to_firmware. Keys are 5-char stripped catalog ids /
    // "brand|type" / "type"; values are the FULL 6-char codes exactly as the
    // firmware reported them (brand prefix included) — those full forms are
    // the only values we ever write back. Insert-if-absent: the first code
    // observed for a key wins, so a value stays stable across frames. All
    // access under mutex_.
    std::unordered_map<std::string, std::string> observed_material_id_codes_;
    std::unordered_map<std::string, std::string> observed_material_codes_;
    std::unordered_map<std::string, std::string> observed_material_type_codes_;

    // Sub-phase synthesis: CFS sets system_info_.action=LOADING/UNLOADING once
    // at gcode dispatch and leaves it there through cut/retract/feed/purge.
    // The step indicator therefore parks on the wrong sub-step (#Task #2).
    // We synthesize CUTTING / UNLOADING / LOADING / PURGING transitions from
    // physical signals — filament-sensor edges and extruder-target rises —
    // and overwrite system_info_.action so the UI's existing step mapping
    // shows the correct phase. All access under mutex_.
    struct PhaseTracker {
        bool active = false; // true between dispatch and on_complete/on_error
        // The operation the user actually asked for, latched at dispatch.
        // system_info_.action cannot stand in for this at completion time:
        // apply_synthesized_action_locked() overwrites it with the synthesized
        // sub-phase (CUTTING / PURGING / ...) as physical signals arrive, so by
        // on_complete it no longer says LOADING or UNLOADING.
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
    /// system_info_.action was raised for a command this app did not dispatch,
    /// to the direction stored here. Under mutex_.
    std::optional<AmsAction> box_operation_borrowed_action_;
    /// Step names already logged as unknown, so each is logged once. Under mutex_.
    std::set<std::string> box_unknown_steps_logged_;

    /// The running command's temperature step lowers the nozzle to the print
    /// temperature rather than raising it (the purge ran hotter). Latched when
    /// the step turns active, cleared when the command ends. Under mutex_.
    bool box_temperature_cooling_ = false;

    /// What the status line says on the module's behalf.
    enum class BoxNotice {
        None,
        PullPrompt, ///< the command waits for the user to pull the filament out
        Stopped,    ///< a command stopped in a print: the module's own instruction
        UserStop,   ///< a change outside a print ended for the user to act
        Failed,     ///< a command failed: the module's latched fault, else the script's error
    };
    /// The notice system_info_.operation_detail holds and its text, so only that
    /// text is withdrawn. Under mutex_.
    BoxNotice box_notice_ = BoxNotice::None;
    std::string box_notice_detail_;
    /// The last failure is a script Klipper refused with a coded `!!` raise,
    /// which GcodeErrorRouter shows decoded; its ERROR settles to IDLE once
    /// AmsState has seen it. Cleared when a command starts. Under mutex_.
    bool failure_shown_by_console_ = false;
    /// The stopped command's message as last applied. Under mutex_.
    std::string box_stopped_message_;
    /// The fatal fault the module holds in boxes[i].fault, as the last flat frame
    /// listed it (parse_fatal_box_fault). Under mutex_.
    std::optional<cfs::FatalBoxFault> box_fault_;
    /// The fault box_fault_ held when the UI started an operation: the box
    /// keeps it until a command takes the path, so it raises no ERROR again
    /// until the operation dispatches or is abandoned. Under mutex_.
    std::optional<cfs::FatalBoxFault> acknowledged_box_fault_;
    /// The stopped command on show when the app dispatched its own is an earlier
    /// one's (a pause the user answers with a load): its resent frames say nothing
    /// about the new command. Cleared by a running frame, or by a stop whose
    /// elapsed restarted (Operation.stop() resets it). Under mutex_.
    bool box_stop_predates_dispatch_ = false;
    /// A change's last running frame had a step only the user can do (pull the
    /// External filament out, insert it) not yet done. The module raises its stop
    /// in the same reactor slice that activates the step, so no running frame
    /// shows it active: a change that ends while it is still ahead stopped there.
    /// Under mutex_.
    struct BoxUserStep {
        cfs::BoxStepName step;
        int target;
    };
    std::optional<BoxUserStep> box_user_step_;
    /// `!! [BOX]:` lines seen (a copy the router synthesizes counts twice; only a
    /// change matters), and the count at the last running frame. A command that fails outside a
    /// print ends on a null operation with only its error line, sent after the command ended, to
    /// tell it from a success or a stop for the user.
    mutable std::atomic<uint32_t> box_error_lines_{0};
    uint32_t box_error_lines_at_frame_ = 0;

    /// Takes the `operation` value of a box frame: parses it, publishes the step
    /// list and index, and borrows the busy action for a command the app did not
    /// start. Main thread; takes mutex_.
    void apply_box_operation(const nlohmann::json& operation);
    /// Forgets the module's operation, as when the box speaks the stock schema.
    /// Caller holds mutex_.
    void drop_box_operation_locked();
    /// The step the bar marks current: the active one, else the leading heat step
    /// of a command that has begun none. An unload, a swap and an External change
    /// turn the heater on, home, then activate heat; a primed resume moves to the
    /// wastebin before it heats. -1 for none. Caller holds mutex_.
    [[nodiscard]] int box_shown_step_locked() const;
    /// Puts @p text on the status line as @p kind. Caller holds mutex_.
    void set_box_notice_locked(BoxNotice kind, std::string text);
    /// Withdraws the notice when it is @p kind. Caller holds mutex_.
    void clear_box_notice_locked(BoxNotice kind);
    /// Ends the app's own command or a borrowed one that stopped on box_user_step_.
    /// A pull outside a print is the External -> bay change that wants a second
    /// tap: the status line and a toast say so. Caller holds mutex_.
    void settle_box_user_stop_locked();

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
    // The fault's text as raised, so a language switch re-words only that text
    // (refresh_translated_texts()).
    std::string phase_fault_detail_;
    /// A phase-verification ERROR is CFS's own judgement, so it may be cleared.
    [[nodiscard]] bool fault_is_own_locked() const override {
        return phase_fault_ != PhaseVerdict::Ok;
    }
    /// clear_fault() retired the ERROR, so the verdict behind it goes too.
    void on_fault_cleared_locked() override;
    /// Drop a phase-verification fault the toolhead switch shows is fixed.
    /// **Caller must hold mutex_.**
    void retire_resolved_phase_fault_locked(bool filament_detected);
    int last_extruder_target_deci_ = 0;
    int last_extruder_temp_deci_ = 0;
    bool last_filament_detected_ = false;
    // False until the toolhead filament switch has published a real boolean.
    // Klipper reports `filament_detected` as null until the sensor takes its
    // first reading, and a printer without the sensor never publishes one at
    // all — in both cases last_filament_detected_ is a default, not an
    // observation, and phase verification must not draw conclusions from it.
    bool filament_sensor_seen_ = false;

    // Track box.filament_useup transitions. Read-only firmware flag (no BOX_*
    // setter). Decoded from a live runout->reload cycle on the K2 Plus
    // (2026-06-18): it is a runout / path-empty signal — 1 when no filament is
    // established at the box gate (pre-load and runout), 0 when loaded and
    // feeding. Coincides with the runout pause, clears on reload. Logged at
    // debug; not yet surfaced to the UI.
    int last_filament_useup_ = -1;

    // The box reported a fault the firmware may still hold latched: a
    // filament_useup rising edge (the same report that records the error) or a
    // key8xx `!!` line. Cleared by the job-end BOX_ERROR_CLEAR. Atomic and
    // mutable: the const classify_error() sets it (see the note there).
    mutable std::atomic<bool> box_fault_reported_{false};
    // Bays box.py has said run out while printing on from the tube, already
    // warned about (-1: a line that named no bay). One warning per runout: a
    // bay re-arms when box.py loads it again or ends the runout with the bay
    // still feeding, every bay when the job ends.
    // Main thread only, like classify_error() and the lifecycle observer.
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

    // Capture op-start state (filament + extruder target). Sets phase_tracker_.active.
    // Caller must hold mutex_.
    void begin_phase_tracking();

    // Reset phase tracker on op completion. Caller must hold mutex_.
    void end_phase_tracking();

    // Body of dispatch_action_script's failure callbacks: log, stop phase
    // tracking and settle the action. Klipper's refusal of the script is a
    // failed operation (ERROR, with the module's fault or the error as its
    // text); a lost connection or a failure before the script was sent says
    // nothing of the outcome (IDLE, marked stopped). Takes mutex_ itself.
    void abort_action_state(const MoonrakerError& err, bool script_sent = true);

    // Best-effort restore of the fan and gcode state the script's envelope
    // saved, for a script that may have raised before its own restore lines.
    void unwind_action_script();

    // Body of dispatch_action_script's success callback: verify the operation
    // achieved what it was asked to, then settle to IDLE (or ERROR when it did
    // not). Takes mutex_ itself. Named rather than inline so tests drive the
    // real completion path instead of a copy of it.
    void finish_action();
    // finish_action()'s verify-then-settle step, run with mutex_ held.
    void settle_finished_action_locked();

    // Drive phase machine on signal changes. Caller must hold mutex_.
    void on_filament_transition_locked(bool new_detected);
    void on_extruder_temp_change_locked(int new_temp_deci, int new_target_deci);

    // Recompute system_info_.action from phase_tracker_ state.
    // Caller must hold mutex_.
    void apply_synthesized_action_locked();
};

} // namespace helix::printer

#endif // HELIX_HAS_CFS
