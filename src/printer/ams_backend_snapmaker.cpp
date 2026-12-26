// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_error.h"
#include "display_numbering.h"
#include "filament_slot_override_store.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "macro_patterns.h"
#include "moonraker_api.h"
#include "multiace_status.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "snapmaker_nozzle_offset.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <lvgl.h>
#include <optional>
#include <utility>
#include <vector>

namespace helix {

// Construction

nlohmann::json AmsBackendSnapmaker::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() != AmsType::SNAPMAKER) {
        return objects;
    }
    objects["filament_detect"] = nullptr;
    objects["filament_feed left"] = nullptr;
    objects["filament_feed right"] = nullptr;
    objects["print_task_config"] = nullptr;
    objects["machine_state_manager"] = nullptr;
    for (int i = 0; i < 4; ++i) {
        objects[fmt::format("filament_motion_sensor e{}_filament", i)] = nullptr;
    }
    // Each head's toolchanger state, merged by discovery onto the extruder's heater fields.
    for (const auto& name : hw.heaters()) {
        if (is_extruder_name(name))
            objects[name] = helix::json_util::string_array(
                {"state", "park_pin", "active_pin", "activating_move"});
    }
    // Klipper keeps the config's case in the object key, and Moonraker rejects the whole
    // subscription for one wrong name.
    const std::string batch_macro = hw.macro_config_name(helix::macro_patterns::AUTO_FEEDING_BATCH);
    if (!batch_macro.empty()) {
        objects[fmt::format("gcode_macro {}", batch_macro)] = nullptr;
    }
    // The head-to-feeder-channel map the Auto loading rows send to.
    const std::string feed_variable =
        hw.macro_config_name(snapmaker::feed_mode::kFeedVariableMacro);
    if (!feed_variable.empty()) {
        objects[fmt::format("gcode_macro {}", feed_variable)] = nullptr;
    }
    // ACE units hung off the heads (AmsBackendMultiAce reads it).
    if (multiace::present(hw)) {
        objects["ace"] = nullptr;
    }
    return objects;
}

AmsBackendSnapmaker::AmsBackendSnapmaker(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::SNAPMAKER;
    system_info_.type_name = "Snapmaker SnapSwap";
    system_info_.supports_bypass = false;
    system_info_.has_hardware_bypass_sensor = false;
    // The U1 has no cutter and forms no tip: an unload is heat and retract.
    system_info_.tip_method = TipMethod::NONE;

    AmsUnit unit;
    unit.unit_index = 0;
    unit.name = kUnitName;
    unit.display_name = kUnitName;
    unit.slot_count = kNumTools;
    unit.first_slot_global_index = 0;
    unit.connected = true;
    unit.topology = PathTopology::PARALLEL;

    for (int i = 0; i < kNumTools; i++) {
        SlotInfo slot;
        slot.slot_index = i;
        slot.global_index = i;
        slot.status = SlotStatus::UNKNOWN;
        slot.mapped_tool = i;
        // Klipper uses "extruder" for T0, "extruder1" for T1, etc.
        slot.extruder_name = (i == 0) ? "extruder" : fmt::format("extruder{}", i);
        unit.slots.push_back(slot);
    }

    system_info_.units.push_back(std::move(unit));
    system_info_.total_slots = kNumTools;

    // Which head holds which spool, always its own. Not the print's routing: get_tool_mapping().
    system_info_.tool_to_slot_map.reserve(kNumTools);
    for (int i = 0; i < kNumTools; i++) {
        system_info_.tool_to_slot_map.push_back(i);
    }

    spdlog::debug("[AMS Snapmaker] Backend created with {} tools", kNumTools);
}

// Lifecycle

