// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What went wrong and how it is cleared: fault events, strands no lane owns, lane errors, lane
// resets.

#include "ams_backend_afc_internal.h"
#include "ams_fault_event.h"
#include "core/observer_factory.h"
#include "core/text_io.h"
#include "fault_path_position.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

using namespace ams_backend_afc_detail;

AmsError AmsBackendAfc::clear_message_queue() {
    // AFC goes on reporting its message until AFC_CLEAR_MESSAGE, and the dialog would come back
    // (#497). A failure here is harmless: older AFC may lack the command.
    spdlog::debug("[AMS AFC] Clearing AFC message queue");
    return execute_gcode("AFC_CLEAR_MESSAGE");
}

AmsError AmsBackendAfc::clear_fault(int slot_index) {
    // AFC has no per-lane fault clear; both commands are system-scoped.
    (void)slot_index;
    std::vector<std::string> errored_lanes;

    bool cleared_ours = false;
    bool afc_faulted = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        drop_waiting_ejects_locked();
        // One clear pops one entry of AFC's queue, so it is cleared until it reports empty.
        message_drain_budget_ = kMessageDrainMaxClears;
        message_drain_pending_ = false;
        // With the queue already empty no later frame carries `message`, so nothing would end the
        // drain but this clock.
        message_drain_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(5);

        for (int i = 0; i < slots_.slot_count(); ++i) {
            const auto* entry = slots_.get(i);
            if (entry && entry->info.error.has_value()) {
                errored_lanes.push_back(slots_.name_of(i));
            }
        }
        afc_faulted = error_state_ || !last_seen_message_.empty() || !errored_lanes.empty() ||
                      job_.failure().empty() || job_.stuck();
        if (!job_.failure().empty()) {
            clear_failure_locked();
            cleared_ours = true;
        }
        if (!afc_faulted) {
            message_drain_budget_ = 0;
        }
    }
    if (cleared_ours) {
        emit_event(EVENT_STATE_CHANGED);
    }
    // A command Klipper refused left AFC with nothing to clear.
    if (!afc_faulted) {
        return AmsErrorHelper::success();
    }

    // Not through cancel(), which does nothing while AFC is idle: a message outlives the state it
    // came with, and AFC_RESET leaves it.
    spdlog::info("[AMS AFC] Clearing fault (draining message queue, max {} clears)",
                 kMessageDrainMaxClears);
    // RESET_FAILURE leaves every lane's status alone, so the lane errors it clears are retired once
    // AFC accepts it.
    auto token = lifetime_.token();
    AmsError failure_reset = execute_gcode_notify(
        "RESET_FAILURE", lv_tr("AFC failure reset complete"), lv_tr("AFC failure reset failed"),
        [this, token, errored_lanes]() {
            token.defer("AmsBackendAfc::fault_cleared",
                        [this, errored_lanes]() { acknowledge_lane_errors(errored_lanes); });
        });
    AmsError message_clear = clear_message_queue();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (message_drain_budget_ > 0) {
            --message_drain_budget_;
        }
    }
    return failure_reset.success() ? message_clear : failure_reset;
}

void AmsBackendAfc::maybe_drain_message_queue() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!message_drain_pending_ || message_drain_budget_ <= 0) {
            return;
        }
        // The one place a drain that found the queue empty ends: AFC then never sends `message`
        // again, and a later, unrelated error must not be popped.
        if (std::chrono::steady_clock::now() > message_drain_deadline_) {
            message_drain_budget_ = 0;
            message_drain_pending_ = false;
            return;
        }
        message_drain_pending_ = false;
        --message_drain_budget_;
        if (message_drain_budget_ == 0) {
            // The last clear: what is still queued stays on screen, and this line is its only
            // trace.
            spdlog::warn("[AMS AFC] Message drain reached its {}-clear cap; sending the "
                         "last clear and stopping",
                         kMessageDrainMaxClears);
        }
    }

    spdlog::debug("[AMS AFC] Draining next queued message");
    clear_message_queue();
}

std::vector<helix::RecoveryAction> AmsBackendAfc::build_recovery_actions() const {
    // Caller holds mutex_.
    return recovery_actions_for_lane(current_lane_name_);
}

