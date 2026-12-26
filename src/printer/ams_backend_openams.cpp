// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_openams.h"

#include "ams_fault_event.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "notice.h"
#include "openams_api.h"
#include "openams_status_parse.h"
#include "printer_discovery.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

#include "hv/json.hpp"

namespace helix {
namespace {

using json = nlohmann::json;

constexpr const char* kSpoolmanStatusMethod = "notify_openams_spoolman_status";
constexpr const char* kSpoolmanStatusHandler = "helix_openams_spoolman_status";
constexpr const char* kLoad = openams::kCommandLoad;
constexpr const char* kUnload = openams::kCommandUnload;
constexpr const char* kCancel = openams::kCommandCancel;
constexpr const char* kReset = openams::kCommandReset;

AmsError no_command(const std::string& operation) {
    return AmsErrorHelper::not_supported("OpenAMS " + operation + " without an advertised command");
}

bool has_clearable(const std::vector<openams::UnitFault>& faults) {
    return std::any_of(faults.begin(), faults.end(),
                       [](const openams::UnitFault& fault) { return fault.clearable; });
}

const json* object_member(const json& object, const char* key) {
    return helix::json_util::find_object(object, key);
}

/// A fault code in plain words; an unfamiliar code reads as the unit's own text.
std::string describe_fault(const std::string& code, const std::string& text) {
    if (code == "motor_drive_fault") {
        return lv_tr("Motor drive fault");
    }
    if (code == "motion_timeout") {
        return lv_tr("Motion timed out");
    }
    return !text.empty() ? text
                         : (!code.empty() ? code : std::string(lv_tr("Filament System Error")));
}

/// Marks each unit's faulted slots with the fault in the current language: a
/// fault naming a bay marks that slot, one without marks every slot of the unit.
/// Returns whether any unit reports a fault.
bool apply_unit_faults(std::vector<AmsUnit>& units,
                       const std::vector<std::vector<openams::UnitFault>>& faults) {
    bool any_fault = false;
    for (std::size_t u = 0; u < units.size() && u < faults.size(); ++u) {
        for (const openams::UnitFault& fault : faults[u]) {
            any_fault = true;
            SlotError error;
            error.message = describe_fault(fault.code, fault.text);
            error.severity = SlotError::ERROR;
            for (auto& slot : units[u].slots) {
                if (fault.bay < 0 || fault.bay == slot.slot_index) {
                    slot.error = error;
                }
            }
        }
    }
    return any_fault;
}

std::string string_member(const json& object, const char* key) {
    return helix::json_util::read_field<std::string>(object, key).value_or(std::string());
}

} // namespace

json AmsBackendOpenAms::required_status_objects(const PrinterDiscovery& hw) {
    json objects = json::object();
    if (hw.mmu_type() == AmsType::OPENAMS) {
        objects[openams::kManagerObject] =
            helix::json_util::string_array({"api_version", "schema", "ready", "commands", "lanes",
                                            "units", "groups", "devices", "lanes_by_fps"});
    }
    return objects;
}

AmsBackendOpenAms::AmsBackendOpenAms(IMoonrakerAPI* api, IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::OPENAMS;
    system_info_.type_name = "OpenAMS"; // i18n: do not translate - product name
    system_info_.version = "unknown";
    system_info_.supports_bypass = false;
}

// Lifecycle and status

void AmsBackendOpenAms::on_started() {
    if (!api_) {
        return;
    }
    open_lane_record_store("openams");
    query_component_status();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        parse_snapshot_locked();
    }
    emit_event(EVENT_STATE_CHANGED);

    // Sent by the openams_spoolman component whenever a spool link changes.
    if (client_) {
        client_->register_method_callback(
            kSpoolmanStatusMethod, kSpoolmanStatusHandler,
            [this, token = lifetime_.token()](const json& note) {
                // Older components send the notification without the status.
                json status;
                const auto* params = json_util::find_array(note, "params");
                if (params != nullptr && !params->empty()) {
                    status = (*params)[0];
                }
                token.defer("AmsBackendOpenAms::spoolman_status", [this, status]() {
                    if (object_member(status, "bays")) {
                        adopt_component_status(status);
                    } else {
                        query_component_status();
                    }
                });
            });
    }
}

void AmsBackendOpenAms::on_stopping() {
    if (client_) {
        client_->unregister_method_callback(kSpoolmanStatusMethod, kSpoolmanStatusHandler);
    }
}