void AmsBackendSnapmaker::set_discovery(const helix::PrinterDiscovery& discovery) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string macro =
        discovery.macro_config_name(helix::macro_patterns::AUTO_FEEDING_BATCH);
    use_batch_macro_ = !macro.empty();
    batch_macro_object_ = macro.empty() ? std::string{} : "gcode_macro " + macro;
    nozzle_offset_supported_ = snapmaker::nozzle_offset::supported(discovery);
    const std::string feed_variable =
        discovery.macro_config_name(snapmaker::feed_mode::kFeedVariableMacro);
    feed_variable_object_ = feed_variable.empty() ? std::string{} : "gcode_macro " + feed_variable;
    // The macro, not the [spoollink] config section: the backend is created from
    // the objects list, before the configfile is read.
    spoollink_ = discovery.has_macro("SET_SPOOL_ID");
    // The map belongs to the printer just discovered: its own macro frame
    // restates it, and until then a head takes the stock wiring.
    feed_channels_ = snapmaker::feed_mode::stock_channel_map();
}

void AmsBackendSnapmaker::before_disconnect() {
    bool nozzle_offset = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nozzle_offset = nozzle_offset_supported_;
    }
    if (nozzle_offset) {
        snapmaker::nozzle_offset::leave_live_run(client_);
    }
}

void AmsBackendSnapmaker::on_started() {
    // A run whose driver died leaves the heaters on. One this process owned is ended; another may
    // be some other screen's, so the user decides.
    bool nozzle_offset = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        nozzle_offset = nozzle_offset_supported_;
    }
    if (nozzle_offset && client_) {
        snapmaker::nozzle_offset::reconcile_on_connect(*client_, [] {
            helix::ui::queue_update("AmsBackendSnapmaker::held_nozzle_offset_cal", [] {
                helix::publish_ui_request(
                    {helix::UiRequestKind::PromptEndHeldNozzleOffsetCalibration});
            });
        });
    }

    {
        // A frame that arrives before the records are read must not be judged against the last
        // session.
        std::lock_guard<std::mutex> lock(mutex_);
        tag_names_identity_.fill(std::nullopt);
        task_vendor_.fill(std::nullopt);
        task_official_.fill(std::nullopt);
        task_type_.fill(std::nullopt);
        task_color_.fill(std::nullopt);
        task_translucent_.fill(false);
        task_subtype_.fill(std::nullopt);
        task_spool_id_.fill(std::nullopt);
        spool_id_change_.fill(0);
        spool_edit_.fill(std::nullopt);
        card_uid_.fill({});
        card_spool_.fill(0);
        card_linked_past_.fill({});
        tag_readings_.clear();
        tag_firmware_.fill(std::nullopt);
        tag_has_card_.fill(std::nullopt);
        card_seen_.fill(false);
        // The first print state the connection reads decides whether the
        // per-print marks survive (apply_print_state_locked).
        print_state_.reset();
        main_state_.reset();
        action_code_.reset();
        record_restore_sent_.fill(false);
        record_restores_made_.fill(0);
        insert_since_declaration_.fill(false);
    }
    if (!api_)
        return;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A reconnect re-baselines the feed ports: an insert pending from
        // before it is judged against nothing this session has seen.
        pending_insert_passes_.fill(0);
        insert_verdict_.fill(InsertIdentity::NotRead);
        feed_presence_seen_.fill(false);
        hand_fed_head_.fill(false);
        port_emptied_since_load_.fill(false);
        switch_was_raised_.fill(false);
    }
    open_lane_record_store("snapmaker");
}

void AmsBackendSnapmaker::on_lane_records_read_locked() {
    helix::ams::bind_fingerprint_persistence(rfid_tracker_, override_store_, overrides_);
}

// Path Visualization

PathSegment AmsBackendSnapmaker::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // The system path is the mounted tool's own lane: nothing without a tool.
    return slot_segment_locked(system_info_.current_tool);
}

PathSegment AmsBackendSnapmaker::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_segment_locked(slot_index);
}