std::vector<helix::RecoveryAction>
AmsBackendAfc::recovery_actions_for_lane(const std::string& lane) const {
    // Caller holds mutex_.
    std::vector<helix::RecoveryAction> actions;

    // Resume after the user clears the jam (always offered). Resuming a paused
    // print extrudes on the next move, so it needs the hotend up.
    actions.push_back({lv_tr("Resume"), "RESUME", "afc::resume", "primary",
                       /*needs_hot_nozzle=*/true});

    const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked(lane);
    const bool toolhead_loaded =
        (head != nullptr && (head->tool_start || head->tool_end)) || system_info_.filament_loaded;
    if (toolhead_loaded) {
        // Out of the toolhead first. Cold, the filament snaps or leaves its plug behind.
        actions.push_back({lv_tr("Unload"), "TOOL_UNLOAD", "afc::tool_unload", "",
                           /*needs_hot_nozzle=*/true});
    } else if (!lane.empty()) {
        // Empty toolhead but a lane is selected — eject that lane. Lane to spool
        // only; the filament never reaches the nozzle, so no heat is required.
        actions.push_back({lv_tr("Eject"), "LANE_UNLOAD LANE=" + lane, "afc::lane_unload", ""});
    }

    // Reset/re-prep all lanes (last resort). Re-prep runs the lane motors up to
    // the hub, not through the toolhead.
    actions.push_back({lv_tr("Recover"), "AFC_RESET", "afc::reset", "danger"});
    return actions;
}

namespace {

/// AFC.py TOOL_LOAD's refusal when the hub sensor reads filament, after the lane name.
constexpr const char* kHubNotClearText = "Hub not clear when trying to load";

/// AFC lane status words that place a lane's filament out on the shared path, past
/// its own lane (AFC_lane.py AFCLaneState).
bool status_on_shared_path(const std::string& status) {
    return status == "Tooled" || status == "Tool Loaded" || status == "Tool Loading" ||
           status == "Tool Unloading" || status == "HUB Loading";
}

bool is_direct_route(const std::string& hub) {
    return hub.empty() || hub == "direct" || hub == "direct_load";
}

} // namespace

int AmsBackendAfc::hub_lane_blocking_locked(const std::string& loading_lane) const {
    // Caller holds mutex_.
    const auto route = lane_hub_routing_.find(loading_lane);
    if (route == lane_hub_routing_.end() || is_direct_route(route->second)) {
        return -1;
    }
    std::vector<std::string> others;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const std::string name = slots_.name_of(i);
        const auto r = lane_hub_routing_.find(name);
        if (name != loading_lane && r != lane_hub_routing_.end() && r->second == route->second) {
            others.push_back(name);
        }
    }
    // Live status first: the lane AFC holds in the toolhead, or whose status word
    // puts it on the shared path. Two such lanes contradict each other.
    std::vector<std::string> live;
    for (const auto& lane : others) {
        const auto sensors = lane_sensors_.find(lane);
        const bool on_path =
            lane == toolhead_lane_ ||
            (sensors != lane_sensors_.end() && status_on_shared_path(sensors->second.status));
        if (on_path) {
            live.push_back(lane);
        }
    }
    if (live.size() > 1) {
        return -1;
    }
    if (live.size() == 1) {
        return slots_.index_of(live.front());
    }
    // Nothing live says: the lane the toolhead last let go of, which a toolchange
    // unloads back through the hub. Any load that finishes clears it.
    if (std::find(others.begin(), others.end(), previous_toolhead_lane_) != others.end()) {
        return slots_.index_of(previous_toolhead_lane_);
    }
    return -1;
}