void AmsBackendOpenAms::handle_status(const json& status) {
    const json* update = object_member(status, openams::kManagerObject);
    if (!update) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = update->begin(); it != update->end(); ++it) {
            snapshot_[it.key()] = it.value();
        }
        parse_snapshot_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendOpenAms::present_nothing_locked() {
    api_supported_ = false;
    manager_ready_ = false;
    lane_states_.clear();
    lane_ids_.clear();
    lane_loaded_slots_.clear();
    slot_lanes_.clear();
    unit_faults_.clear();
    unit_dryers_.clear();
    has_unit_climate_ = false;
    forget_dryers_locked();
    unit_oams_idx_.clear();
    present_by_slot_id_.clear();
    remote_slot_ids_.clear();
    slot_groups_.clear();
    groups_.clear();
    commands_.clear();
    topology_ = PathTopology::HUB;

    system_info_.units.clear();
    system_info_.total_slots = 0;
    system_info_.tool_to_slot_map.clear();
    system_info_.endless_spool_group_ids.clear();
    system_info_.endless_spool_groups_reported = false;
    system_info_.endless_spool_enabled = false;
    system_info_.current_slot = -1;
    system_info_.current_tool = -1;
    system_info_.filament_loaded = false;
    clear_failure_locked();
    report_action_locked(AmsAction::IDLE);
}

void AmsBackendOpenAms::parse_snapshot_locked() {
    openams::ManagerStatus parsed = openams::parse_manager_status(snapshot_);
    if (!parsed.supported) {
        if (api_supported_) {
            spdlog::warn("{} oams_manager stopped publishing a supported UI API; presenting "
                         "no slots",
                         backend_log_tag());
        }
        present_nothing_locked();
        return;
    }
    for (const auto& [action, command] : parsed.unsafe_commands) {
        spdlog::warn("{} Ignoring unsafe {} command name '{}'", backend_log_tag(), action, command);
    }
    for (const auto& [unit, topology] : parsed.unknown_topologies) {
        spdlog::debug("{} Unit '{}' has unknown topology '{}'; drawing it as a hub",
                      backend_log_tag(), unit, topology);
    }

    AmsSystemInfo next;
    next.type = AmsType::OPENAMS;
    next.type_name = system_info_.type_name;
    next.version = std::to_string(openams::kApiVersion);
    next.supports_bypass = false;
    next.units = std::move(parsed.units);
    next.total_slots = parsed.total_slots;
    next.filament_loaded = parsed.filament_loaded;
    next.current_slot = parsed.current_slot;
    next.current_tool = parsed.current_tool;

    lane_states_.clear();
    lane_ids_.clear();
    lane_loaded_slots_.clear();
    for (auto& lane : parsed.lanes) {
        lane_states_.push_back(std::move(lane.state));
        lane_ids_.push_back(std::move(lane.id));
        lane_loaded_slots_.push_back(lane.loaded_slot);
    }

    for (std::size_t u = 0; u < parsed.dryers.size(); ++u) {
        watch_dryer_locked(static_cast<int>(u), parsed.dryers[u].info);
    }

    const bool any_fault = apply_unit_faults(next.units, parsed.faults);

    remote_slot_ids_ = std::move(parsed.remote_slot_ids);
    slot_groups_ = std::move(parsed.slot_groups);
    slot_lanes_ = std::move(parsed.slot_lanes);
    unit_faults_ = std::move(parsed.faults);
    unit_dryers_ = std::move(parsed.dryers);
    has_unit_climate_ = std::any_of(unit_dryers_.begin(), unit_dryers_.end(),
                                    [](const UnitDryer& d) { return d.environment || d.offered; });
    unit_oams_idx_ = std::move(parsed.unit_oams_idx);
    groups_ = std::move(parsed.groups);
    commands_ = std::move(parsed.commands);
    manager_ready_ = parsed.ready;
    api_supported_ = true;
    topology_ = parsed.topology;

    // One slot of a T<n> group carries tool n. The others are its runout backups
    // and carry none, so a Load on a backup loads that slot and does not turn
    // into a tool change to the serving one.
    for (const auto& group : groups_) {
        const int tool = openams::tool_from_group(group.name);
        if (tool < 0 || group.slots.empty()) {
            continue;
        }
        const int serving = serving_slot_locked(group, next);
        if (tool >= static_cast<int>(next.tool_to_slot_map.size())) {
            next.tool_to_slot_map.resize(static_cast<std::size_t>(tool) + 1, -1);
        }
        next.tool_to_slot_map[static_cast<std::size_t>(tool)] = serving;
        for (int member : group.slots) {
            if (SlotInfo* slot = next.get_slot_global(member)) {
                slot->mapped_tool = member == serving ? tool : -1;
            }
        }
    }

    // A group of two or more slots is OpenAMS's runout backup: endless spool here.
    if (manager_ready_) {
        std::vector<int> endless_ids(static_cast<std::size_t>(next.total_slots), -1);
        int endless_ordinal = 0;
        for (const auto& group : groups_) {
            if (group.slots.size() < 2) {
                continue;
            }
            for (int member : group.slots) {
                if (member >= 0 && member < next.total_slots) {
                    endless_ids[static_cast<std::size_t>(member)] = endless_ordinal;
                }
            }
            ++endless_ordinal;
        }
        next.endless_spool_group_ids = std::move(endless_ids);
        next.endless_spool_groups_reported = true;
        next.endless_spool_enabled = endless_ordinal > 0;
    }

    // OpenAMS reads nothing off a spool, so every insert asks the user
    // (docs/specs/filament_slots.md §6). Only a bay seen empty counts: the first
    // frame is a baseline, and an offline unit or an unready manager reports
    // bays it has not read.
    std::unordered_map<int, bool> present_now;
    for (const auto& unit : next.units) {
        const bool bays_read = manager_ready_ && unit.connected;
        for (const auto& slot : unit.slots) {
            const int slot_id = remote_slot_ids_[static_cast<std::size_t>(slot.global_index)];
            auto before = present_by_slot_id_.find(slot_id);
            if (!bays_read) {
                if (before != present_by_slot_id_.end()) {
                    present_now[slot_id] = before->second;
                }
                continue;
            }
            const bool present = slot.status != SlotStatus::EMPTY;
            if (present && before != present_by_slot_id_.end() && !before->second) {
                const int slot_index = slot.global_index;
                helix::ui::queue_update("AmsBackendOpenAms::parse_snapshot_locked", [slot_index] {
                    helix::publish_ui_request(
                        {helix::UiRequestKind::OfferClearAfterUnverifiedInsert, slot_index});
                });
            }
            present_now[slot_id] = present;
        }
    }
    present_by_slot_id_ = std::move(present_now);

    for (auto& unit : next.units) {
        for (auto& slot : unit.slots) {
            paint_lane_locked(slot.global_index, slot);
        }
    }

    system_info_ = std::move(next);
    report_action_locked(parsed.reported_action);
    if (system_info_.operation_detail.empty() && any_fault) {
        system_info_.operation_detail = fault_detail_locked();
    }
}