PathSegment AmsBackendSnapmaker::slot_segment_locked(int i) const {
    if (i < 0 || i >= kNumTools || !system_info_.get_slot_global(i))
        return PathSegment::NONE;

    // Loaded or parked, filament in the toolhead draws to the nozzle.
    if (head_loaded_locked(i) || parked_in_toolhead_locked(i))
        return PathSegment::NOZZLE;

    // The feeder's port sensor is the lane's entry sensor: filament it alone
    // sees is at the top of the tube, not threaded toward the toolhead.
    if (port_sensor_filament_present_[i])
        return PathSegment::PREP;

    // A toolhead switch that has not reported keeps its "no runout" default,
    // which draws the tube to the toolhead sensor but not past it.
    if (sensor_filament_present_[i])
        return PathSegment::OUTPUT;
    return PathSegment::NONE;
}

bool AmsBackendSnapmaker::slot_has_prep_sensor(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_index >= 0 && slot_index < kNumTools && !head_is_upstream_fed_locked(slot_index);
}

bool AmsBackendSnapmaker::feeder_refilled(int head) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return head >= 0 && head < kNumTools && port_emptied_since_load_[head] &&
           port_sensor_filament_present_[head];
}

helix::RunoutReload AmsBackendSnapmaker::runout_reload(int head) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (head < 0 || head >= kNumTools) {
        return RunoutReload::OnResume;
    }
    if (loads_by_hand_locked(head)) {
        return RunoutReload::ByHand;
    }
    return resume_may_refeed_locked(head) && !channel_snapshots_[head].sensor_off
               ? RunoutReload::OnResume
               : RunoutReload::Load;
}

std::optional<bool> AmsBackendSnapmaker::slot_insert_presence(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools || !feed_presence_seen_[slot_index] ||
        head_is_upstream_fed_locked(slot_index))
        return std::nullopt;
    return port_sensor_filament_present_[slot_index];
}

InsertIdentity AmsBackendSnapmaker::slot_insert_identity(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools)
        return InsertIdentity::NotRead;
    if (pending_insert_passes_[slot_index] > 0)
        return InsertIdentity::Pending;
    return insert_verdict_[slot_index];
}

PathSegment AmsBackendSnapmaker::infer_error_segment() const {
    return PathSegment::NONE;
}

bool AmsBackendSnapmaker::can_unload_from_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    const auto* slot = system_info_.get_slot_global(slot_index);
    if (!slot || !slot->is_present()) {
        return false;
    }
    // Loaded to the nozzle: the channel_state latch. See the header note.
    return head_loaded_locked(slot_index);
}

const std::string& AmsBackendSnapmaker::channel_state_locked(int head) const {
    static const std::string kNone;
    if (head < 0 || head >= kNumTools) {
        return kNone;
    }
    return channel_snapshots_[static_cast<size_t>(head)].state;
}

std::optional<bool> AmsBackendSnapmaker::at_extruder_locked(int head) const {
    if (head < 0 || head >= kNumTools) {
        return std::nullopt;
    }
    return channel_snapshots_[static_cast<size_t>(head)].at_extruder;
}

bool AmsBackendSnapmaker::slot_has_filament_at_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    // channel_state latch, NOT the toolhead switch; see the header note.
    return head_loaded_locked(slot_index);
}

std::optional<bool> AmsBackendSnapmaker::head_has_filament(int head) const {
    if (head < 0 || head >= kNumTools) {
        return std::nullopt;
    }
    return can_unload_from_toolhead(head) || slot_filament_parked_in_toolhead(head);
}

bool AmsBackendSnapmaker::slot_filament_parked_in_toolhead(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    return parked_in_toolhead_locked(slot_index) || load_failed_into_head_locked(slot_index);
}

bool AmsBackendSnapmaker::slot_is_actively_loaded(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return false;
    }
    const auto* slot = system_info_.get_slot_global(slot_index);
    return slot && slot->status == SlotStatus::LOADED;
}