std::optional<helix::ErrorEvent>
AmsBackendAfc::hub_blocked_event_locked(const std::string& detail) const {
    // Caller holds mutex_.
    if (!helix::text_io::contains_ignore_case(detail, kHubNotClearText)) {
        return std::nullopt;
    }
    const std::string loading = lane_named_by_locked(detail);
    const int loading_slot = slots_.index_of(loading);
    if (loading_slot < 0) {
        return std::nullopt;
    }
    const int hub_slot = hub_lane_blocking_locked(loading);
    const std::string hub_lane = hub_slot >= 0 ? slots_.name_of(hub_slot) : std::string{};

    const std::string body =
        hub_slot >= 0
            ? fmt::format(
                  fmt::runtime(lv_tr("{} couldn't load: {}'s filament is still in the hub.")),
                  loading, hub_lane)
            : fmt::format(fmt::runtime(lv_tr("{} couldn't load: filament is still in the hub.")),
                          loading);

    std::vector<helix::RecoveryAction> actions;
    // AFC's own instruction for this fault: load the lane with its tool macro, then resume. Two
    // steps, because a load AFC fails answers OK and a RESUME behind it would print with nothing
    // loaded. The load pushes filament to the nozzle, so it needs heat.
    const int tool = slots_.tool_for_slot(loading_slot);
    helix::RecoveryAction load;
    load.label = tool >= 0 ? fmt::format(fmt::runtime(lv_tr("Load T{}")), tool)
                           : fmt::format(fmt::runtime(lv_tr("Load {}")), loading);
    // HEAD_LABEL_OK: AFC's T<n> is the lane's own load macro (its map), as AFC's text names it
    load.gcode = tool >= 0 ? "T" + std::to_string(tool) : "CHANGE_TOOL LANE=" + loading;
    load.log_tag = "afc::load_lane";
    load.style = "primary";
    load.needs_hot_nozzle = true;
    load.requires_paused = true;
    load.waits_for_clear_hub = true;
    load.resume_after_load_lane = loading_slot;
    actions.push_back(std::move(load));
    if (hub_slot >= 0) {
        // Lane to spool only: no heat.
        actions.push_back({fmt::format(fmt::runtime(lv_tr("Eject {}")), hub_lane),
                           "LANE_UNLOAD LANE=" + hub_lane, "afc::lane_unload", ""});
    }
    actions.push_back({lv_tr("Recover"), "AFC_RESET", "afc::reset", "danger"});

    helix::ErrorEvent e = helix::make_ams_fault_event(
        helix::ErrorSource::AFC, lv_tr("Filament System Error"), body, std::move(actions));
    e.raw_detail = detail;
    e.hub_blocked = helix::HubBlockedLoad{
        loading_slot, hub_slot, hub_lane,
        fmt::format(fmt::runtime(lv_tr("The hub is clear. {} can load now.")), loading)};
    return e;
}

std::optional<helix::ErrorEvent> AmsBackendAfc::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fault_event_locked(std::string(), current_lane_name_);
}

std::optional<helix::ErrorEvent>
AmsBackendAfc::current_error_with_cause(const std::string& cause) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string lane = current_lane_name_;
    if (lane.empty()) {
        lane = lane_named_by_locked(cause);
    }
    return fault_event_locked(cause, lane);
}

std::optional<helix::ErrorEvent> AmsBackendAfc::fault_event_locked(const std::string& cause,
                                                                   const std::string& lane) const {
    // AFC sets error_state and State.ERROR together, so this is true for every error of AFC's. An
    // error of our own (an action past its budget, a script Klipper refused) has no recovery AFC
    // would agree to and keeps its toast.
    if (!error_state_) {
        return std::nullopt;
    }

    if (auto hub_blocked = hub_blocked_event_locked(
            !cause.empty()
                ? cause
                : (last_message_type_ == "error" ? last_seen_message_ : std::string{}))) {
        return hub_blocked;
    }

    helix::ErrorEvent e =
        helix::make_ams_fault_event(helix::ErrorSource::AFC, lv_tr("Filament System Error"),
                                    /*detail=*/"", recovery_actions_for_lane(lane));
    if (!cause.empty()) {
        e.detail = cause;
        return e;
    }

    // AFC.message still holds a solved fault's text: RESET_FAILURE does not pop it. It counts only
    // while AFC types it as an error.
    if (last_message_type_ == "error" && !last_seen_message_.empty()) {
        e.detail = last_seen_message_;
    } else if (!system_info_.operation_detail.empty() &&
               system_info_.operation_detail != last_seen_message_) {
        // operation_detail may be that same message under another type.
        e.detail = lv_tr(system_info_.operation_detail.c_str());
    } else {
        e.detail = lv_tr("The filament system reported an error");
    }

    return e;
}