// State queries

AmsSystemInfo AmsBackendOpenAms::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_;
}

SlotInfo* AmsBackendOpenAms::cached_slot_locked(int slot_index) {
    return system_info_.get_slot_global(slot_index);
}

void AmsBackendOpenAms::prepare_lane_repaint_locked(int /*slot_index*/, SlotInfo& slot) {
    // No override is handed over: the lane is the only supplier of identity.
    helix::ams::clear_lane_only_identity(slot, nullptr);
}

PathTopology AmsBackendOpenAms::get_topology() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return topology_;
}

PathTopology AmsBackendOpenAms::get_unit_topology(int unit_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (unit_index >= 0 && unit_index < static_cast<int>(system_info_.units.size())) {
        return system_info_.units[static_cast<std::size_t>(unit_index)].topology;
    }
    return topology_;
}

PathSegment AmsBackendOpenAms::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const SlotInfo* slot = system_info_.current_slot >= 0
                               ? system_info_.get_slot_global(system_info_.current_slot)
                               : nullptr;
    if (!slot) {
        return PathSegment::NONE;
    }
    if (slot->status == SlotStatus::LOADED) {
        return PathSegment::NOZZLE;
    }
    return slot->is_present() ? PathSegment::SPOOL : PathSegment::NONE;
}

