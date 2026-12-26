// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#if HELIX_HAS_QIDI

#include "ams_dryer.h"
#include "ams_subscription_backend.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"
#include "qidi_status_parse.h"

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace helix {

/// AMS backend stub for the QIDI Box filament changer.
///
/// The QIDI Box is a 4-slot hub-style filament changer (chainable up to 16
/// slots across 4 boxes) sold by QIDI for the PLUS4, Q2, and MAX4 printers.
/// It is NOT supported on Q1 Pro or X-Max 3 — those use a different hub board.
///
/// Architecturally it is closest to the FlashForge AD5X IFS or Bambu AMS
/// (converging hub), NOT a lane-selector MMU. RFID MIFARE Classic tags carry
/// per-spool metadata and the unit has active filament drying. USB-serial
/// connection with udev rule `QIDI_BOX_V1`.
///
/// === Current status: STUB ===
///
/// No protocol work has been done yet — no live hardware is available to
/// validate against. This class registers AmsType::QIDI_BOX and provides
/// empty/no-op implementations for every AmsBackend virtual method so the
/// factory can return a non-null backend and the rest of HelixScreen can
/// treat QIDI Box as "detected but uninitialised" without crashing.
///
/// === Protocol reference (when hardware arrives) ===
///
/// The stock QIDI firmware drives the box through Klipper gcode macros
/// (BOX_CHANGE_FILAMENT, _BOX_START, _BOX_*) plus printer-object polling
/// and save_variables. There are no dedicated Moonraker endpoints.
///
/// The qidi-community Plus4-Wiki ships a "customisable_qidibox_firmware"
/// project with Python replacements for QIDI's obfuscated .so modules —
/// that is the best starting point for reverse-engineering the actual
/// command set when this stub graduates to a real backend:
///
///   https://github.com/qidi-community/Plus4-Wiki
///
/// Until then: every operation logs a "not yet implemented" warning and
/// returns a sensible no-op / NOT_SUPPORTED error.
class AmsBackendQidi : public AmsSubscriptionBackend, public helix::IDryer {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(this);
        }
        return AmsSubscriptionBackend::capability(tag);
    }

    AmsBackendQidi(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendQidi() override;

    /// The status objects the QIDI Box backend pushes (drying state, slot/box state).
    /// Empty unless @p hw detected a QIDI Box.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    /// Single-box default. Chainable up to 16 slots (4 boxes × 4 slots) on
    /// supported hardware, but the stub only advertises a single box.
    static constexpr int kNumSlots = 4;

    // AmsBackend interface
    [[nodiscard]] AmsType get_type() const override {
        return AmsType::QIDI_BOX;
    }
    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // The Box publishes a per-slot state word (save_variables slot<N>, where 2
        // means loaded), which is its own statement about that slot and needs no
        // active-slot pointer to interpret. The aggregate pair by contrast is
        // written only from last_load_slot, so on a Box that never writes that
        // variable nothing would ever read as loaded despite slot<N>: 2 on the
        // wire. parse_save_variables() reconciles the two at the end of every pass
        // so the stamp cannot fall behind the aggregate either
        // (prestonbrown/helixscreen#1199).
        t.has_per_slot_loaded_authority = true;
        // The box exposes a PTC dryer heater (heater_generic heater_box<N>) plus an
        // aht20_f humidity/temperature chip, so the per-unit environment indicator
        // (temp/humidity + drying controls) must be reachable. Without this override
        // the indicator widget is hard-hidden in ams_detail_pre_show_env_indicator().
        t.has_environment_sensors = true;
        // load_filament() drives the stock EXTRUDER_LOAD primitive directly and
        // manages hotend temperature itself (heat → load → clear → cool), so the UI
        // must not run its own preheat for QIDI loads.
        t.supports_auto_heat_on_load = true;
        // Unload is M603, the stock unload that heats before it retracts; the
        // EXTRUDER_UNLOAD fallback heats to the slot's temperature first
        // (do_unload_filament()).
        t.supports_auto_heat_on_unload = true;
        // reset() has no command to send on a QIDI Box.
        t.supports_reset = false;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    [[nodiscard]] AmsSystemInfo get_system_info() const override;

    // QIDI Box reassigns a logical tool to a physical slot by rewriting the
    // save_variables entry (value_t<N>="slot<M>") that the stock T<N> macros
    // read at load time — applied via set_tool_mapping(). Same shape as CFS, so
    // it joins the unified Native remap path (the single FilamentMappingOverlay +
    // print-start set_tool_mapping apply); without this it inherits the base
    // None default and the unified apply_remap would no-op for QIDI.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::Native;
    }

    /// The QIDI box owns its own tool->slot table, same shape as CFS.
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }

    /// The lane eject distance and speed FORCE_MOVE uses, as two sliders.
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;

  protected:
    /// Stores an eject slider's value; nothing is sent until the next eject.
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;
    // The Box's slots are painted SlotInfo state that persists between
    // save_variables polls, not re-read from firmware each pass, so a lane
    // written from outside the parse (a person's edit) names the slot here and
    // repaint_slot_from_lane() reaches it before the next poll arrives.
    SlotInfo* cached_slot_locked(int slot_index) override;

    // The parse restates the tag-painted fields (material, colour, brand) from
    // the save_variables tables every poll, but spool name, catalogue pick,
    // product line and vendor id exist only in the lane's records - nothing on
    // this Box ever restates them, so a repaint must drop them from the struct
    // or the record a rebind or a drop replaced keeps showing.
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;

    // Operations. Gated by AmsSubscriptionBackend's NVI wrapper.
    // select_slot_moves_toolhead() stays false: do_select_slot() is
    // not_supported here — load_filament is the only path.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;

    /// QIDI's filament ops do not consult running_ or system_info_.action; only
    /// the print-active check applies, which is the narrower gate.
    /// The box DOES report AmsAction::LOADING (parse_variables sets it from
    /// `is_tool_change`), so this is not a no-op: widening it to Standard would
    /// newly refuse a load while the box calls itself busy. That is a behaviour
    /// change on hardware nobody here owns, so it stays a deliberate narrowing
    /// rather than an accident preserved by silence.
    [[nodiscard]] FilamentOpGate filament_op_gate() const override {
        return FilamentOpGate::PrintActiveOnly;
    }

  public:
    AmsError recover() override;
    AmsError reset() override;
    /// reset() and recover() always refuse on a QIDI Box.
    [[nodiscard]] bool reset_available() const override {
        return false;
    }
    [[nodiscard]] bool recover_available() const override {
        return false;
    }

  protected:
    AmsError do_cancel() override;

  public:
    /// cancel() has nothing to send on a QIDI Box, so no Abort is offered.
    [[nodiscard]] bool can_cancel_operation() const override {
        return false;
    }

    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// QIDI's slot label (`2C`) in a fault message.
    [[nodiscard]] int lane_named_in(const std::string& text) const override;

    /// A Box fault QIDI's TRY_MOVE_AGAIN can retry, while save_variables
    /// retry_step still names it: worded by its code, with Retry offered.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    // Per-lane eject for non-loaded lanes. Q2/Plus 4: FORCE_MOVE on the box_stepper
    // (#1041), gated on [force_move] enable_force_move. Max 4: MULTI_COLOR_BOX_UNLOAD
    // via the multi_color_controller dialect, no [force_move] needed (#1083).
    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        // Max 4 (multi_color_controller) ejects via MULTI_COLOR_BOX_UNLOAD, which
        // needs no [force_move]; the Q2/Plus 4 box_stepper FORCE_MOVE path does. #1083
        return box_uses_multi_color_ || fw_force_move_enabled_;
    }
    [[nodiscard]] std::string eject_unavailable_reason(int slot_index) const override;

    AmsError apply_user_edit(int slot_index, const SlotInfo& info) override;

    /// The Box's saved RFID ids, resolved, kept while our own write-back holds
    /// the saved ids (helix::ams::fold_tag_frame).
    [[nodiscard]] std::optional<helix::ams::TagReading> tag_reading(int slot_index) const override;
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;
    void clear_slot_override(int slot_index) override;

    // Dryer / box-heater control (issue #1019)
    [[nodiscard]] DryerInfo get_dryer_info(int unit = 0) const override;
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1, int unit = 0) override;
    AmsError stop_drying(int unit = 0) override;
    /// Retargets and re-times a cycle that HELIX_BOX_DRY runs; the box_extras timer
    /// cannot be changed while it runs.
    AmsError update_drying(float temp_c = -1, int duration_min = -1, int fan_pct = -1,
                           int unit = 0) override;

  protected:
    void on_started() override;
    void on_lane_records_read_locked() override;
    /// The Box holds a slot's material and colour as save_variables rows, so a
    /// record's copies never fill a field the Box states as unset (row 0).
    void drop_firmware_held_fields(helix::ams::Observation& record) const override;
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS QIDI Box]";
    }

  private:
    friend class QidiBoxTestAccess;

    /// Apply a save_variables snapshot onto system_info_ / per-slot state.
    /// Input is the inner `variables` object (already unwrapped from the
    /// `save_variables.variables` envelope).
    void parse_save_variables(const nlohmann::json& variables);

    /// Re-derive system_info_.tool_to_slot_map from the per-slot mapped_tool
    /// values, and write the normalised result back onto the slots.
    ///
    /// The Box states its mapping one way only — save_variables value_t<N>
    /// names the slot tool N prints from — so the read-path naturally writes
    /// only SlotInfo::mapped_tool. AmsSystemInfo carries the forward map as
    /// well, and consumers split across the two: the AMS panel badges a lane
    /// from mapped_tool, while the filament panel resolves which lane the
    /// Load/Unload buttons act on through tool_to_slot_map. Publishing one
    /// without the other gated the buttons on the wrong lane after a remap.
    ///
    /// Both directions are produced by a single SlotRegistry pass rather than
    /// by two hand-written writers, so they cannot drift.
    ///
    /// Caller must hold mutex_.
    void rebuild_tool_map_locked();

    /// Scan notification for `heater_generic heater_box<N>` and
    /// `aht20_f heater_box<N>` entries; update unit environment with the
    /// max temperature and max humidity observed across all boxes.
    void apply_heater_status(const nlohmann::json& notification);

    /// Refine dryer_info_.max_temp_c from the Klipper configfile settings
    /// object (`printer.configfile.settings`). Handles two section spellings:
    ///   "heater_generic heater_box<N>" → key `max_temp`
    ///   "box_config box<N>"            → key `target_max_temp_heater_generic`
    void apply_config_settings(const nlohmann::json& settings);

    /// Parse `box_extras` object from a status notification, extracting
    /// `box_drying_state.box<N>.{dry_state, end_time}` to update the
    /// drying countdown in dryer_info_.
    void apply_box_extras(const nlohmann::json& box_extras);

    /// Read the end_<box> variables of HELIX_BOX_DRY, which outlive a HelixScreen
    /// restart. Ignored where box_extras times the cycle.
    void apply_box_dry_macro(const nlohmann::json& variables);

    /// Turn off box heat still on kOverrunGraceS past the end of a HELIX_BOX_DRY cycle,
    /// in case the printer's own off timer did not. Heat with no known end, and heat the
    /// box_extras timer owns, are left alone. Timed on the steady clock: END is another
    /// client's wall time, and this one's can step.
    void end_overrun_heat();

    /// Record @p unit's cycle end (epoch s, 0 = none). A new end also times the backup
    /// off in end_overrun_heat(): what is left of it, or the longest cycle there is when
    /// it already reads as past.
    void set_dry_end_locked(size_t unit, std::time_t end);

    /// Unwrap a printer.objects.query response (`result.status.{...}`)
    /// and feed the inner object through handle_status so the
    /// bootstrap fetch reuses every parser already exercised by the
    /// notification path.
    void apply_query_response(const nlohmann::json& response);

    /// Build the stock unload g-code for the box, chosen by firmware capability.
    /// M603 is the verified stock unload (Q2 1.1.1); if a firmware revision drops
    /// it, fall back to the box_stepper EXTRUDER_UNLOAD primitive that UNLOAD_T<n>
    /// wraps. slot_index >= 0 targets a specific lane; -1 unloads whatever is in
    /// the extruder.
    [[nodiscard]] std::string build_unload_gcode(int slot_index, int temp) const;

    /// Send @p script, which heats the nozzle and cools it on its last line. Klipper
    /// drops the rest of a script that raises, so the nozzle is then turned off from
    /// here, unless a print holds it. @p home homes first where needed.
    AmsError send_nozzle_script(const std::string& script, bool home);

    /// Detect firmware-version-dependent capabilities from the macro set and log
    /// a fingerprint. The 1.1.x -> 01.01.02 QIDI refactor changes the macro
    /// surface (e.g. T0-T3 absent on Q2 1.1.1), so we branch on capability rather
    /// than a version string. Called from on_started() once the macro cache is up.
    void detect_firmware_capabilities();

    // Firmware-capability flags (see detect_firmware_capabilities()). Optimistic
    // defaults match verified Q2 1.1.1 stock firmware so tests and a discovery
    // race never downgrade off the known-good path.
    bool fw_has_m603_ = true;            ///< M603 stock unload macro present
    bool fw_has_clear_nozzle_ = true;    ///< CLEAR_NOZZLE post-load wipe macro present
    bool fw_force_move_enabled_ = false; ///< [force_move] enable_force_move -> lane eject
    /// [multi_color_controller] config section present -> Max 4 box dialect: eject/
    /// unload go through MULTI_COLOR_* commands, not the box_stepper FORCE_MOVE that
    /// the Max 4 rejects with "Invalid pin value". Set in apply_config_settings. #1083
    bool box_uses_multi_color_ = false;

    /// Raw RFID indices read from save_variables. Per-slot side-table so we
    /// don't pollute SlotInfo with backend-specific fields. Resolution to
    /// material/color/brand happens via the officiall_filas_list.cfg lookup
    /// (separate cycle). 0 = unknown.
    ///
    /// Box firmware 02.03.01.21 and later also saves a string product id
    /// (`filament_slot<N> = 'QFA90'`) and a colour list
    /// (`color_slot<N> = ['228332']`). Those land in filament_code and
    /// color_rgb with the matching row id at 0, and the tables cannot resolve
    /// a product id: multi_color_controller's slot info does.
    struct QidiSlotRfid {
        int filament_id = 0;                    ///< 1-99, index into officiall_filas_list.cfg
        int color_id = 0;                       ///< 1-24, palette index
        int vendor_id = 0;                      ///< Always 1 in the wild so far
        std::string filament_code;              ///< String product id, in place of filament_id
        std::optional<std::uint32_t> color_rgb; ///< Colour list's RGB, in place of color_id

        /// The fields as fingerprint components: the row id, or the string
        /// form when the Box saved one ("QFA90", "#228332").
        [[nodiscard]] std::string filament_token() const;
        [[nodiscard]] std::string color_token() const;
    };
    std::vector<QidiSlotRfid> slot_rfid_;

    /// What multi_color_controller publishes for a slot, already resolved by
    /// the firmware: `box.box<B>_filament_info_<I>_*`. The source for a slot
    /// whose save_variables hold a string product id. Indexed by global slot.
    struct ControllerSlotInfo {
        std::string filament_id; ///< The product id this info describes
        std::string filament_type;
        std::string vendor;
        int min_temp = 0;
        int max_temp = 0;
        bool operator==(const ControllerSlotInfo& o) const {
            return filament_id == o.filament_id && filament_type == o.filament_type &&
                   vendor == o.vendor && min_temp == o.min_temp && max_temp == o.max_temp;
        }
        bool operator!=(const ControllerSlotInfo& o) const {
            return !(*this == o);
        }
    };
    std::vector<ControllerSlotInfo> controller_slots_;

    /// Product id -> material, from every controller slot that has stated
    /// both. Product ids are global, so a fingerprint naming one decodes to
    /// its material wherever it was seen.
    std::map<std::string, std::string> product_types_;

    /// Every filament/color/vendor_slot key save_variables has stated, merged.
    /// Replayed through parse_save_variables() when controller info changes
    /// on its own, so a string id resolves without waiting for the next save.
    nlohmann::json identity_vars_ = nlohmann::json::object();

    /// save_variables retry_step: the step QIDI's TRY_MOVE_AGAIN re-runs
    /// (`QDE_004_006_3`), "" when none. Persisted by the firmware and cleared
    /// only by TRY_MOVE_AGAIN, so it can stand stale across restarts.
    std::string retry_step_;

    /// Fold a multi_color_controller status (deltas included) into
    /// controller_slots_. True when a slot's info changed. Caller holds mutex_.
    bool apply_controller_status_locked(const nlohmann::json& controller);

    /// Each slot's tag reading, folded frame by frame from the resolved ids so
    /// a field our own write replaced keeps the tag's value. Under mutex_.
    std::unordered_map<int, helix::ams::TagReading> tag_readings_;

    // Dryer state for the box PTC heater (issue #1019).
    std::vector<DryerInfo> dryer_info_;      ///< Per-unit (per-box) dryer state, index = unit
    std::vector<std::time_t> dry_end_epoch_; ///< Per-unit drying end time (epoch s), 0 = none
    /// Per-unit time end_overrun_heat() turns the heat off, empty = never
    std::vector<std::optional<std::chrono::steady_clock::time_point>> dry_off_at_;
    /// Drying starts sent per unit, so a stop's answer never clears a cycle started since.
    std::unordered_map<int, unsigned> dry_starts_;
    bool drying_timer_supported_ = false; ///< box_extras drying timer seen -> use ENABLE_BOX_DRY
    std::function<std::time_t()> now_fn_ = [] { return std::time(nullptr); };
    std::function<std::chrono::steady_clock::time_point()> steady_now_fn_ =
        std::chrono::steady_clock::now;

  public:
    using FilaProfile = helix::qidi::FilaProfile;

  private:
    /// Replace fila_profiles_, color_palette_ and vendor_names_ with what an
    /// officiall_filas_list.cfg payload states (qidi::parse_filas_list).
    void apply_filas_list(const std::string& content);

    /// fila_id (1-99) → temperature profile, populated by apply_filas_list().
    std::map<int, FilaProfile> fila_profiles_;
    /// colordict id (1-24) → packed 0xRRGGBB, populated by apply_filas_list().
    std::map<int, std::uint32_t> color_palette_;
    /// vendor_list id → vendor name, populated by apply_filas_list().
    std::map<int, std::string> vendor_names_;

    // Reverse lookups for apply_user_edit() (pure, no member access)
    //
    // Map a SlotInfo back onto the three stock RFID indices written to
    // save_variables. Static + parameterised by the parsed maps so they
    // unit-test without a live backend (exposed via QidiBoxTestAccess).

    /// Best-effort fila id from a SlotInfo's material/name. Exact
    /// case-insensitive `name` match wins; else first profile whose `type`
    /// case-insensitively equals `material`. Returns 0 when nothing matches.
    static int resolve_fila_id(const std::map<int, FilaProfile>& profiles,
                               const std::string& material, const std::string& name);

    /// Nearest palette entry to `rgb` by squared RGB distance. Returns 0 when
    /// the palette is empty.
    static int resolve_color_id(const std::map<int, std::uint32_t>& palette, std::uint32_t rgb);

    /// Vendor id from a case-insensitive name match against `vendors`. Falls
    /// back to the id whose name is "Generic" (case-insensitive) if present,
    /// else 0.
    static int resolve_vendor_id(const std::map<int, std::string>& vendors,
                                 const std::string& brand);

    /// Fold a persisted fingerprint from a build whose composite counted the
    /// vendor id onto the current shape, which counts evidence only. Values
    /// already current, empty, or not ours pass through unchanged.
    static std::string normalize_legacy_fingerprint(const std::string& stored);

    /// Observe one slot's tag fingerprint and clear a standing user edit when
    /// the ids a change carried decode to a different spool than the ones they
    /// replaced, for a reason other than our own identity push. *verdict (when
    /// given) receives the insert rule's classification of the change; it is
    /// left untouched unless the fingerprint actually changed, so a caller
    /// holding a NoEvidence default keeps it. Caller must hold mutex_.
    /// Returns whether the change cleared an override.
    bool check_hardware_event_clear(SlotInfo& slot, int slot_index, const std::string& observed_uid,
                                    helix::ams::InsertVerdict* verdict = nullptr);

    /// Decode a "fila|color" fingerprint back through the Box's tables into
    /// the evidence those ids state about the spool: the fila row's material
    /// and the palette row's colour. No tag UID exists on this Box, so the
    /// ids themselves are the read and a non-empty fingerprint is a finished
    /// one. Caller must hold mutex_.
    [[nodiscard]] helix::ams::SpoolEvidence
    fingerprint_evidence_locked(const std::string& fingerprint) const;

    /// Keeps nothing, so the slot reads as no identity the moment the clear
    /// lands; the parse restates whatever the Box still reports. Its own "no
    /// color" is 0.
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.material = false, .color = false, .temperatures = false, .unset_color = 0};
    }

    // Per-slot last-observed tag fingerprint (the composite of the filament
    // and colour save_variable ids). Shared with the other fingerprint
    // backends (CFS, Snapmaker). All access under mutex_.
    helix::ams::SlotFingerprintTracker rfid_tracker_;
};

} // namespace helix

#endif // HELIX_HAS_QIDI