std::optional<helix::ErrorEvent>
AmsBackendAfc::classify_error(const std::string& raw_line,
                              const helix::ClassifyContext& ctx) const {
    if (!helix::is_bang_line(raw_line)) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    std::string detail = helix::strip_bang_prefix(raw_line);

    // 1) Toolhead jam / break (handle_toolhead_runout signature).
    const bool is_jam = helix::text_io::contains_ignore_case(detail, "tool_end") &&
                        (helix::text_io::contains_ignore_case(detail, "jam") ||
                         helix::text_io::contains_ignore_case(detail, "break") ||
                         helix::text_io::contains_ignore_case(detail, "runout detected"));
    if (is_jam) {
        return helix::make_ams_fault_event(helix::ErrorSource::AFC, lv_tr("Toolhead jam"), detail,
                                           build_recovery_actions());
    }

    // 2) A load the hub refused, during a print: its own wording and actions.
    if (ctx.is_paused) {
        if (auto hub_blocked = hub_blocked_event_locked(detail)) {
            return hub_blocked;
        }
    }

    // 3) Catch-all: any pausing !! while AFC is in an error state.
    if (ctx.is_paused && error_state_) {
        return helix::make_ams_fault_event(helix::ErrorSource::AFC, lv_tr("Filament System Error"),
                                           detail, build_recovery_actions());
    }

    // 4) Not an AFC-owned fault — let the generic classifier handle it.
    return std::nullopt;
}

bool AmsBackendAfc::idle_for_strand_fault_locked() const {
    // The same print check as the unclaimed-toolhead prompt: a job holding the machine owns
    // the path, and its own faults speak for it.
    const bool printing =
        api_ && job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
    return !printing && !error_state_ && !bypass_active_ &&
           system_info_.action == AmsAction::IDLE && !system_info_.hidden_operation;
}

bool AmsBackendAfc::toolhead_holds_unowned_strand_locked() const {
    return idle_for_strand_fault_locked() && toolhead_filament_unaccounted_locked();
}

std::string AmsBackendAfc::stranded_hub_locked() const {
    if (!idle_for_strand_fault_locked()) {
        return {};
    }
    auto seated = [this](const std::string& lane) {
        if (lane == toolhead_lane_)
            return true;
        for (const auto& [ext_name, ext] : extruder_sensors_) {
            if (ext.lane_loaded == lane)
                return true;
        }
        return false;
    };
    for (const auto& [hub, triggered] : hub_sensors_) {
        if (!triggered)
            continue;
        // Only a hub a lane loads through: a direct lane's routing names no hub.
        bool routed = false;
        bool owned = false;
        for (const auto& [lane, lane_hub] : lane_hub_routing_) {
            if (lane_hub != hub)
                continue;
            routed = true;
            owned = owned || seated(lane);
        }
        if (routed && !owned)
            return hub;
    }
    return {};
}

bool AmsBackendAfc::track_hub_strand_locked() {
    if (stranded_hub_locked().empty()) {
        hub_strand_since_.reset();
        return false;
    }
    if (hub_strand_since_)
        return false;
    hub_strand_since_ = std::chrono::steady_clock::now();
    return true;
}

void AmsBackendAfc::watch_print_lifecycle() {
    if (!api_ || !lv_is_initialized())
        return;
    auto& print = api_->printer_state().print_state();
    print_lifecycle_observer_ = helix::ui::observe_print_lifecycle(
        print.get_print_lifecycle_subject(), this,
        [](AmsBackendAfc* self, PrintState) { self->on_print_lifecycle_changed(); },
        print.get_static_subjects_lifetime());
}

