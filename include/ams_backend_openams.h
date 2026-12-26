// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_engine_backend.h"
#include "openams_status_parse.h"

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace helix {

class OpenAmsTestAccess;

/// klipper_openams, read through the versioned `oams_manager` status contract
/// (include/openams_api.h). Nothing here reads AFC objects or sends AFC
/// commands: a printer with an `AFC` object stays with the AFC backend.
///
/// Every unit's slots are flattened into HelixScreen's global slot indices. Every
/// action goes through the command the manager advertises for it; one that is not
/// advertised is refused on its own while the rest keep working. Commands,
/// status and the openams_spoolman component: docs/devel/FILAMENT_BACKEND_OPENAMS.md.
class AmsBackendOpenAms : public AmsEngineBackend {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(&dryer_);
        }
        return AmsEngineBackend::capability(tag);
    }

    AmsBackendOpenAms(IMoonrakerAPI* api, helix::IMoonrakerClient* client);
    ~AmsBackendOpenAms() override = default;

    /// The oams_manager fields this backend reads, as a
    /// `printer.objects.subscribe` objects map; empty unless @p hw was claimed
    /// for OpenAMS. The nested arrays arrive whole on every change, so a topology
    /// change and the state that goes with it never land half-applied.
    [[nodiscard]] static nlohmann::json required_status_objects(const helix::PrinterDiscovery& hw);

    [[nodiscard]] AmsType get_type() const override {
        return AmsType::OPENAMS;
    }
    [[nodiscard]] AmsSystemInfo get_system_info() const override;
    /// Re-words a standing unit-fault summary in the new language.
    void refresh_translated_texts() override;

    [[nodiscard]] PathTopology get_topology() const override;
    [[nodiscard]] PathTopology get_unit_topology(int unit_index) const override;
    [[nodiscard]] PathSegment get_filament_segment() const override;
    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;
    [[nodiscard]] PathSegment infer_error_segment() const override;

    /// Constant capability answers; see BackendTraits.
    static constexpr BackendTraits kTraits = [] {
        BackendTraits t;
        // `units[].slots[].loaded` is reported per slot.
        t.has_per_slot_loaded_authority = true;
        // A clear before the first frame has to stick.
        t.clears_override_without_slot = true;
        return t;
    }();
    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = kTraits;
        // Only a unit that reports climate or offers a dryer has a readout (openams, never
        // klipper_openams).
        t.has_environment_sensors = has_unit_climate_;
        return t;
    }

    /// Unload is offered only where the manager advertises a command for it.
    [[nodiscard]] bool can_unload_from_toolhead(int slot_index) const override;
    [[nodiscard]] std::optional<helix::ErrorEvent> current_error() const override;

    /// A load needs the lane cleared only when another slot on the TARGET's
    /// lane is loaded; slots on other lanes share nothing with it.
    [[nodiscard]] bool needs_unload_before_load(const AmsSystemInfo& info,
                                                int target_slot) const override;

    /// Also clears a latched unit fault, which takes a command.
    AmsError clear_fault(int slot_index) override;

    /// False until the component probe answers: an edit before it would pick
    /// the wrong write path.
    [[nodiscard]] bool lane_records_ready() const override {
        return !component_probe_out_ && AmsEngineBackend::lane_records_ready();
    }
    void clear_slot_override(int slot_index) override;
    /// With [openams_spoolman] loaded the bay's link is the component's.
    [[nodiscard]] std::string clear_spool_refusal(int slot_index) const override;

    /// `T<n>` groups come from the klipper_openams config and cannot be re-aimed from here.
    [[nodiscard]] AmsError can_set_tool_mapping(int tool_number, int slot_index) const override;
    [[nodiscard]] bool owns_tool_mapping_table() const override {
        return true;
    }

    /// T<n> loads the slot serving group T<n> (get_tool_mapping()), which moves
    /// to a backup when the serving slot runs out; nothing remaps it per print.
    [[nodiscard]] helix::FirmwareRouting firmware_default_routing() const override;

    /// Every group of two or more slots is an endless-spool group: when the slot feeding it
    /// runs out, OpenAMS continues with another member. Read-only, from the firmware config.
    [[nodiscard]] helix::printer::EndlessSpoolCapabilities
    get_endless_spool_capabilities() const override;
    [[nodiscard]] helix::printer::EndlessSpoolConfig get_endless_spool_config() const override;

  protected:
    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;
    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    AmsError send_edit(int slot_index, const std::string& command,
                       helix::SharedCallback<void(const MoonrakerError&)> refused) override;

    /// The unit's own heater (openams only: klipper_openams publishes no `devices`). Offered
    /// when the unit advertises dryer_start or dryer_stop: a running one withdraws its start.
    [[nodiscard]] const DryerInfo* dryer_locked(int unit) const override;
    [[nodiscard]] AmsError dryer_start_gcode_locked(const DryingRequest& request,
                                                    std::string& gcode) const override;
    [[nodiscard]] AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const override;

    void on_started() override;
    void on_stopping() override;
    void handle_status(const nlohmann::json& status) override;
    const char* backend_log_tag() const override {
        return "[AMS OpenAMS]";
    }
    SlotInfo* cached_slot_locked(int slot_index) override;
    void prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) override;

    /// With [openams_spoolman] loaded, lane_data is its protected namespace
    /// and weights live in Spoolman, so neither is written here.
    void persist_slot_weight(int slot_index, float remaining_weight_g,
                             float total_weight_g) override;
    void persist_external_identity_impl(int slot_index,
                                        const helix::ams::Observation& spoolman) override;

  private:
    friend class OpenAmsTestAccess;

    using UnitFault = openams::UnitFault;
    using Group = openams::Group;
    using UnitDryer = openams::UnitDryer;

    [[nodiscard]] AmsError plan_load_locked(int slot_index, JobPlan& plan) const;
    [[nodiscard]] AmsError plan_unload_locked(int slot_index, JobPlan& plan) const;
    [[nodiscard]] AmsError plan_change_tool_locked(int tool_number, JobPlan& plan) const;
    [[nodiscard]] AmsError unload_lane_gcode_locked(const std::string& lane,
                                                    std::string& gcode) const;

    /// Refusal for any action while the manager cannot take one, else success.
    [[nodiscard]] AmsError manager_accepts_locked() const;
    /// The advertised command for @p action ("load", "unload", "cancel",
    /// "reset"), or empty when the manager does not offer it.
    [[nodiscard]] std::string command_locked(const char* action) const;
    /// The script that clears everything the manager and the units hold: a
    /// firmware fault clear for each unit that offers one, then the manager's
    /// own reset. Empty when there is nothing to send.
    [[nodiscard]] std::string clear_script_locked() const;
    [[nodiscard]] std::string fault_detail_locked() const;

    /// The slot loaded on @p lane, or -1.
    [[nodiscard]] int loaded_slot_on_lane_locked(const std::string& lane) const;
    /// The lane @p slot_index is loaded on, or empty.
    [[nodiscard]] std::string loaded_lane_of_slot_locked(int slot_index) const;
    [[nodiscard]] int loaded_lane_count_locked() const;
    [[nodiscard]] bool slot_loadable_locked(int slot_index) const;
    /// The slot that serves @p group in @p info: its loaded member, else its
    /// first member with a spool ready, else its first member, which a refusal
    /// then names. The tool map and the tool change both read it.
    [[nodiscard]] int serving_slot_locked(const Group& group, const AmsSystemInfo& info) const;

    void parse_snapshot_locked();
    void present_nothing_locked();

    /// File the component's per-bay status (its `bays` object, keyed
    /// "<unit>-<bay>") as each slot's Firmware source: the linked spool id
    /// and the summary it publishes for it. Marks the component loaded.
    void adopt_component_status(const nlohmann::json& status);
    void query_component_status();

    /// Without [openams_spoolman] the lane record is a lane's only identity.
    [[nodiscard]] bool lane_record_is_only_identity() const override {
        return !spoolman_component_;
    }
    /// With the component loaded its lane_data is per tool, not per slot,
    /// and until the probe answers nobody knows which.
    [[nodiscard]] bool lane_records_describe_slots() const override {
        return !component_probe_out_ && !spoolman_component_;
    }
    /// OpenAMS states no identity of its own, so nothing would restate a field a clear left.
    [[nodiscard]] helix::ams::KeptOnClear kept_on_clear() const override {
        return {.material = false, .color = false, .temperatures = false};
    }

    /// The openams [openams_spoolman] Moonraker component is loaded: it owns lane_data and
    /// takes edits through server.openams_spoolman.edit. Written on the main thread; the
    /// persist hooks read it from wherever they run.
    std::atomic<bool> spoolman_component_{false};
    /// The start-time query for the component is out.
    std::atomic<bool> component_probe_out_{false};

    EngineDryer dryer_{*this};
    std::atomic<bool> has_unit_climate_{false};

    /// Last full view of oams_manager: status updates carry only the fields
    /// that changed, and are merged over this.
    nlohmann::json snapshot_ = nlohmann::json::object();
    bool api_supported_ = false;
    bool manager_ready_ = false;
    PathTopology topology_ = PathTopology::HUB;
    std::unordered_map<std::string, std::string> commands_;
    std::vector<Group> groups_;

    // Parallel to system_info_.units.
    std::vector<std::vector<UnitFault>> unit_faults_;
    std::vector<UnitDryer> unit_dryers_;
    std::vector<int> unit_oams_idx_; ///< `units[].id` as a number, -1 when it is not one

    // Parallel to one another, one entry per lane.
    std::vector<std::string> lane_states_;
    std::vector<std::string> lane_ids_;
    std::vector<int> lane_loaded_slots_; ///< the global slot it holds, -1 for none

    // By global slot index.
    std::vector<std::string> slot_lanes_; ///< empty when the unit names no lane
    std::vector<int> remote_slot_ids_;    ///< the manager's slot id
    std::vector<std::string> slot_groups_;

    /// Whether each manager slot id held a spool on the last frame; the
    /// baseline an insert is judged against.
    std::unordered_map<int, bool> present_by_slot_id_;
};

} // namespace helix