PathSegment AmsBackendOpenAms::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const SlotInfo* slot = system_info_.get_slot_global(slot_index);
    if (!slot) {
        return PathSegment::NONE;
    }
    if (slot->status == SlotStatus::LOADED) {
        return PathSegment::NOZZLE;
    }
    if (slot_index == job_.target_slot() && job_.shown() == AmsAction::LOADING) {
        return PathSegment::OUTPUT;
    }
    return slot->is_present() ? PathSegment::SPOOL : PathSegment::NONE;
}

PathSegment AmsBackendOpenAms::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job_.shown() != AmsAction::ERROR && job_.reported() != AmsAction::ERROR) {
        return PathSegment::NONE;
    }
    if (job_.target_slot() >= 0) {
        return job_.shown() == AmsAction::LOADING ? PathSegment::OUTPUT : PathSegment::HUB;
    }
    return system_info_.filament_loaded ? PathSegment::NOZZLE : PathSegment::SPOOL;
}

bool AmsBackendOpenAms::can_unload_from_toolhead(int slot_index) const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (command_locked(kUnload).empty()) {
            return false;
        }
    }
    return AmsEngineBackend::can_unload_from_toolhead(slot_index);
}

// Filament operations

AmsError AmsBackendOpenAms::manager_accepts_locked() const {
    if (!api_supported_) {
        return AmsErrorHelper::not_supported("OpenAMS without its UI API");
    }
    if (!manager_ready_) {
        return AmsErrorHelper::wrong_state("OpenAMS not ready", "ready");
    }
    return AmsErrorHelper::success();
}

std::string AmsBackendOpenAms::command_locked(const char* action) const {
    auto it = commands_.find(action);
    return it == commands_.end() ? std::string() : it->second;
}

bool AmsBackendOpenAms::slot_loadable_locked(int slot_index) const {
    const SlotInfo* slot = system_info_.get_slot_global(slot_index);
    return slot && (slot->status == SlotStatus::AVAILABLE || slot->status == SlotStatus::LOADED);
}

int AmsBackendOpenAms::serving_slot_locked(const Group& group, const AmsSystemInfo& info) const {
    for (int member : group.slots) {
        const SlotInfo* slot = info.get_slot_global(member);
        if (slot && slot->status == SlotStatus::LOADED) {
            return member;
        }
    }
    for (int member : group.slots) {
        const SlotInfo* slot = info.get_slot_global(member);
        if (slot && slot->status == SlotStatus::AVAILABLE) {
            return member;
        }
    }
    return group.slots.empty() ? -1 : group.slots.front();
}

int AmsBackendOpenAms::loaded_lane_count_locked() const {
    return static_cast<int>(std::count(lane_states_.begin(), lane_states_.end(), "loaded"));
}

std::string AmsBackendOpenAms::loaded_lane_of_slot_locked(int slot_index) const {
    if (slot_index < 0) {
        return {};
    }
    for (std::size_t i = 0; i < lane_loaded_slots_.size(); ++i) {
        if (lane_loaded_slots_[i] == slot_index) {
            return lane_ids_[i];
        }
    }
    return {};
}

int AmsBackendOpenAms::loaded_slot_on_lane_locked(const std::string& lane) const {
    for (std::size_t i = 0; i < lane_ids_.size(); ++i) {
        if (lane_ids_[i] == lane) {
            return lane_loaded_slots_[i];
        }
    }
    return -1;
}

bool AmsBackendOpenAms::needs_unload_before_load(const AmsSystemInfo& info, int target_slot) const {
    (void)info;
    std::lock_guard<std::mutex> lock(mutex_);
    if (target_slot < 0 || static_cast<std::size_t>(target_slot) >= slot_lanes_.size()) {
        return false;
    }
    const int loaded =
        loaded_slot_on_lane_locked(slot_lanes_[static_cast<std::size_t>(target_slot)]);
    return loaded >= 0 && loaded != target_slot;
}

AmsError AmsBackendOpenAms::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    switch (want.kind) {
    case JobKind::Load:
        return plan_load_locked(want.target, plan);
    case JobKind::Unload:
        return plan_unload_locked(want.target, plan);
    case JobKind::ChangeTool:
        return plan_change_tool_locked(want.target, plan);
    case JobKind::Recover:
    case JobKind::Reset:
        plan.gcode = api_supported_ ? clear_script_locked() : std::string();
        break;
    case JobKind::Cancel:
        plan.gcode = api_supported_ ? command_locked(kCancel) : std::string();
        // Only a load can be canceled, and only one the manager runs by itself (a
        // runout reload) is still running when the command arrives.
        if (!plan.gcode.empty() &&
            std::find(lane_states_.begin(), lane_states_.end(), "loading") == lane_states_.end()) {
            return AmsErrorHelper::wrong_state("no OpenAMS load running", "loading");
        }
        break;
    case JobKind::Select:
        break;
    }
    return plan.gcode.empty() ? not_offered(want) : AmsErrorHelper::success();
}