void AmsBackendAfc::on_print_lifecycle_changed() {
    bool arm = false;
#if HELIX_HAS_AMS_STATISTICS
    bool print_ended = false;
#endif
    {
        std::lock_guard<std::mutex> lock(mutex_);
        arm = track_hub_strand_locked();
#if HELIX_HAS_AMS_STATISTICS
        const bool active =
            api_ && job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
        print_ended = job_was_active_ && !active;
        job_was_active_ = active;
#endif
    }
    if (arm)
        arm_hub_strand_timer();
#if HELIX_HAS_AMS_STATISTICS
    // A print's toolchanges and cuts are in afc_stats once it ends.
    if (print_ended)
        refresh_statistics();
#endif
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::arm_hub_strand_timer() {
    auto tok = lifetime_.token();
    tok.defer("AmsBackendAfc::arm_hub_strand_timer", [this]() {
        if (!lv_is_initialized())
            return;
        // A touch past the hold, so the read that follows sees it elapsed.
        hub_strand_timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                auto* self = static_cast<AmsBackendAfc*>(lv_timer_get_user_data(timer));
                self->hub_strand_timer_.reset();
                self->emit_event(EVENT_STATE_CHANGED);
            },
            static_cast<uint32_t>(kHubStrandHold.count() + 100), this));
        lv_timer_set_repeat_count(hub_strand_timer_.get(), 1);
    });
}

bool AmsBackendAfc::hub_holds_unowned_strand_locked() const {
    // Held, not a flash: filament crossing the sensor on insertion or a settle must not raise it.
    return !stranded_hub_locked().empty() && hub_strand_since_ &&
           std::chrono::steady_clock::now() - *hub_strand_since_ >= kHubStrandHold;
}

bool AmsBackendAfc::fault_concerns_carriage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return toolchanger_error_;
}

std::optional<bool> AmsBackendAfc::hub_holds_filament(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto route = lane_hub_routing_.find(slots_.name_of(slot_index));
    if (route == lane_hub_routing_.end() || is_direct_route(route->second)) {
        return std::nullopt;
    }
    const auto hub = hub_sensors_.find(route->second);
    if (hub == hub_sensors_.end()) {
        return std::nullopt;
    }
    return hub->second;
}

bool AmsBackendAfc::can_recover_lane_position(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);

    // AFC_LANE_RESET retracts from the bowden to the hub, so the hub must be occupied and the
    // toolhead free. This check is stricter than AFC's own, and up to v1.2.0 AFC's logs and then
    // retracts anyway, with the extruder still gripping (AFCProject/AFC-Klipper-Add-On#803). Keep
    // it. FILAMENT_BACKEND_AFC.md § "Fault Clear vs Lane-Position Recovery".
    if (!toolhead_is_free_unlocked()) {
        return false;
    }

    const std::string lane_name = slots_.name_of(slot_index);
    if (lane_name.empty()) {
        return false;
    }

    auto route = lane_hub_routing_.find(lane_name);
    if (route == lane_hub_routing_.end() || route->second.empty() || route->second == "direct") {
        // No hub in this lane's path — nothing to retract to.
        return false;
    }

    // The hub's own state: a lane's loaded_to_hub is latched at prep.
    auto hub = hub_sensors_.find(route->second);
    const bool hub_occupied = hub != hub_sensors_.end() && hub->second;
    if (!hub_occupied) {
        return false;
    }

    // The lane's load switch must be triggered (#1187). AFC starts with a 50 mm retract before it
    // checks, so on a lane already behind its switch, as a failed reset leaves it, each try drags
    // the filament further out of its gears.
    const helix::printer::SlotEntry* entry = slots_.get(slot_index);
    if (!entry || !lane_sensors_for(entry->backend_name).load) {
        return false;
    }

    // The hub's sensor is shared, so only the lane AFC names is offered (#1182). With none named
    // the sidebar's Reset runs AFC's own picker.
    return lane_name == active_load_lane_ && recovery_attribution_valid_unlocked();
}

bool AmsBackendAfc::toolhead_is_free_unlocked() const {
    // Three signals, each of which can hold where the others were lost. 1. The toolhead sensors,
    // every head's.
    if (toolhead_sensor_reads_locked()) {
        return false;
    }

    // 2. AFC.current, which AFC's own guard reads.
    if (!toolhead_lane_.empty()) {
        return false;
    }

    // 3. A lane's tool_loaded, which AFC saves: it outlives a restart that leaves AFC.current null.
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const helix::printer::SlotEntry* entry = slots_.get(i);
        if (entry && entry->info.status == SlotStatus::LOADED) {
            return false;
        }
    }

    return true;
}