AmsBackendSnapmaker::ChannelSnapshot AmsBackendSnapmaker::channel_snapshot(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || slot_index >= kNumTools) {
        return {};
    }
    return channel_snapshots_[slot_index];
}

HeadFilamentOps AmsBackendSnapmaker::head_filament_ops(int head) const {
    HeadFilamentOps ops = AmsBackend::head_filament_ops(head);
    if (head < 0 || head >= kNumTools) {
        return ops;
    }
    const ChannelSnapshot snap = channel_snapshot(head);
    bool fed_past_feeder = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fed_past_feeder = hand_fed_head_[head];
    }
    if (!feeder_absent(snap) && !fed_past_feeder) {
        return ops;
    }
    ops.load = FilamentOpSupport::Manual;
    if (auto_load_off(snap)) {
        ops.load_reason = lv_tr("Auto loading is off for this toolhead. Turn it on under Print "
                                "Behavior, or load the filament by hand.");
    } else if (feeder_absent(snap)) {
        ops.load_reason =
            lv_tr("This toolhead has no automatic feeder. Load the filament by hand.");
    } else {
        ops.load_reason = lv_tr("The filament went into the toolhead past its feeder. Load it by "
                                "hand.");
    }
    ops.guided_hand_load = true;
    return ops;
}

AmsBackend::FilamentOpEligibility AmsBackendSnapmaker::slot_op_eligibility(int slot_index,
                                                                           bool load) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_op_eligibility_locked(slot_index, load);
}

AmsBackend::FilamentOpEligibility AmsBackendSnapmaker::slot_op_eligibility_locked(int slot_index,
                                                                                  bool load) const {
    using E = FilamentOpEligibility;
    if (slot_index < 0 || slot_index >= kNumTools) {
        return E::Busy;
    }
    const ChannelSnapshot& snap = channel_snapshots_[static_cast<size_t>(slot_index)];

    if (channel_error_is_fault(snap.error)) {
        return E::Error;
    }
    // Before the settled-state test: an idle empty lane reports "none" or "inited".
    if (!snap.filament_detected) {
        return E::Empty;
    }
    // Any other state is mid-operation or unknown. A head stays at manual_sta_finish after a hand
    // feed until its next operation.
    const bool settled = snap.state == "wait_insert" || snap.state == "preload_finish" ||
                         snap.state == "load_finish" || snap.state == "unload_finish" ||
                         snap.state == "manual_sta_finish";
    if (!settled) {
        return E::Busy;
    }
    const bool loaded = snap.state == "load_finish";
    if (load && loaded) {
        return E::AlreadyLoaded;
    }
    if (!load && !loaded && !parked_in_toolhead_locked(slot_index) &&
        !load_failed_into_head_locked(slot_index)) {
        return E::NotLoaded;
    }
    // Eligible on state; now the feeder has to be able to act.
    if (!snap.module_exist || snap.disable_auto) {
        return E::FeederUnavailable;
    }
    if (load && !snap.sensor_enabled) {
        return E::SensorDisabled;
    }
    return E::Eligible;
}

void AmsBackendSnapmaker::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        channel_snapshots_ = {};
        preload_in_flight_ = {};
        unload_in_flight_ = {};
        forget_batch_locked();
    }
    AmsEngineBackend::on_klipper_restarted();
}

void AmsBackendSnapmaker::on_stopped() {
    AmsEngineBackend::on_stopped();
    std::lock_guard<std::mutex> lock(mutex_);
    forget_batch_locked();
}

AmsBackendSnapmaker::~AmsBackendSnapmaker() = default;

AmsError AmsBackendSnapmaker::can_set_tool_mapping(int /*tool_number*/, int /*slot_index*/) const {
    return AmsErrorHelper::not_supported("Tool mapping not supported on Snapmaker");
}