AmsError AmsBackendOpenAms::plan_load_locked(int slot_index, JobPlan& plan) const {
    if (AmsError accepts = manager_accepts_locked(); !accepts.success()) {
        return accepts;
    }
    const std::string command = command_locked(kLoad);
    if (command.empty()) {
        return no_command("load");
    }
    if (AmsError valid = validate_slot_index_locked(slot_index); !valid.success()) {
        return valid;
    }
    const auto i = static_cast<std::size_t>(slot_index);
    const std::string& group = slot_groups_[i];
    if (group.empty() || !IMoonrakerAPI::is_safe_gcode_param(group)) {
        return AmsErrorHelper::invalid_parameter("OpenAMS slot " + std::to_string(slot_index) +
                                                 " belongs to no usable filament group");
    }
    if (!slot_loadable_locked(slot_index)) {
        return AmsErrorHelper::slot_not_available(lane_noun(), slot_index);
    }
    // The manager's load leaves another slot's filament on the lane, so that goes first.
    const std::string& lane = slot_lanes_[i];
    const int loaded = lane.empty() ? -1 : loaded_slot_on_lane_locked(lane);
    if (loaded >= 0 && loaded != slot_index) {
        if (AmsError refused = unload_lane_gcode_locked(lane, plan.gcode); !refused.success()) {
            return refused;
        }
        plan.gcode += "\n";
    }
    plan.gcode += command + " GROUP=" + IMoonrakerAPI::gcode_param_value(group) +
                  " SLOT=" + std::to_string(remote_slot_ids_[i]);
    plan.action = AmsAction::LOADING;
    plan.target_slot = slot_index;
    plan.done_event = kEventLoadComplete;
    return AmsErrorHelper::success();
}

AmsError AmsBackendOpenAms::unload_lane_gcode_locked(const std::string& lane,
                                                     std::string& gcode) const {
    const std::string command = command_locked(kUnload);
    if (command.empty()) {
        return no_command("unload");
    }
    if (lane.empty() || !IMoonrakerAPI::is_safe_gcode_param(lane)) {
        return AmsErrorHelper::invalid_parameter("OpenAMS unload: no usable lane");
    }
    gcode = command + " FPS=" + IMoonrakerAPI::gcode_param_value(lane);
    return AmsErrorHelper::success();
}

AmsError AmsBackendOpenAms::plan_unload_locked(int slot_index, JobPlan& plan) const {
    if (AmsError accepts = manager_accepts_locked(); !accepts.success()) {
        return accepts;
    }
    // The named slot, else the active one, else the only one loaded.
    std::string lane = loaded_lane_of_slot_locked(slot_index);
    if (lane.empty()) {
        slot_index = system_info_.current_slot;
        lane = loaded_lane_of_slot_locked(slot_index);
    }
    if (lane.empty() && loaded_lane_count_locked() == 1) {
        const auto loaded = std::find_if(lane_loaded_slots_.begin(), lane_loaded_slots_.end(),
                                         [](int slot) { return slot >= 0; });
        if (loaded != lane_loaded_slots_.end()) {
            slot_index = *loaded;
            lane = loaded_lane_of_slot_locked(slot_index);
        }
    }
    plan.action = AmsAction::UNLOADING;
    plan.target_slot = slot_index;
    plan.done_event = kEventUnloadComplete;
    return unload_lane_gcode_locked(lane, plan.gcode);
}

AmsError AmsBackendOpenAms::plan_change_tool_locked(int tool_number, JobPlan& plan) const {
    if (AmsError accepts = manager_accepts_locked(); !accepts.success()) {
        return accepts;
    }
    const std::string name = "T" + std::to_string(tool_number);
    const auto group = std::find_if(groups_.begin(), groups_.end(),
                                    [&](const Group& g) { return g.name == name; });
    if (group == groups_.end() || group->slots.empty()) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    return plan_load_locked(serving_slot_locked(*group, system_info_), plan);
}

// Recovery