std::optional<bool> AmsBackendAfc::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return toolhead_filament_unaccounted_locked();
}

bool AmsBackendAfc::toolhead_sensor_reads_locked() const {
    return std::any_of(extruder_sensors_.begin(), extruder_sensors_.end(), [](const auto& entry) {
        return entry.second.tool_start || entry.second.tool_end;
    });
}

bool AmsBackendAfc::toolhead_filament_unaccounted_locked() const {
    // The same three signals for another question: filament is there and nothing claims it. (1) The
    // sensors say it is there...
    if (!toolhead_sensor_reads_locked()) {
        return false; // hardware without sensors reports both false — no false positive
    }
    // Bypass on: the filament at the head is the bypass spool's.
    if (bypass_active_) {
        return false;
    }
    // (2) AFC.current names the seated lane -> accounted
    if (!toolhead_lane_.empty()) {
        return false;
    }
    // (3) any per-extruder lane_loaded names a lane -> accounted
    for (const auto& [name, s] : extruder_sensors_) {
        if (!s.lane_loaded.empty()) {
            return false;
        }
    }
    // (4) any lane's persisted tool_loaded (SlotStatus::LOADED) -> accounted
    for (int i = 0; i < slots_.slot_count(); ++i) {
        if (const auto* entry = slots_.get(i); entry && entry->info.status == SlotStatus::LOADED) {
            return false;
        }
    }
    return true;
}

bool AmsBackendAfc::recovery_attribution_valid_unlocked() const {
    // Whether AFC names a lane that exists. A change that failed leaves current_loading set, which
    // still names the right lane (lane_recovery_is_attributed() weighs that); a rename leaves a
    // name that is no lane.
    return !active_load_lane_.empty() && slots_.index_of(active_load_lane_) >= 0;
}

bool AmsBackendAfc::lane_recovery_is_attributed() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // Whether Recover outranks Eject in decide_unload_mode(). can_recover_lane_position() asks only
    // whether it may be offered. A failed change leaves its lane named until the next one that
    // succeeds; at IDLE the name is a leftover and must not take the Eject button away.
    if (system_info_.action == AmsAction::IDLE) {
        return false;
    }
    return recovery_attribution_valid_unlocked();
}

AmsError AmsBackendAfc::recover_lane_position(int slot_index) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
        }
    }

    // The success line comes before the script's reply, so it has been seen by then. The handler
    // touches only the shared flag and may outlive this backend.
    auto succeeded = std::make_shared<std::atomic<bool>>(false);
    std::string handler;
    if (client_) {
        static std::atomic<int> s_lane_reset_watch_seq{0};
        handler = "helix_afc_lane_reset_" + std::to_string(++s_lane_reset_watch_seq);
        client_->register_method_callback(
            "notify_gcode_response", handler, [succeeded, lane_name](const nlohmann::json& msg) {
                for_each_gcode_response_line(msg, [&](const std::string& line) {
                    if (is_lane_reset_success_line(line, lane_name)) {
                        succeeded->store(true);
                    }
                });
            });
    }
    auto unwatch = [client = client_, handler]() {
        if (client && !handler.empty()) {
            client->unregister_method_callback("notify_gcode_response", handler);
        }
    };

    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_reset_in_flight_ = lane_name;
        lane_reset_handler_ = handler;
    }
    spdlog::info("[AMS AFC] Resetting lane {}", lane_name);
    AmsError sent = execute_gcode(
        "AFC_LANE_RESET LANE=" + lane_name,
        [this, lane_name, succeeded, unwatch]() {
            unwatch();
            finish_lane_reset(lane_name, succeeded->load());
        },
        [this, lane_name, unwatch](const MoonrakerError&) {
            unwatch();
            finish_lane_reset(lane_name, false);
        },
        /*silent=*/true);
    return sent;
}

