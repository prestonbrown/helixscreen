// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#if HELIX_HAS_QIDI

#include "ams_engine_backend.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"
#include "qidi_status_parse.h"

#include <chrono>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/// The QIDI Box: a hub of four slots with a heated, dryable chamber, up to four boxes chained
/// on one extruder (Plus 4, Q2, Max 4).
///
/// Its state is Klipper's save_variables, where a slot's filament, color and vendor are row
/// numbers of officiall_filas_list.cfg, or a product id that multi_color_controller resolves.
/// Protocol, dialects and dryer: docs/devel/FILAMENT_BACKEND_QIDI_BOX.md.
class AmsBackendQidi : public AmsEngineBackend {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(&dryer_);
        }
        return AmsEngineBackend::capability(tag);
    }

    AmsBackendQidi(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    /// The status objects the QIDI Box backend pushes (drying state, slot/box state).
    /// Empty unless @p hw detected a QIDI Box.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    /// One box, until save_variables states a box_count.
    static constexpr int kNumSlots = 4;

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::QIDI_BOX;
    }
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // slot<N> is the Box's own word on each slot (2 = loaded). parse_save_variables()
        // reconciles it with last_load_slot (#1199).
        t.has_per_slot_loaded_authority = true;
        t.has_environment_sensors = true;
        // Every load and unload heats the nozzle itself.
        t.supports_auto_heat_on_load = true;
        t.supports_auto_heat_on_unload = true;
        t.supports_reset = false;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        return kTraits;
    }

    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    // The Box reports no position along the path.
    [[nodiscard]] PathSegment get_filament_segment() const override {
        return PathSegment::NONE;
    }
    [[nodiscard]] PathSegment get_slot_filament_segment(int /*slot_index*/) const override {
        return PathSegment::NONE;
    }
    [[nodiscard]] PathSegment infer_error_segment() const override {
        return PathSegment::NONE;
    }

    /// A tool prints from the slot save_variables value_t<N> names, which the stock T<N> macros
    /// read at load time.
    [[nodiscard]] RemapStrategy get_remap_strategy() const override {
        return RemapStrategy::Native;
    }
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    AmsError set_tool_mapping_impl(int tool_number, int slot_index) override;

    /// The lane eject distance and speed, as two sliders.
    [[nodiscard]] std::vector<helix::printer::DeviceSection> get_device_sections() const override;
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;

    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// QIDI's slot label (`2C`) in a fault message.
    [[nodiscard]] int lane_named_in(const std::string& text) const override;

    /// A Box fault QIDI's TRY_MOVE_AGAIN can retry, while save_variables
    /// retry_step still names it: worded by its code, with Retry offered.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// Pushes a parked lane's filament out of the box side.
    AmsError eject_lane(int slot_index) override;
    [[nodiscard]] bool supports_lane_eject() const override {
        return box_uses_multi_color_ || fw_force_move_enabled_;
    }
    [[nodiscard]] std::string eject_unavailable_reason(int slot_index) const override;

  protected:
    /// Stores an eject slider's value; nothing is sent until the next eject.
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

    /// Only a print and our own running job refuse an operation, never the Box's own busy
    /// state: is_tool_change sits in a saved variable, and one left at 1 by a crash would
    /// refuse every load from then on.
    [[nodiscard]] bool filament_ops_need_idle() const override {
        return false;
    }
    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;

    /// The Box holds a material and a color only as rows of its own tables, so an edit is
    /// stored as the row's type and the nearest palette color.
    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;

    /// On while box_extras counts down, or, on firmware without its timer, while the heater
    /// has a target.
    [[nodiscard]] std::optional<DryerInfo> dryer_locked(int unit) const override;
    [[nodiscard]] AmsError dryer_start_gcode_locked(const DryingRequest& request,
                                                    std::string& gcode) const override;
    [[nodiscard]] AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const override;
    void on_dryer_settled_locked(int unit, const std::optional<DryingRequest>& start) override;

    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;

    void on_started() override;
    void on_lane_records_read_locked() override;
    /// A record's material and color never fill a field the Box states as unset (row 0).
    void drop_firmware_held_fields(helix::ams::Observation& record) const override;
    /// The Box writes no lane_data, so the slots nobody edited are published for it.
    [[nodiscard]] bool publishes_firmware_copies() const override {
        return true;
    }
    [[nodiscard]] std::optional<helix::ams::Observation>
    firmware_identity_locked(int slot_index) const override;
    /// Four slots stand until save_variables states a box_count, so none is the Box's own 0.
    [[nodiscard]] bool firmware_states_no_slots_locked() const override {
        return system_info_.total_slots == 0;
    }
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS QIDI Box]";
    }

  private:
    friend class QidiBoxTestAccess;

    // Status

    /// @p variables is what save_variables.variables holds.
    void parse_save_variables(const nlohmann::json& variables);
    /// slot<N>, last_load_slot and is_tool_change.
    void apply_slot_states_locked(const qidi::SaveVariables& parsed);
    /// The filament, color and vendor ids: what the lane reads from the Box, and the check for
    /// another spool.
    void apply_slot_identity_locked(int slot_index, SlotInfo& slot,
                                    const qidi::SaveVariables& parsed);
    /// Rebuild tool_to_slot_map from the slots' mapped_tool. A tool two slots claim stays with
    /// one of them.
    void rebuild_tool_map_locked();
    void apply_heater_status(const nlohmann::json& notification);
    void apply_config_settings(const nlohmann::json& settings);
    void apply_box_extras(const nlohmann::json& box_extras);
    /// The end_<box> variables of HELIX_BOX_DRY. They outlive a HelixScreen restart.
    void apply_box_dry_macro(const nlohmann::json& variables);
    /// The answer to a printer.objects.query, as a status frame.
    void apply_query_response(const nlohmann::json& response);
    void apply_filas_list(const std::string& content);

    // Commands

    /// Reads from the macros which stock commands this firmware has.
    void detect_firmware_capabilities();
    [[nodiscard]] AmsError plan_load_locked(int slot_index, JobPlan& plan) const;
    [[nodiscard]] AmsError plan_unload_locked(int slot_index, JobPlan& plan) const;
    [[nodiscard]] std::string build_unload_gcode(int slot_index, int temp) const;

    // A race with discovery leaves these as stock Q2 1.1.1 has them.
    bool fw_has_m603_ = true;         ///< the stock unload
    bool fw_has_clear_nozzle_ = true; ///< the wipe after a load
    bool fw_force_move_enabled_ = false;
    /// The Max 4's dialect: multi_color_controller runs every filament move, and rejects
    /// FORCE_MOVE on a box_stepper with "Invalid pin value" (#1083).
    bool box_uses_multi_color_ = false;

    /// save_variables retry_step: the step QIDI's TRY_MOVE_AGAIN re-runs (`QDE_004_006_3`), ""
    /// when none. Only TRY_MOVE_AGAIN clears it, so it can stand stale across restarts.
    std::string retry_step_;

    // What is in a slot

    /// A slot's ids as save_variables holds them: row numbers, 0 for none, or since box
    /// firmware 02.03.01.21 a product id (`'QFA90'`) and a color list (`['228332']`).
    struct SlotIds {
        int filament_id = 0;
        int color_id = 0;
        int vendor_id = 0;
        std::string filament_code;              ///< in place of filament_id
        std::optional<std::uint32_t> color_rgb; ///< in place of color_id
        std::string explained;                  ///< filament_token() last resolved to a material

        [[nodiscard]] std::string filament_token() const;
        [[nodiscard]] std::string color_token() const;
        /// "filament|color", empty when neither is set. The Box names no tag UID, so this
        /// stands in for one. The vendor row is no part of it: it says nothing of the spool.
        [[nodiscard]] std::string fingerprint() const;
    };
    std::vector<SlotIds> slot_ids_;

    /// What multi_color_controller resolved for a slot.
    struct ControllerSlotInfo {
        std::string filament_id; ///< the product id this describes
        std::string filament_type;
        std::string vendor;
        int min_temp = 0;
        int max_temp = 0;
    };
    std::vector<ControllerSlotInfo> controller_slots_; ///< by global slot
    /// True when a slot's info changed.
    bool apply_controller_status_locked(const nlohmann::json& controller);
    /// The controller's word on the product id @p slot_index holds, null without one.
    [[nodiscard]] const ControllerSlotInfo* controller_info_locked(int slot_index) const;

    /// Product id to material, from every slot the controller has described.
    std::map<std::string, std::string> product_types_;
    /// Every identity key save_variables has stated. Parsed again when only the controller's
    /// info changes.
    nlohmann::json identity_vars_ = nlohmann::json::object();

    // officiall_filas_list.cfg, by row
    using FilaProfile = helix::qidi::FilaProfile;
    std::map<int, FilaProfile> fila_profiles_;
    std::map<int, std::uint32_t> color_palette_;
    std::map<int, std::string> vendor_names_;

    /// The row named @p name, else the first of type @p material, else 0.
    static int resolve_fila_id(const std::map<int, FilaProfile>& profiles,
                               const std::string& material, const std::string& name);
    /// The nearest palette row, 0 without a palette.
    static int resolve_color_id(const std::map<int, std::uint32_t>& palette, std::uint32_t rgb);
    /// The row named @p brand, else "Generic"'s, else 0.
    static int resolve_vendor_id(const std::map<int, std::string>& vendors,
                                 const std::string& brand);

    /// A saved "filament|color|vendor" fingerprint as "filament|color". Any other value comes
    /// back as it is.
    static std::string normalize_legacy_fingerprint(const std::string& stored);
    /// Judge a slot whose ids changed: another spool clears its record. SameSpool when the
    /// change is our own edit's, NoEvidence when nothing changed.
    helix::ams::InsertVerdict check_hardware_event_clear(SlotInfo& slot, int slot_index);
    /// What the ids in @p fingerprint say of the spool, through the Box's tables.
    [[nodiscard]] helix::ams::SpoolEvidence
    fingerprint_evidence_locked(const std::string& fingerprint) const;
    /// Nothing: the next frame restates what the Box still holds, where 0 is "no color".
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.material = false, .color = false, .temperatures = false, .unset_color = 0};
    }
    helix::ams::SlotFingerprintTracker rfid_tracker_;

    // Dryer

    struct BoxDryer {
        DryerInfo info;
        std::time_t end = 0; ///< epoch s, 0 = none known
        /// When end_overrun_heat() turns the heat off, empty = never.
        std::optional<std::chrono::steady_clock::time_point> off_at;
    };
    std::vector<BoxDryer> dryers_;        ///< by box
    bool drying_timer_supported_ = false; ///< box_extras times the cycle (ENABLE_BOX_DRY)

    /// A new end also times the backup in end_overrun_heat(): what is left of the cycle, or the
    /// longest one there is when the end already reads as past.
    void set_dry_end_locked(BoxDryer& box, std::time_t end);
    /// Turns off box heat still on a minute past the end of a HELIX_BOX_DRY cycle, in case the
    /// printer's own timer did not. Heat with no known end is left alone. On the steady clock:
    /// the end is wall time, which can step.
    void end_overrun_heat();

    EngineDryer dryer_{*this};
    std::function<std::time_t()> now_fn_ = [] { return std::time(nullptr); };
    std::function<std::chrono::steady_clock::time_point()> steady_now_fn_ =
        std::chrono::steady_clock::now;
};

} // namespace helix

#endif // HELIX_HAS_QIDI