std::string AmsBackendOpenAms::clear_script_locked() const {
    std::string script;
    for (std::size_t u = 0; u < unit_faults_.size() && u < unit_oams_idx_.size(); ++u) {
        if (has_clearable(unit_faults_[u]) && unit_oams_idx_[u] >= 0) {
            script += "OAMS_CLEAR_FAULT OAMS=" + std::to_string(unit_oams_idx_[u]) + "\n";
        }
    }
    const std::string reset = command_locked(kReset);
    script += reset;
    if (reset.empty() && !script.empty()) {
        script.pop_back(); // the trailing newline
    }
    return script;
}

void AmsBackendOpenAms::refresh_translated_texts() {
    std::lock_guard<std::mutex> lock(mutex_);
    apply_unit_faults(system_info_.units, unit_faults_);
    // A failed operation's text is Klipper's own and stays as it is.
    if (job_.failure().empty() && !system_info_.operation_detail.empty()) {
        system_info_.operation_detail = fault_detail_locked();
    }
}

std::string AmsBackendOpenAms::fault_detail_locked() const {
    std::string detail;
    for (std::size_t u = 0; u < unit_faults_.size() && u < system_info_.units.size(); ++u) {
        for (const UnitFault& fault : unit_faults_[u]) {
            if (!detail.empty()) {
                detail += "; ";
            }
            const AmsUnit& unit = system_info_.units[u];
            detail += (unit.display_name.empty() ? unit.name : unit.display_name) + ": " +
                      describe_fault(fault.code, fault.text);
        }
    }
    return detail;
}

std::optional<helix::ErrorEvent> AmsBackendOpenAms::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string detail = fault_detail_locked();
    if (detail.empty()) {
        return std::nullopt;
    }
    std::vector<helix::RecoveryAction> actions;
    const std::string script = clear_script_locked();
    if (!script.empty()) {
        actions.push_back({lv_tr("Reset"), script, "openams::clear_fault", "primary"});
    } else {
        // Without an action the dialog has no button to close it; an empty gcode
        // only dismisses.
        actions.push_back({lv_tr("OK"), "", "openams::dismiss", ""});
    }
    return helix::make_ams_fault_event(helix::ErrorSource::OPENAMS, lv_tr("Filament System Error"),
                                       detail, std::move(actions));
}

AmsError AmsBackendOpenAms::clear_fault(int slot_index) {
    std::string script;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Only a latched unit fault is cleared from here; lane errors stay with Reset.
        if (std::any_of(unit_faults_.begin(), unit_faults_.end(), has_clearable)) {
            script = clear_script_locked();
        }
    }
    AmsError cleared = AmsEngineBackend::clear_fault(slot_index);
    return script.empty() ? cleared : execute_gcode(script);
}

// Dryer

const DryerInfo* AmsBackendOpenAms::dryer_locked(int unit) const {
    const auto u = static_cast<std::size_t>(unit);
    return unit >= 0 && u < unit_dryers_.size() && unit_dryers_[u].offered ? &unit_dryers_[u].info
                                                                           : nullptr;
}

AmsError AmsBackendOpenAms::dryer_start_gcode_locked(const DryingRequest& request,
                                                     std::string& gcode) const {
    const auto u = static_cast<std::size_t>(request.unit);
    if (unit_oams_idx_[u] < 0) {
        return AmsErrorHelper::not_supported("Dryer");
    }
    const UnitDryer& dryer = unit_dryers_[u];
    if (!dryer.can_start) {
        return AmsError(AmsResult::WRONG_STATE, "Dryer is not accepting a start",
                        lv_tr("Dryer already running"),
                        lv_tr("Stop the running cycle before starting another"));
    }
    const auto& slots = system_info_.units[u].slots;
    if (dryer.requires_unloaded && std::any_of(slots.begin(), slots.end(), [](const SlotInfo& s) {
            return s.status == SlotStatus::LOADED;
        })) {
        return AmsError(AmsResult::WRONG_STATE, "Dryer needs every bay of this unit unloaded",
                        lv_tr("Unload this unit first"),
                        lv_tr("This dryer cannot run while filament from the unit is loaded"));
    }
    gcode = fmt::format("OAMS_DRYER_START OAMS={} TARGET={:g} DURATION={}", unit_oams_idx_[u],
                        request.temp_c, request.duration_min * 60);
    return AmsErrorHelper::success();
}