bool AmsBackendAfc::is_lane_reset_success_line(const std::string& line, const std::string& lane) {
    static constexpr std::string_view kSuffix = " reset to hub";
    const std::string_view text = strip_respond_info_prefix(line);
    return !lane.empty() && text.size() >= lane.size() + kSuffix.size() &&
           text.substr(0, lane.size()) == lane &&
           text.substr(lane.size(), kSuffix.size()) == kSuffix;
}

void AmsBackendAfc::on_stopping() {
    if (client_ && !lane_reset_handler_.empty()) {
        client_->unregister_method_callback("notify_gcode_response", lane_reset_handler_);
        lane_reset_handler_.clear();
    }
}

void AmsBackendAfc::acknowledge_lane_errors(const std::vector<std::string>& lanes) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& lane : lanes) {
            auto* entry = slots_.get_mut(slots_.index_of(lane));
            if (entry && entry->info.error.has_value()) {
                acknowledged_lane_errors_.insert(lane);
                entry->info.error.reset();
            }
        }
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::rearm_acknowledged_lanes_locked(const std::string& lane) {
    auto rearm = [this](const std::string& name) {
        if (auto* entry = slots_.get_mut(slots_.index_of(name))) {
            entry->info.error = lane_error_locked(name);
        }
    };
    if (acknowledged_lane_errors_.count(lane) != 0) {
        rearm(lane);
        acknowledged_lane_errors_.erase(lane);
        return;
    }
    if (lane.empty()) {
        for (const auto& name : acknowledged_lane_errors_) {
            rearm(name);
        }
        acknowledged_lane_errors_.clear();
    }
}

std::string AmsBackendAfc::lane_named_by_locked(const std::string& message) const {
    std::string first = message.substr(0, message.find_first_of(" ,:"));
    return slots_.index_of(first) >= 0 ? first : std::string();
}

SlotError AmsBackendAfc::lane_error_locked(const std::string& lane) const {
    SlotError err;
    err.message = last_seen_message_.empty() ? "Lane error" : last_seen_message_;
    err.severity = (last_message_type_ == "warning") ? SlotError::WARNING : SlotError::ERROR;
    std::vector<std::string> lanes;
    for (int i = 0; i < slots_.slot_count(); ++i)
        lanes.push_back(slots_.name_of(i));
    err.sensor =
        faultpath::lane_sensor_at(last_seen_message_, lane, lane == current_lane_name_, lanes);
    if (err.sensor == LaneSensor::PREP && !lane_has_prep_switch(unit_infos_, lane))
        err.sensor = LaneSensor::LOAD;
    return err;
}

void AmsBackendAfc::rederive_lane_sensors_locked() {
    for (int i = 0; i < slots_.slot_count(); ++i) {
        auto* entry = slots_.get_mut(i);
        if (!entry || !entry->info.error || entry->info.error->sensor != LaneSensor::NONE)
            continue;
        const SlotError now = lane_error_locked(slots_.name_of(i));
        if (now.sensor != LaneSensor::NONE)
            entry->info.error = now;
    }
}

void AmsBackendAfc::finish_lane_reset(const std::string& lane, bool reported_success) {
    int slot_index = -1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (lane_reset_in_flight_ == lane) {
            lane_reset_in_flight_.clear();
            lane_reset_handler_.clear();
        }
        if (!reported_success || !error_state_ || active_load_lane_ != lane) {
            spdlog::debug("[AMS AFC] Lane reset of {} settled: success={} error_state={} "
                          "current_lane='{}'",
                          lane, reported_success, error_state_, active_load_lane_);
            return;
        }
        slot_index = slots_.index_of(lane);
    }
    spdlog::info("[AMS AFC] Lane {} reset to hub; clearing the fault AFC still reports", lane);
    clear_fault(slot_index);
}

bool AmsBackendAfc::has_clearable_fault(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!lane_reset_in_flight_.empty()) {
        return false;
    }
    const std::string lane = slots_.name_of(slot_index);
    if (lane.empty()) {
        return false;
    }
    if (error_state_ && lane == active_load_lane_) {
        return true;
    }
    const auto* entry = slots_.get(slot_index);
    return entry && entry->info.error.has_value();
}

} // namespace helix