std::vector<int> AmsBackendSnapmaker::task_routing(const std::vector<bool>& extruders_used,
                                                   const std::vector<int>& extruder_map) {
    // With no task the table reads a default identity, which would route a file wrongly.
    const bool task_configured =
        std::any_of(extruders_used.begin(), extruders_used.end(), [](bool b) { return b; });
    if (!task_configured) {
        return {};
    }
    return extruder_map;
}

std::vector<int> AmsBackendSnapmaker::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return task_routing(extruders_used_, extruder_map_table_);
}

std::vector<int> AmsBackendSnapmaker::last_print_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Answers after the task has ended, which is when a reprint asks.
    return last_task_extruder_map_;
}

std::string AmsBackendSnapmaker::build_preprint_gcode(const std::set<int>& tools_used,
                                                      const std::map<int, int>& remap) const {
    // Sent even when the routing is unknown: the firmware forgets it when each print ends.
    std::string gcode = preprint_gcode(tools_used, remap);
    const std::string unload = end_unload_gcode();
    if (!unload.empty())
        gcode += (gcode.empty() ? "" : "\n") + unload;
    return gcode;
}

std::string AmsBackendSnapmaker::used_extruders_line(const std::set<int>& heads) {
    std::string csv;
    for (int head : heads) {
        if (!csv.empty()) {
            csv += ',';
        }
        csv += std::to_string(head);
    }
    return fmt::format("SET_PRINT_USED_EXTRUDERS EXTRUDERS={}", csv);
}

std::string
AmsBackendSnapmaker::build_unrouted_preprint_gcode(const std::set<int>& tools_used) const {
    const helix::FirmwareRouting routing = default_routing();
    std::set<int> heads;
    bool map_at_default = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int t : tools_used) {
            const int head = routing.head(t);
            if (head < 0) {
                continue;
            }
            heads.insert(head);
            if (static_cast<size_t>(t) < extruder_map_table_.size() &&
                extruder_map_table_[static_cast<size_t>(t)] != head) {
                map_at_default = false;
            }
        }
    }
    const std::string unload = end_unload_gcode();
    if (heads.empty() || !map_at_default) {
        if (!map_at_default) {
            spdlog::warn("[Snapmaker] preprint: the firmware holds a non-default extruder map; "
                         "sending no used heads for an unrouted reprint");
        }
        return unload;
    }
    std::string gcode = used_extruders_line(heads);
    if (!unload.empty()) {
        gcode += "\n" + unload;
    }
    return gcode;
}

std::string AmsBackendSnapmaker::preprint_gcode(const std::set<int>& tools_used,
                                                const std::map<int, int>& remap) {
    if (tools_used.empty()) {
        return "";
    }

    // The table FilamentMapper::identity_filtered_remap() filters by, so the two agree on a tool's
    // default head.
    const helix::FirmwareRouting routing = default_routing();

    // A tool with no head is dropped: MAP_EXTRUDER=-1 passes the firmware's bounds check and
    // writes the table's last entry.
    std::map<int, int> resolved;
    for (int t : tools_used) {
        auto it = remap.find(t);
        const int head = (it != remap.end()) ? it->second : routing.head(t);
        if (head < 0) {
            spdlog::warn("[Snapmaker] preprint: tool {} has no head in the firmware routing - "
                         "leaving it out of the extruder map",
                         t);
            continue;
        }
        resolved[t] = head;
    }
    if (resolved.empty()) {
        return "";
    }

    std::vector<std::string> lines;

    // Every used tool, also one on its default head: the command sets one entry and nothing resets
    // the rest before the print, so an entry left out keeps the last print's head.
    for (const auto& [logical, physical] : resolved) {
        lines.push_back(fmt::format("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER={} MAP_EXTRUDER={}",
                                    logical, physical));
    }

    // Derived from the SAME resolution, so the two commands cannot disagree.
    std::set<int> used_heads;
    for (const auto& [logical, physical] : resolved) {
        (void)logical;
        used_heads.insert(physical);
    }

    lines.push_back(used_extruders_line(used_heads));

    // Join with newlines, no trailing newline.
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