AmsError AmsBackendOpenAms::dryer_stop_gcode_locked(int unit, std::string& gcode) const {
    const auto u = static_cast<std::size_t>(unit);
    if (unit_oams_idx_[u] < 0) {
        return AmsErrorHelper::not_supported("Dryer");
    }
    if (!unit_dryers_[u].can_stop) {
        return AmsError(AmsResult::WRONG_STATE, "Dryer is not accepting a stop",
                        lv_tr("Dryer is not running"), lv_tr("There is no cycle to stop"));
    }
    gcode = fmt::format("OAMS_DRYER_STOP OAMS={}", unit_oams_idx_[u]);
    return AmsErrorHelper::success();
}

// Slot identity

void AmsBackendOpenAms::query_component_status() {
    if (!client_) {
        return;
    }
    if (!spoolman_component_) {
        component_probe_out_ = true;
    }
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "server.openams_spoolman.status", json::object(),
        [this, token](const json& response) {
            const json* result = json_util::find_member(response, "result");
            json status = result ? *result : response;
            token.defer("AmsBackendOpenAms::component_status",
                        [this, status]() { adopt_component_status(status); });
        },
        [this, token](const MoonrakerError&) {
            // No component: the records already read describe slots after all.
            token.defer("AmsBackendOpenAms::no_component", [this]() {
                if (component_probe_out_.exchange(false) && !spoolman_component_) {
                    reread_lane_records();
                    emit_event(EVENT_STATE_CHANGED);
                }
            });
        },
        0, /*silent=*/true);
}

void AmsBackendOpenAms::adopt_component_status(const json& status) {
    const bool first = !spoolman_component_.exchange(true);
    component_probe_out_ = false;
    const json* bays = object_member(status, "bays");
    std::vector<std::pair<int, std::string>> slots;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& unit : system_info_.units) {
            for (int i = 0; i < unit.slot_count; ++i) {
                const SlotInfo* slot = unit.get_slot(i);
                if (slot) {
                    slots.emplace_back(unit.first_slot_global_index + i,
                                       unit.display_name + "-" + std::to_string(slot->slot_index));
                }
            }
        }
    }
    for (const auto& [slot_index, key] : slots) {
        const helix::ams::LaneId lane = lane_id(slot_index);
        // The component's lane_data is per tool, so no record describes a bay.
        if (first) {
            helix::ams::drop_lane_source(lane, helix::ams::ObservationSource::Record);
        }
        const json* bay = bays ? object_member(*bays, key.c_str()) : nullptr;
        helix::ams::Observation firmware(helix::ams::ObservationSource::Firmware);
        if (bay) {
            if (const auto id = bay->find("spool_id");
                id != bay->end() && id->is_number_integer() && id->get<int>() > 0) {
                firmware.spoolman_id = id->get<int>();
            }
            if (const json* spool = object_member(*bay, "spool")) {
                if (std::string m = string_member(*spool, "material"); !m.empty()) {
                    firmware.material = std::move(m);
                }
                if (std::string v = string_member(*spool, "vendor"); !v.empty()) {
                    firmware.brand = std::move(v);
                }
                const auto color = helix::ams::read_lane_color(string_member(*spool, "color_hex"));
                if (color.kind == helix::ams::ColorReadingKind::Observed) {
                    firmware.color_rgb = color.rgb;
                }
                if (const auto g = spool->find("remaining_g");
                    g != spool->end() && g->is_number()) {
                    firmware.remaining_weight_g = g->get<float>();
                }
                if (const auto g = helix::json_util::read_field<float>(*spool, "initial_g")) {
                    firmware.total_weight_g = *g;
                }
            }
        }
        helix::ams::ingest(lane, firmware);
        repaint_slot_from_lane(slot_index);
    }
    emit_event(EVENT_STATE_CHANGED);
}

std::string AmsBackendOpenAms::clear_spool_refusal(int /*slot_index*/) const {
    return spoolman_component_ ? lv_tr("OpenAMS manages this spool's link") : std::string();
}

helix::ams::EditPlan AmsBackendOpenAms::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                         const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    if (!spoolman_component_) {
        return plan;
    }
    // The component keeps a bay's spool in Spoolman and takes only what its edit
    // endpoint names; anything else would have nowhere to live.
    plan.record = false;
    if (edited.spool_name != before.spool_name || edited.color_name != before.color_name ||
        edited.catalog_id != before.catalog_id || spool_link_of(edited) != spool_link_of(before)) {
        plan.refusal = AmsError(AmsResult::NOT_SUPPORTED,
                                "openams_spoolman takes material, color, vendor and weights only",
                                lv_tr("OpenAMS keeps this spool in Spoolman, which takes only "
                                      "material, color, brand and weight here"),
                                lv_tr("Change the name or the linked spool in Spoolman."));
        return plan;
    }
    json params = json::object();
    if (!edited.material.empty() && edited.material != before.material) {
        params["material"] = edited.material;
    }
    if (helix::ams::is_declarable_color(edited.color_rgb) && edited.color_rgb != before.color_rgb) {
        params["color_hex"] = fmt::format("{:06x}", edited.color_rgb & 0xFFFFFF);
    }
    if (!edited.brand.empty() && edited.brand != before.brand) {
        params["vendor"] = edited.brand;
    }
    if (edited.remaining_weight_g >= 0 && edited.remaining_weight_g != before.remaining_weight_g) {
        params["remaining_weight"] = edited.remaining_weight_g;
    }
    if (edited.total_weight_g > 0 && edited.total_weight_g != before.total_weight_g) {
        params["initial_weight"] = edited.total_weight_g;
    }
    const AmsUnit* unit = system_info_.get_unit_for_slot(slot_index);
    if (!params.empty() && unit) {
        // The manager's unit name is display_name here; name is the numeric id.
        params["unit"] = unit->display_name;
        params["bay"] = before.slot_index;
        plan.command = params.dump();
    }
    return plan;
}

AmsError AmsBackendOpenAms::send_edit(int slot_index, const std::string& command,
                                      helix::SharedCallback<void(const MoonrakerError&)> refused) {
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "server.openams_spoolman.edit", json::parse(command, nullptr, false),
        [this, token, slot_index](const json&) {
            // The status that follows is the echo. The answer stands for what it does
            // not restate (a weight it rounds, a vendor it normalizes).
            token.defer("AmsBackendOpenAms::edit_accepted", [this, slot_index]() {
                helix::ams::acknowledge_pending(lane_id(slot_index));
                query_component_status();
            });
        },
        [token, refused](const MoonrakerError& err) {
            token.defer("AmsBackendOpenAms::edit_refused", [refused, err]() { refused(err); });
        },
        0, /*silent=*/true);
    return AmsErrorHelper::success();
}

void AmsBackendOpenAms::persist_slot_weight(int slot_index, float remaining_weight_g,
                                            float total_weight_g) {
    if (!spoolman_component_) {
        AmsEngineBackend::persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
    }
}

void AmsBackendOpenAms::persist_external_identity_impl(int slot_index,
                                                       const helix::ams::Observation& spoolman) {
    if (!spoolman_component_) {
        AmsEngineBackend::persist_external_identity_impl(slot_index, spoolman);
    }
}

void AmsBackendOpenAms::clear_slot_override(int slot_index) {
    if (spoolman_component_) {
        spdlog::info("{} Clear of slot {} skipped: openams_spoolman owns the link",
                     backend_log_tag(), slot_index);
        return;
    }
    AmsEngineBackend::clear_slot_override(slot_index);
}

// Tool mapping

AmsError AmsBackendOpenAms::can_set_tool_mapping(int /*tool_number*/, int /*slot_index*/) const {
    return AmsErrorHelper::not_supported("OpenAMS tool mapping");
}

helix::FirmwareRouting AmsBackendOpenAms::firmware_default_routing() const {
    return helix::FirmwareRouting::from_table(get_tool_mapping());
}

helix::printer::EndlessSpoolCapabilities AmsBackendOpenAms::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;
    // No groups reported yet (manager not ready, or API unsupported): the
    // base defaults, Unsupported and nothing enabled.
    if (!system_info_.endless_spool_groups_reported) {
        return {};
    }
    return {.availability = EndlessSpoolAvailability::Available,
            .enabled = system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On
                                                          : EndlessSpoolEnabled::Off,
            .editability = EndlessSpoolEditability::ReadOnly,
            .restriction = EndlessSpoolRestriction::FirmwareManaged};
}

helix::printer::EndlessSpoolConfig AmsBackendOpenAms::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return helix::printer::endless_spool_config_from_groups(system_info_.endless_spool_group_ids);
}

} // namespace helix
