// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AFC's status frames onto the lanes: its state, lanes, hubs, buffers, heads and tags.

#include "ace_slot_parse.h"
#include "action_prompt_manager.h"
#include "ams_backend_afc_internal.h"
#include "ams_bypass_policy.h"
#include "ams_status_json.h"
#include "core/error_reporting.h"
#include "core/update_queue.h"
#include "dryer_request.h"
#include "error_wording.h"
#include "fault_path_position.h"
#include "humidity_sensor_types.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "notice.h"
#include "system/afc_message_dedup.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace helix {

using namespace ams_backend_afc_detail;

std::optional<std::chrono::steady_clock::time_point>
AmsBackendAfc::prep_staging_ends_locked(const std::string& lane_name) const {
    const auto sensors = lane_sensors_.find(lane_name);
    if (sensors == lane_sensors_.end())
        return std::nullopt;
    const AfcLaneSensors& s = sensors->second;
    int slot = -1;
    // An ACE says what it does itself.
    if (ace_slot_of_locked(lane_name, slot) || !s.prep || s.load || s.status == "Error" ||
        !s.prep_since)
        return std::nullopt;
    return *s.prep_since + kPrepStagingWindow;
}

void AmsBackendAfc::arm_prep_staging_timer_locked() {
    const auto now = std::chrono::steady_clock::now();
    std::optional<std::chrono::steady_clock::time_point> next;
    for (const auto& [lane, sensors] : lane_sensors_) {
        const auto ends = prep_staging_ends_locked(lane);
        if (ends && *ends > now && (!next || *ends < *next))
            next = ends;
    }
    if (!next)
        return;
    // A touch past the window, so the refresh that follows sees it elapsed.
    const auto delay =
        std::chrono::duration_cast<std::chrono::milliseconds>(*next - now).count() + 100;
    auto tok = lifetime_.token();
    tok.defer("AmsBackendAfc::arm_prep_staging_timer", [this, delay]() {
        if (!lv_is_initialized())
            return;
        prep_staging_timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                auto* self = static_cast<AmsBackendAfc*>(lv_timer_get_user_data(timer));
                self->prep_staging_timer_.reset();
                bool changed = false;
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    changed = self->refresh_lane_motion_locked();
                    // Another lane's window may still be open.
                    self->arm_prep_staging_timer_locked();
                }
                if (changed)
                    self->emit_event(EVENT_STATE_CHANGED);
            },
            static_cast<uint32_t>(delay), this));
        lv_timer_set_repeat_count(prep_staging_timer_.get(), 1);
    });
}

void AmsBackendAfc::handle_status(const nlohmann::json& params) {
    bool state_changed = false;
    bool arm_strand_hold = false;
    std::string deferred_error_event; // Collect error event to emit outside lock

    // Read the whole frame before taking mutex_; only applying it needs the lock.
    const afc::StatusFrame frame = afc::parse_status_frame(params);

    {
        std::lock_guard<std::mutex> lock(mutex_);

        // AFC named the slot in this frame, so the scan for the first loaded lane must not: on a
        // toolchanger every lane is loaded.
        bool current_slot_set_by_afc_state = false;

        // AFC said in this frame that nothing is at the toolhead. Only apply_mount_state() reads
        // it, and it must not outlive the frame (#1229).
        bool afc_stated_unloaded = false;

        if (frame.afc) {
            apply_afc_state(*frame.afc, deferred_error_event, current_slot_set_by_afc_state,
                            afc_stated_unloaded);
            state_changed = true;
        }

        // Legacy: also check for lowercase "afc" (older AFC versions)
        if (frame.afc_legacy) {
            apply_afc_state(*frame.afc_legacy, deferred_error_event, current_slot_set_by_afc_state,
                            afc_stated_unloaded);
            state_changed = true;
        }

        // Learn the prefix this firmware publishes lanes under, then ask once for a whole lane
        // object: the subscription names its fields, so the keys that tell AFC's generation never
        // arrive in a frame.
        if (!feature_level_checked_ && lane_object_prefix_.empty() && frame.first_lane_key) {
            const std::string& k = *frame.first_lane_key;
            lane_object_prefix_ = k.rfind("AFC_stepper ", 0) == 0 ? "AFC_stepper " : "AFC_lane ";
            probe_feature_level(k);
        }

        // Before the lanes: whether one still belongs to a unit decides how its frame is read.
        for (auto& unit_info : unit_infos_) {
            if (auto it = frame.units.find(unit_info.klipper_key);
                lane_order_ && it != frame.units.end() && it->second.lanes) {
                unit_info.lanes = *it->second.lanes;
            }
        }

        // Parse AFC_stepper lane objects for sensor states
        // Keys like "AFC_stepper lane1", "AFC_stepper lane2", etc.
        bool lanes_updated = false;
        for (int i = 0; i < slots_.slot_count(); ++i) {
            std::string lane_name = slots_.name_of(i);
            if (auto it = frame.stepper_lanes.find(lane_name);
                it != frame.stepper_lanes.end() && !lane_released_locked(lane_name)) {
                apply_lane_status(i, lane_name, it->second);
                state_changed = true;
                lanes_updated = true;
            }
        }

        for (int i = 0; i < slots_.slot_count(); ++i) {
            std::string lane_name = slots_.name_of(i);
            if (auto it = frame.lane_lanes.find(lane_name);
                it != frame.lane_lanes.end() && !lane_released_locked(lane_name)) {
                apply_lane_status(i, lane_name, it->second);
                state_changed = true;
                lanes_updated = true;
            }
        }

        // This frame's lanes stated their own spools under the mapping it set up,
        // which is the moment a parked lane_data payload exists to wait for.
        if (lanes_updated && !firmware_mapped_lanes_.empty() && !lane_data_parking_closed_) {
            lane_data_parking_closed_ = true;
            pending_tool_lane_data_.reset();
        }

        // AFC publishes no filament_loaded, so the lanes say it.
        if (lanes_updated && slots_.is_initialized()) {
            bool any_loaded = false;
            int loaded_slot = -1;
            for (int i = 0; i < slots_.slot_count(); ++i) {
                const auto* entry = slots_.get(i);
                if (entry && entry->info.status == SlotStatus::LOADED) {
                    any_loaded = true;
                    loaded_slot = i;
                    break;
                }
            }
            // With a carriage every lane sits in its own head and apply_mount_state() alone decides
            // both.
            const bool carriage_machine = num_extruders_ > 1 || carriage_can_be_empty_;
            if (!carriage_machine) {
                system_info_.filament_loaded = any_loaded;
                // Only set current_slot as fallback when AFC state didn't provide
                // an authoritative value.
                if (!current_slot_set_by_afc_state) {
                    const int scanned = any_loaded ? loaded_slot : -1;
                    if (scanned != system_info_.current_slot) {
                        spdlog::debug("[AMS AFC] Reconciliation: current_slot={} (from lane scan, "
                                      "was {})",
                                      scanned, system_info_.current_slot);
                    }
                    system_info_.current_slot = scanned;
                }
            }
        }

        // Parse AFC_hub objects for hub sensor state
        // Keys like "AFC_hub Turtle_1"
        for (const auto& hub_name : hub_names_) {
            if (auto it = frame.hubs.find(hub_name); it != frame.hubs.end()) {
                apply_hub(hub_name, it->second);
                state_changed = true;
            }
        }

        if (apply_oams_environment(frame.environment)) {
            state_changed = true;
        }

        // An extruder's lane_loaded outranks the tool map below, so whether it moved the slot
        // matters.
        int slot_before_extruder = system_info_.current_slot;
        // The toolchanger is parsed after the extruders, so its state is read from the frame.
        // "error" says nothing about a swap.
        const bool swap_in_flight = frame.toolchanger && !frame.toolchanger->status.empty() &&
                                            frame.toolchanger->status != "error"
                                        ? frame.toolchanger->status == "changing"
                                        : system_info_.mount_state == MountState::CHANGING;
        bool extruder_set_active_slot = false;
        if (!extruder_names_.empty()) {
            for (const auto& ext_name : extruder_names_) {
                if (auto it = frame.extruders.find(ext_name); it != frame.extruders.end()) {
                    apply_extruder_object(ext_name, swap_in_flight, it->second);
                    state_changed = true;
                }
            }
        } else {
            // Backward compat: single extruder fallback
            if (auto it = frame.extruders.find("extruder"); it != frame.extruders.end()) {
                apply_extruder_object("extruder", swap_in_flight, it->second);
                state_changed = true;
            }
        }
        // If an active tool's extruder updated current_slot, don't let
        // reconciliation override it with the default tool_to_slot_map
        if (system_info_.current_slot != slot_before_extruder && system_info_.current_tool >= 0) {
            extruder_set_active_slot = true;
        }

        // Before anything that places a lane in a unit: units first, or every buffer of the first
        // frame lands on unit 0.
        const int slots_before_units =
            slots_.is_initialized() ? system_info_.present_slot_count() : -1;
        for (auto& unit_info : unit_infos_) {
            if (auto it = frame.units.find(unit_info.klipper_key); it != frame.units.end()) {
                apply_unit_object(unit_info, it->second);
                if (it->second.ace) {
                    apply_ace_unit(unit_info, *it->second.ace);
                }
                if (it->second.bambu) {
                    apply_bambu_unit(unit_info, *it->second.bambu);
                }
                if (it->second.cfs_lane_tags) {
                    for (const auto& [lane, tag] : *it->second.cfs_lane_tags) {
                        if (tag) {
                            cfs_lane_tags_[lane] = *tag;
                        } else {
                            cfs_lane_tags_.erase(lane);
                        }
                    }
                }
                state_changed = true;
            }
        }

        // The lane objects were applied above against the slots as they stood, so
        // the lanes a unit just brought in missed this frame's state.
        if (slots_before_units >= 0 && system_info_.present_slot_count() > slots_before_units) {
            schedule_roster_refresh_locked("a unit brought in new lanes");
        }

        if (frame.rfid_scan_lanes) {
            rfid_scan_lanes_ = *frame.rfid_scan_lanes;
        }

        for (const auto& [name, delta] : frame.switches) {
            AfcSwitch& sw = switches_[name];
            sw.answering = delta.answering.value_or(sw.answering);
            sw.calibrated = delta.calibrated.value_or(sw.calibrated);
            if (delta.outlets) {
                sw.outlets = *delta.outlets;
            }
            if (delta.lanes) {
                sw.lanes = *delta.lanes;
            }
        }

        // Topology also follows the lanes' hubs and the extruder count, and AFC re-sends no unit
        // when they change.
        if (unit_topology_stale_) {
            unit_topology_stale_ = false;
            refresh_all_unit_topologies();
            state_changed = true;
        }

        for (const auto& buf_name : buffer_names_) {
            if (auto it = frame.buffers.find(buf_name); it != frame.buffers.end()) {
                apply_buffer(buf_name, it->second);
                state_changed = true;
            }
        }

        // Klipper moves tool_number before AFC sends its own update.
        if (frame.toolchanger) {
            const afc::ToolchangerDelta& tc = *frame.toolchanger;
            if (tc.tool_number) {
                int tool_num = *tc.tool_number;
                if (tool_num != system_info_.current_tool) {
                    spdlog::debug("[AMS AFC] Toolchanger tool_number update: T{} (was T{})",
                                  tool_num, system_info_.current_tool);
                    system_info_.current_tool = tool_num;
                    state_changed = true;
                }
            }

            // Recorded here, acted on once at the end (#1229). Mid-change tool_number already names
            // the tool still in its dock.
            const MountState previous_mount = system_info_.mount_state;
            if (!tc.status.empty()) {
                toolchanger_error_ = tc.status == "error";
            }
            // Only "changing" is a swap. "uninitialized" and "initializing" follow every restart
            // with the carriage as it was left, and "error" says nothing about it.
            if (tc.status == "changing") {
                system_info_.mount_state = MountState::CHANGING;
                system_info_.mounted_tool = -1;
            } else if (tc.status == "error") {
                // keep mount_state and mounted_tool as they were
            } else if (system_info_.current_tool >= 0) {
                system_info_.mount_state = MountState::MOUNTED;
                system_info_.mounted_tool = system_info_.current_tool;
            } else {
                system_info_.mount_state = MountState::NONE;
                system_info_.mounted_tool = -1;
            }

            if (system_info_.mount_state != previous_mount) {
                spdlog::debug("[AMS AFC] Mount state: {} -> {} (tool T{})",
                              mount_state_to_string(previous_mount),
                              mount_state_to_string(system_info_.mount_state),
                              system_info_.mounted_tool);
                state_changed = true;
            }
        }

        // A swap can clear current_load for a moment while current_tool already names the new tool,
        // so the tool map decides. Not where an extruder named its own lane, and not during the
        // swap.
        if (!extruder_set_active_slot && !current_slot_set_by_afc_state &&
            system_info_.mount_state != MountState::CHANGING && slots_.is_initialized() &&
            system_info_.current_tool >= 0) {
            int tool = system_info_.current_tool;
            int slot = slots_.slot_for_tool(tool);
            if (slot >= 0 && slot < slots_.slot_count()) {
                if (system_info_.current_slot != slot) {
                    spdlog::debug("[AMS AFC] Tool changer reconciliation: T{} -> slot {} "
                                  "(was {})",
                                  tool, slot, system_info_.current_slot);
                }
                system_info_.current_slot = slot;
                system_info_.filament_loaded = true;
            }
        }

        // The lane scans above answer for lanes only, so they read an engaged
        // bypass as an empty toolhead.
        apply_bypass_to_system_info();
        // Filament the unit moves on its own reads from this frame's lanes and units together.
        lanes_seen_ = lanes_seen_ || slots_.slot_count() > 0;
        if (refresh_lane_motion_locked()) {
            state_changed = true;
        }

        // Last, so it overrides what the parsers above settled on (#1229).
        apply_mount_state(extruder_set_active_slot, afc_stated_unloaded);
        refresh_carriage_can_be_empty_locked();
        arm_strand_hold = track_hub_strand_locked();
        refresh_tag_readings_locked();
    }

    if (arm_strand_hold) {
        arm_hub_strand_timer();
    }

    if (!deferred_error_event.empty()) {
        emit_event(kEventError, deferred_error_event);
    }

    // Pop the next queued AFC message if a clear_fault() drain is in flight.
    // Must be outside the lock — clear_message_queue() sends gcode.
    maybe_drain_message_queue();

    if (state_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

AmsAction AmsBackendAfc::apply_state_string(const std::string& raw) {
    bool recognized = true;
    const AmsAction action = ams_action_from_string(raw, &recognized);
    system_info_.operation_detail = afc_state_detail(raw);
    last_raw_state_ = raw;
    if (!recognized && !raw.empty() && unknown_state_warned_.insert(raw).second) {
        spdlog::warn("[AMS AFC] Unrecognized current_state '{}', read as {}. AFC may have reworded "
                     "its states; update ams_action_from_string().",
                     raw, ams_action_to_string(action));
    }
    return action;
}

void AmsBackendAfc::report_afc_state_locked(std::optional<AmsAction> stated,
                                            const std::string& detail_before) {
    if (error_state_) {
        // CHANGE_TOOL returns on an error, and before v1.2.0 leaves next_lane set behind it.
        toolchange_in_progress_ = false;
    }
    AmsAction action = stated.value_or(job_.reported());
    if (ams_action_from_string(last_raw_state_) != AmsAction::IDLE) {
        toolchange_hold_since_.reset();
    } else if (toolchange_in_progress_ && ams_action_is_busy(job_.reported()) && !job_.stuck()) {
        if (!toolchange_hold_since_) {
            toolchange_hold_since_ = std::chrono::steady_clock::now();
        }
        action = job_.reported();
        // A message that came with the Idle is news; the Idle's own label is not.
        if (system_info_.operation_detail == afc_state_detail(last_raw_state_)) {
            system_info_.operation_detail = detail_before;
        }
    } else {
        action = AmsAction::IDLE;
        if (toolchange_hold_since_) {
            toolchange_hold_since_.reset();
            system_info_.operation_detail = afc_state_detail(last_raw_state_);
        }
    }

    // next_lane names the incoming lane for a whole change. A plain load names none, so it
    // keeps the one it was started for.
    int target_slot = -1;
    if (action != AmsAction::IDLE && action != AmsAction::ERROR) {
        target_slot = toolchange_in_progress_ && system_info_.next_slot >= 0
                          ? system_info_.next_slot
                          : job_.target_slot();
    }
    report_action_locked(action, target_slot, last_raw_state_);
}

void AmsBackendAfc::expire_action_locked() {
    if (!toolchange_hold_since_) {
        AmsEngineBackend::expire_action_locked();
        return;
    }
    // The gap a hold covers is a heater wait or a tool pickup.
    if (std::chrono::steady_clock::now() - *toolchange_hold_since_ <
        action_budget(AmsAction::HEATING)) {
        return;
    }
    spdlog::warn("[AMS AFC] Toolchange hold ran out; showing AFC's Idle");
    toolchange_hold_since_.reset();
    // A next_lane left set behind a change that ended must not hold the next load too.
    toolchange_in_progress_ = false;
    system_info_.operation_detail = afc_state_detail(last_raw_state_);
    report_action_locked(AmsAction::IDLE, -1, last_raw_state_);
}

std::chrono::seconds AmsBackendAfc::action_budget(AmsAction action) const {
    using std::chrono::seconds;
    switch (action) {
    case AmsAction::SELECTING: // every toolchanger state, so a whole tool change
    case AmsAction::HEATING:
        return seconds(300);
    case AmsAction::PURGING:
        return seconds(240);
    case AmsAction::LOADING:
    case AmsAction::UNLOADING:
        return seconds(180);
    default:
        return seconds(120);
    }
}

void AmsBackendAfc::apply_afc_state(const afc::StateDelta& afc, std::string& deferred_error_event,
                                    bool& current_slot_set_by_afc_state,
                                    bool& afc_stated_unloaded) {
    const std::string detail_at_frame_start = system_info_.operation_detail;
    const int extruders_at_frame_start = num_extruders_;

    // Informational: AFC_VERSION is bumped by hand and has sat still through a release. Nothing may
    // depend on it.
    if (afc.version && *afc.version != afc_version_) {
        afc_version_ = *afc.version;
        system_info_.version = *afc.version;
        spdlog::info("[AMS AFC] AFC version from status: {} (informational; capabilities "
                     "are feature-detected)",
                     *afc.version);
    }

    const std::string& loaded_lane = afc.loaded_lane;

    // A frame that leaves the key out leaves the lane as it was; null clears it.
    if (afc.mentions_lane || afc.mentions_load) {
        active_load_lane_ = loaded_lane;
    }

    // current_load is what the extruder grips; current_lane the lane a change is working on,
    // cleared only when it succeeds. Attribution wants the second, "is the toolhead free" only the
    // first.
    if (afc.mentions_load) {
        std::string now = afc.current_load.value_or("");
        if (!now.empty()) {
            // A load finished: whatever an earlier unload left in the hub went through.
            previous_toolhead_lane_.clear();
        } else if (!toolhead_lane_.empty()) {
            previous_toolhead_lane_ = toolhead_lane_;
        }
        toolhead_lane_ = std::move(now);
    }

    // current_load alone: a load that failed leaves current_lane set with nothing loaded.
    const std::string stated_load =
        afc.mentions_load ? afc.current_load.value_or("") : std::string{};
    if (!stated_load.empty()) {
        int slot_index = slots_.index_of(stated_load);
        if (slot_index >= 0) {
            system_info_.current_slot = slot_index;
            current_slot_set_by_afc_state = true;
            int mapped = slots_.tool_for_slot(slot_index);
            if (mapped >= 0) {
                system_info_.current_tool = mapped;
                spdlog::trace("[AMS AFC] Derived current_tool T{} from slot {}", mapped,
                              slot_index);
            }
            spdlog::debug("[AMS AFC] Current load: '{}' (slot {})", stated_load,
                          system_info_.current_slot);
        } else {
            spdlog::warn("[AMS AFC] Current load '{}' not found in slot registry ({} slots) "
                         "— toolhead loaded state will not display correctly",
                         stated_load, slots_.slot_count());
        }
    }

    // AFC publishes neither filament_loaded nor current_tool.
    if (!stated_load.empty()) {
        system_info_.filament_loaded = true;
        spdlog::debug("[AMS AFC] Filament loaded=true (current_load='{}')", stated_load);
    } else if (afc.mentions_load) {
        system_info_.filament_loaded = false;
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
        current_slot_set_by_afc_state = true;
        // The carriage decides which tool is current, not that it holds filament.
        afc_stated_unloaded = true;
        spdlog::debug("[AMS AFC] Filament unloaded (current_load=null)");
    }

    // current_state is the only state key the AFC object publishes; "status"
    // exists only on AFC_lane and AFC_extruder.
    std::optional<AmsAction> stated;
    if (afc.current_state) {
        stated = apply_state_string(*afc.current_state);
    }

    if (afc.toolchange_index) {
        system_info_.current_toolchange = *afc.toolchange_index;
        spdlog::trace("[AMS AFC] Current toolchange index {}", system_info_.current_toolchange);
    }
    if (afc.number_of_toolchanges) {
        system_info_.number_of_toolchanges = *afc.number_of_toolchanges;
        spdlog::trace("[AMS AFC] Total toolchanges: {}", system_info_.number_of_toolchanges);
    }

    if (afc.message) {
        const std::string& msg_text = afc.message->text;
        const std::string& msg_type = afc.message->type;
        if (!msg_text.empty()) {
            system_info_.operation_detail = msg_text;

            // A message is still queued behind the one we just cleared. Ask
            // the caller to pop another once it has released mutex_.
            if (message_drain_budget_ > 0) {
                message_drain_pending_ = true;
            }
        }

        last_message_type_ = msg_type;

        if (msg_text.empty()) {
            // operation_detail outranks the action's own label, so a stale one would stay on
            // screen.
            system_info_.operation_detail.clear();
            last_seen_message_.clear();
            last_error_msg_.clear();
            last_message_type_.clear();
            dedup_seed_.clear();
            message_drain_budget_ = 0;
            message_drain_pending_ = false;
            // The next occurrence of any text is a new event, including
            // in a later session.
            AfcMessageDedup::instance().record_cleared();
        } else if (msg_text != last_seen_message_) {
            last_seen_message_ = msg_text;
            rederive_lane_sensors_locked();
            if (msg_type == "warning" || msg_type == "error") {
                ++system_info_.firmware_alert_count;
            }

            // Spent on the first message of this session: anything later is a new event, even where
            // the queue never reported empty in between.
            const bool surfaced_by_previous_session = (msg_text == dedup_seed_);
            dedup_seed_.clear();

            // AFC's own bookkeeping: it stops nothing, so it goes to the history only.
            const bool quiet = msg_type == "error" && helix::error_wording::is_quiet(msg_text);

            // Defer error event for emission outside lock (avoids deadlock)
            if (msg_type == "error" && !quiet && msg_text != last_error_msg_ &&
                !surfaced_by_previous_session) {
                last_error_msg_ = msg_text;
                deferred_error_event = msg_text;
                // A lane failing outside a print never raises error_state. This message is its only
                // trace.
                rearm_acknowledged_lanes_locked(lane_named_by_locked(msg_text));
                // Persist for the next session's dedup seed: this text has
                // now been surfaced, and a restart must not re-toast it.
                AfcMessageDedup::instance().record_error(msg_text);
            }

            // While filament moves its sensors do too. At a standstill (heating, cutting, purging)
            // a change is a real problem.
            const AmsAction doing = stated.value_or(system_info_.action);
            const bool operation_active = doing == AmsAction::LOADING ||
                                          doing == AmsAction::UNLOADING ||
                                          doing == AmsAction::SELECTING;

            // Decided on the main thread, after the prompt lines queued ahead of this message.
            helix::ui::queue_update(
                "AmsBackendAfc::dispatch_message",
                [msg_text, msg_type, quiet, operation_active, surfaced_by_previous_session]() {
                    // An AFC action:prompt on screen already tells the user.
                    const bool afc_prompt_active =
                        helix::ActionPromptManager::is_showing() &&
                        afc::is_afc_prompt_title(helix::ActionPromptManager::current_prompt_name());

                    if (afc_prompt_active || operation_active || quiet) {
                        // Notification history only (no toast)
                        spdlog::debug("[AMS AFC] Toast suppressed (prompt={}, op={}, quiet={}): {}",
                                      afc_prompt_active, operation_active, quiet, msg_text);
                        publish_history_entry(NoticeSeverity::INFO, "AFC", msg_text, "afc_message");
                    } else if (msg_type == "error" && surfaced_by_previous_session) {
                        // Toasted by an earlier session.
                        spdlog::debug("[AMS AFC] Latched message already surfaced by a previous "
                                      "session, not toasted: {}",
                                      msg_text);
                    } else if (msg_type == "error") {
                        NOTIFY_ERROR_T("AFC", "{}", msg_text);
                    } else if (msg_type == "warning") {
                        NOTIFY_WARNING_T("AFC", "{}", msg_text);
                    } else {
                        NOTIFY_INFO_T("AFC", "{}", msg_text);
                    }
                });
        }
    }

    // Lanes object, on the AFC versions that provide one
    if (afc.lanes) {
        apply_lane_data(*afc.lanes);
    }

    if (afc.units) {
        // Each unit keeps what its own object last said: Moonraker sends only changed keys, so
        // a unit whose object did not change never resends its lanes.
        no_units_listed_ = afc.units->entries.empty();
        std::vector<AfcUnitInfo> previous_units = std::move(unit_infos_);
        std::vector<std::string> previous_keys;
        for (const auto& unit : previous_units) {
            previous_keys.push_back(unit.klipper_key);
        }
        unit_infos_.clear();
        bool unit_joined = false;
        for (const auto& ref : afc.units->refs) {
            AfcUnitInfo info;
            const auto prev = std::find_if(
                previous_units.begin(), previous_units.end(),
                [&](const AfcUnitInfo& p) { return p.klipper_key == ref.klipper_key; });
            if (prev != previous_units.end()) {
                info = std::move(*prev);
            } else {
                // With no unit before it too: what never changes in its objects (a dryer, the
                // model) went out before AFC listed it, and is not sent again.
                unit_joined = units_received_;
            }
            info.type = ref.type;
            info.name = ref.name;
            info.klipper_key = ref.klipper_key;
            spdlog::debug("[AMS AFC] Parsed string unit: type='{}' name='{}' key='{}'", info.type,
                          info.name, info.klipper_key);
            unit_infos_.push_back(std::move(info));
        }
        units_received_ = true;
        const bool unit_left =
            std::any_of(previous_keys.begin(), previous_keys.end(), [&](const std::string& key) {
                return std::none_of(unit_infos_.begin(), unit_infos_.end(),
                                    [&](const AfcUnitInfo& u) { return u.klipper_key == key; });
            });
        refresh_carriage_can_be_empty_locked();
        if (unit_joined) {
            schedule_roster_refresh_locked("AFC.units gained a unit");
        }

        // Update existing unit names and connection status (object format)
        const auto& entries = afc.units->entries;
        for (size_t i = 0; i < entries.size() && i < system_info_.units.size(); ++i) {
            if (!entries[i]) {
                continue;
            }
            if (entries[i]->name) {
                system_info_.units[i].name = *entries[i]->name;
            }
            if (entries[i]->connected) {
                system_info_.units[i].connected = *entries[i]->connected;
            }
        }

        // Runs under mutex_, held by handle_status().
        if (unit_left || (no_units_listed_ && lane_order_)) {
            rebuild_unit_map_when_complete();
        } else if (no_units_listed_ && afc.no_lanes && slots_.is_initialized()) {
            // Every lane is a spare: no slots until a unit claims some.
            lane_order_.emplace();
            unit_lane_map_.clear();
            reorganize_slots();
        }
        if (!afc.units->lane_map.empty()) {
            unit_lane_map_ = afc.units->lane_map;
            if (!slots_.is_initialized() && !discovered_lane_names_.empty()) {
                initialize_slots(discovered_lane_names_);
            }
            if (slots_.is_initialized()) {
                reorganize_slots();
            }
        }
    }

    if (afc.hubs) {
        hub_names_ = *afc.hubs;
        hub_sensors_.clear();
        hub_cut_.clear();
        refresh_tip_method_locked();
        spdlog::debug("[AMS AFC] Discovered {} hubs", hub_names_.size());
    }

    if (afc.buffers) {
        buffer_names_ = *afc.buffers;
    }

    // Top-level AFC.extruders, a flat name list (for multi-extruder iteration)
    if (afc.extruders) {
        extruder_names_ = *afc.extruders;
        refresh_heads_unlocked();
        spdlog::debug("[AMS AFC] Discovered {} extruder names from AFC state",
                      extruder_names_.size());

        // The subscription does not carry AFC.system. The order is kept as sent: per-extruder
        // device actions address extruders_ by position, which is no T number.
        if (!extruder_names_.empty()) {
            num_extruders_ = static_cast<int>(extruder_names_.size());

            // Only what is missing: a name carries less than what AFC.system stated.
            for (const auto& ext_name : extruder_names_) {
                auto it =
                    std::find_if(extruders_.begin(), extruders_.end(),
                                 [&](const AfcExtruderInfo& e) { return e.name == ext_name; });
                if (it == extruders_.end()) {
                    AfcExtruderInfo info;
                    info.name = ext_name;
                    extruders_.push_back(std::move(info));
                }
            }
        }
    }

    // The lane the next change loads. It may not resolve before the slots exist; a later frame that
    // names it does.
    if (afc.next_lane) {
        if (afc.next_lane->has_value()) {
            std::string next = **afc.next_lane;
            int next_idx = next.empty() ? -1 : slots_.index_of(next);
            system_info_.next_slot = next_idx;
            if (next.empty()) {
                toolchange_in_progress_ = false;
            } else if (next != next_lane_) {
                // Before AFC v1.2.0 a CHANGE_TOOL that failed, or found its lane loaded, left
                // next_lane set.
                toolchange_in_progress_ = next != toolhead_lane_;
            }
            next_lane_ = std::move(next);
            spdlog::trace("[AMS AFC] Next lane: '{}' (slot {})", next_lane_, next_idx);
        } else {
            system_info_.next_slot = -1;
            toolchange_in_progress_ = false;
            next_lane_.clear();
        }
    }

    // Firmware holds a restorable toolhead position (set when an error
    // interrupted a print mid-move).
    if (afc.position_saved) {
        system_info_.position_saved = *afc.position_saved;
    }

    if (afc.spoolman_configured) {
        afc_spoolman_configured_ = *afc.spoolman_configured;
    }
    if (afc.spoolman) {
        system_info_.spoolman_url = *afc.spoolman;
    }

    // The T commands AFC registered (v1.2.0). A new set may bring new mismatches, so each warns
    // again.
    if (afc.maps && *afc.maps != afc_tool_cmds_) {
        afc_tool_cmds_ = *afc.maps;
        tool_cmd_missing_warned_.clear();
        spdlog::debug("[AMS AFC] AFC registered {} tool commands", afc_tool_cmds_.size());
    }

    if (afc.multiple_tool_mapping) {
        afc_multiple_tool_mapping_ = *afc.multiple_tool_mapping;
    }

    if (afc.quiet_mode) {
        afc_quiet_mode_ = *afc.quiet_mode;
    }
    if (afc.led_state) {
        afc_led_state_ = *afc.led_state;
    }

    // system.num_extruders and system.extruders (toolchanger support)
    if (afc.num_extruders) {
        num_extruders_ = *afc.num_extruders;
        spdlog::debug("[AMS AFC] num_extruders: {}", num_extruders_);
    }
    if (num_extruders_ != extruders_at_frame_start) {
        unit_topology_stale_ = true;
    }
    if (afc.system_extruders) {
        toolhead_led_state_.clear();
        extruders_ = *afc.system_extruders;
        for (const auto& info : extruders_) {
            spdlog::debug("[AMS AFC] Extruder '{}': lane_loaded='{}', {} lanes", info.name,
                          info.lane_loaded, info.available_lanes.size());
        }
    }

    if (afc.error_state) {
        const bool was_in_error = error_state_;
        error_state_ = *afc.error_state;
        if (error_state_ && !was_in_error) {
            // A new error: AFC publishes no status delta for a lane that fails
            // again while still marked Error, so an acknowledged lane shows again.
            rearm_acknowledged_lanes_locked(std::string());
        }
        if (error_state_) {
            // AFC's own sentence first: the toolhead's sensors arrive in a later object of this
            // frame.
            const auto said = faultpath::fault_position(last_seen_message_);
            error_segment_ = said ? *said : compute_filament_segment_unlocked();
        } else {
            error_segment_ = PathSegment::NONE;
        }
    }

    // When bypass is active, current_slot = -2 (convention from Happy Hare)
    if (afc.bypass_state) {
        const bool was_bypass = bypass_active_;
        bypass_active_ = *afc.bypass_state;
        // A lone bypass_state:false delta carries no lane data, and nothing else
        // would release the bypass sentinel until the next lane frame.
        if (was_bypass && !bypass_active_ && system_info_.current_slot == -2) {
            system_info_.current_slot = -1;
            system_info_.filament_loaded = false;
        }
        apply_bypass_to_system_info();
    }

    // A message outlives its fault, and would stay as the status line of a print that runs fine.
    if (!error_state_ && last_message_type_ == "error" &&
        system_info_.operation_detail == last_seen_message_) {
        system_info_.operation_detail.clear();
    }

    // Last: it needs next_lane and error_state, and a standing failure's text outranks AFC's.
    report_afc_state_locked(stated, detail_at_frame_start);
}

// AFC Object Parsing (AFC_stepper, AFC_hub, AFC_extruder)

void AmsBackendAfc::apply_lane_status(int slot_index, const std::string& lane_name,
                                      const afc::LaneStatusDelta& data) {
    auto* entry = slots_.get_mut(slot_index);
    if (!entry) {
        spdlog::trace("[AMS AFC] Invalid slot index {} for lane: {}", slot_index, lane_name);
        return;
    }
    if (system_info_.slot_absent(slot_index)) {
        // Its unit is back in this frame. What it holds was there before we saw it.
        entry->info.status = SlotStatus::UNKNOWN;
    }

    auto& sensors = lane_sensors_for(lane_name);
    // The first lane frame states what was staged before we connected; a delta after it
    // carries prep only when the sensor changed.
    const bool prep_rose = lanes_seen_ && data.prep && *data.prep && !sensors.prep;
    if (data.prep) {
        sensors.prep = *data.prep;
    }
    if (data.load) {
        sensors.load = *data.load;
    }
    if (prep_rose) {
        sensors.prep_since = std::chrono::steady_clock::now();
        if (!sensors.load)
            arm_prep_staging_timer_locked();
    }
    if (data.loaded_to_hub) {
        sensors.loaded_to_hub = *data.loaded_to_hub;
    }
    if (data.tool_loaded) {
        sensors.tool_loaded = *data.tool_loaded;
    }
    if (data.buffer_status) {
        sensors.buffer_status = *data.buffer_status;
    }
    if (data.filament_status) {
        sensors.filament_status = *data.filament_status;
    }
    // Color of the lane's LED, for the same condition as filament_status.
    if (data.filament_status_led) {
        sensors.filament_status_led = *data.filament_status_led;
    }
    if (data.dist_hub) {
        sensors.dist_hub = *data.dist_hub;
    }
    if (data.status) {
        sensors.status = *data.status;
    }
    if (data.unit_position) {
        lane_unit_positions_[lane_name] = *data.unit_position;
    }
    // Presence is latched: a lane that once reported a selector still has one,
    // and a delta that omits the key must not read as "selector cleared".
    if (data.selector) {
        sensors.has_selector = true;
        sensors.selector = *data.selector;
    }
    // A capability list, not a reading — AFC omits the key on lanes with none.
    if (data.endstops) {
        sensors.endstops = *data.endstops;
    }

    auto& slot = entry->info;

    // What AFC itself reported. The observations below come from this, never from `slot`, which
    // also carries the user's own values.
    auto& firmware = lane_firmware_readings_[lane_name];

    apply_lane_identity(slot, firmware, data.identity);

    if (data.td1_color) {
        if (data.td1_color->kind == ams::ColorReadingKind::Observed) {
            slot.scanned_color_rgb = data.td1_color->rgb;
        } else if (data.td1_color->kind == ams::ColorReadingKind::Cleared) {
            slot.scanned_color_rgb.reset();
        }
    }
    if (data.td1_td) {
        slot.scanned_td = *data.td1_td;
    }
    if (data.td1_scan_time) {
        slot.scanned_time = *data.td1_scan_time;
    }

    if (data.multi_color_hexes) {
        slot.multi_color_hexes = *data.multi_color_hexes;
    }

    // Recommended bed temperature (AFC v1.2.0+; v1.1.x carries it in lane_data
    // only). A clear is the eject.
    if (data.bed_temp) {
        firmware.bed_temp = data.bed_temp->value_or(0);
    }

    // One temperature, not a range. A clear is the eject.
    if (data.extruder_temp) {
        firmware.nozzle_temp = data.extruder_temp->value_or(0);
    }

    // AFC's only live weight (see apply_lane_data()). Zero beside no material and no color is a
    // cleared lane, not an empty spool.
    if (data.weight) {
        const float weight = *data.weight;
        if (weight == 0.0f && !firmware.cache.material && !firmware.cache.color_rgb) {
            slot.remaining_weight_g = -1.0f;
            firmware.metered.remaining_weight_g.reset();
        } else {
            slot.remaining_weight_g = weight;
            firmware.metered.remaining_weight_g = weight;
        }
    }

    // The spool's full weight (v1.2.0), only on a lane with a Spoolman link: without one it is a
    // configured constant every lane reports, empty ones included. An unlink leaves it, because
    // Spoolman and the user write it too.
    if (slot.spoolman_id > 0 && data.initial_weight && *data.initial_weight > 0.0f) {
        slot.total_weight_g = *data.initial_weight;
        firmware.metered.total_weight_g = *data.initial_weight;
    }

    // Whether AFC keeps the spool's details across an eject. Where it does not, only our record
    // puts them back.
    if (data.remember_spool) {
        lane_remember_spool_[lane_name] = *data.remember_spool;
    }

    const SlotStatus status_at_frame_start = slot.status;

    // A frame that says nothing about presence leaves the status alone. It carries only the
    // fields that changed, so tool_loaded is the lane's last reading: AFC can move a tooled
    // lane's status to "Loaded" and send that alone.
    if (data.presence_reading) {
        slot.status = afc::lane_slot_status(sensors.tool_loaded, data.status.value_or(""),
                                            sensors.prep, sensors.load);
    }

    // The empty -> loaded edge. Both LOADED (toolhead) and AVAILABLE (hub) mean filament is
    // present, so an AVAILABLE -> LOADED promotion within one load is NOT a new edge.
    const bool filament_present_now =
        slot.status == SlotStatus::LOADED || slot.status == SlotStatus::AVAILABLE;
    const bool filament_present_before = status_at_frame_start == SlotStatus::LOADED ||
                                         status_at_frame_start == SlotStatus::AVAILABLE;
    if (filament_present_before && !filament_present_now) {
        const auto remembers = lane_remember_spool_.find(lane_name);
        // AFC's setting decides what an eject keeps. A lane that never reported it follows "Keep
        // Spool Info on Eject".
        if (remembers != lane_remember_spool_.end() && !remembers->second) {
            forget_lane_spool_locked(slot_index, lane_name);
        }
    }
    if (filament_present_now && !filament_present_before) {
        // A lane AFC links to a spool keeps its details; one it does not asks. Only out of a seen
        // EMPTY: slots start UNKNOWN, and a loaded lane's first frame is no insert (#1710).
        const int firmware_id = firmware.cache.spoolman_id.value_or(0);
        if (firmware_id <= 0 && status_at_frame_start == SlotStatus::EMPTY) {
            offer_same_spool(slot_index);
        }
    }

    // Filed whole on every frame: a record made of one frame's keys would narrow the lane to them.
    const ams::LaneId lane = lane_id(slot_index);
    ams::ingest(lane, firmware.cache);
    ams::ingest(lane, firmware.metered);
    // SET_WEIGHT writes AFC's `weight`, so it echoes an edit. Its full weight no write of ours
    // sets.
    ams::Observation weight_echo(ams::ObservationSource::Metered);
    weight_echo.remaining_weight_g = firmware.metered.remaining_weight_g;
    ams::echo_pending(lane, weight_echo);

    // A frame without a presence key is no sensor reading an empty lane.
    if (data.presence_reading) {
        ams::Observation sensed(ams::ObservationSource::Sensed);
        sensed.present = filament_present_now;
        ams::ingest(lane, sensed);
    }

    // After every ingest and the new status, which it reads.
    paint_lane_locked(slot_index, slot);

    if (data.status) {
        if (*data.status == "Error") {
            if (acknowledged_lane_errors_.count(lane_name) == 0) {
                slot.error = lane_error_locked(lane_name);
                spdlog::debug("[AMS AFC] Lane {} (slot {}): error state - {}", lane_name,
                              slot_index, slot.error->message);
            }
        } else {
            acknowledged_lane_errors_.erase(lane_name);
            if (slot.error.has_value()) {
                spdlog::debug("[AMS AFC] Lane {} (slot {}): error cleared", lane_name, slot_index);
                slot.error.reset();
            }
        }
    }

    spdlog::trace("[AMS AFC] Lane {} (slot {}): prep={} load={} hub={} status={}", lane_name,
                  slot_index, sensors.prep, sensors.load, sensors.loaded_to_hub,
                  slot_status_to_string(slot.status));

    // `map` lists the lane's tools (a string before virtual tools, then an array; empty unmaps it)
    // and `current_map` names the one it is on. Each arrives alone, so the tool is worked out again
    // after either.
    if (data.current_map) {
        // Empty is no news on a lane with one tool. Only `map` unmaps.
        if (!data.current_map->empty())
            lane_current_tool_[lane_name] = data.current_map->front();
    }

    if (data.map || data.current_map) {
        // Without a list the lane's tools are unchanged.
        const bool has_map = data.map.has_value();
        const std::vector<int> tools = data.map.value_or(std::vector<int>{});

        if (has_map && tools.empty()) {
            // The remembered tool goes too, or a later map listing it would bring it back.
            lane_current_tool_.erase(lane_name);
            lane_map_tools_.erase(lane_name);
            slots_.clear_tool_mapping(slot_index);
            if (auto* entry = slots_.get_mut(slot_index))
                entry->info.lane_tools.clear();
            firmware_mapped_lanes_.erase(lane_name);
        } else {
            if (has_map) {
                lane_map_tools_[lane_name] = tools;
            }
            // The slots hold one tool per lane: the one AFC names in current_map, else the lowest,
            // which is stable but no claim about AFC's order. A change to one of the others does
            // not resolve to this lane.
            const auto remembered = lane_current_tool_.find(lane_name);
            std::optional<int> tool_num;

            if (remembered != lane_current_tool_.end() &&
                (!has_map ||
                 std::find(tools.begin(), tools.end(), remembered->second) != tools.end())) {
                // current_map only picks among the tools `map` lists. One it no longer lists is
                // stale.
                tool_num = remembered->second;
            } else {
                if (remembered != lane_current_tool_.end())
                    lane_current_tool_.erase(remembered);
                if (!tools.empty())
                    tool_num = *std::min_element(tools.begin(), tools.end());
            }

            // Neither a tool to keep nor a list: the mapping stays.
            if (tool_num.has_value()) {
                const int chosen = *tool_num;

                // The one write that proves the printer applied a mapping (#1270).
                slots_.set_tool_mapping(slot_index, chosen,
                                        helix::printer::SlotRegistry::MappingSource::Firmware);
                firmware_mapped_lanes_.insert(lane_name);
                spdlog::trace("[AMS AFC] Lane {} mapped to tool T{}", lane_name, chosen);

                // The lane's whole list, for display only: mapped_tool stays the one tool
                // that resolves a tool change.
                if (auto* entry = slots_.get_mut(slot_index)) {
                    const auto listed = lane_map_tools_.find(lane_name);
                    entry->info.lane_tools =
                        (listed != lane_map_tools_.end() && listed->second.size() > 1)
                            ? listed->second
                            : std::vector<int>{};
                }

                // Records keyed by tool that came before any mapping may resolve now. The query is
                // not repeated.
                if (pending_tool_lane_data_.has_value()) {
                    std::vector<afc::LaneDataRecord> pending = std::move(*pending_tool_lane_data_);
                    pending_tool_lane_data_.reset();
                    apply_lane_data(pending);
                }

                if (tools.size() > 1 && multi_tool_warned_lanes_.insert(lane_name).second) {
                    // Logged in AFC's own order, which is not sorted.
                    std::string tool_list;
                    for (int t : tools)
                        tool_list += (tool_list.empty() ? "T" : ", T") + std::to_string(t);
                    spdlog::warn("[AMS AFC] Lane {} maps to {} tools ({}) — virtual tools (AFC "
                                 "#605); using T{}, the rest are not tracked",
                                 lane_name, tools.size(), tool_list, chosen);
                }

                // A T command AFC did not register would be sent and refused. For the log only:
                // AFC.maps does not exist before v1.2.0.
                const std::string map_cmd = "T" + std::to_string(chosen);
                if (!afc_tool_cmds_.empty() &&
                    std::find(afc_tool_cmds_.begin(), afc_tool_cmds_.end(), map_cmd) ==
                        afc_tool_cmds_.end() &&
                    tool_cmd_missing_warned_.insert(chosen).second) {
                    spdlog::warn("[AMS AFC] Lane {} maps to {} but AFC registered no such command "
                                 "({} registered) — a tool change to T{} would fail",
                                 lane_name, map_cmd, afc_tool_cmds_.size(), chosen);
                }
            }
        }
    }

    if (data.hub) {
        auto [route, inserted] = lane_hub_routing_.try_emplace(lane_name, *data.hub);
        if (inserted || route->second != *data.hub) {
            route->second = *data.hub;
            if (lane_in_applied_unit(lane_name)) {
                unit_topology_stale_ = true;
            }
        }
        spdlog::trace("[AMS AFC] Lane {} hub routing: {}", lane_name, *data.hub);
    }

    // AFC names the section; SlotInfo::extruder_name is Klipper's name.
    if (data.extruder) {
        slot.extruder_name = klipper_extruder_name_unlocked(*data.extruder);
    }

    // Endless spool backup from "runout_lane"
    if (data.runout_lane) {
        if (data.runout_lane->has_value()) {
            const std::string& backup_lane = **data.runout_lane;
            int backup_idx = slots_.index_of(backup_lane);
            if (backup_idx >= 0) {
                slots_.set_backup(slot_index, backup_idx);
                spdlog::trace("[AMS AFC] Lane {} runout backup: {} (slot {})", lane_name,
                              backup_lane, backup_idx);
            }
        } else {
            slots_.set_backup(slot_index, -1);
            spdlog::trace("[AMS AFC] Lane {} runout backup: disabled", lane_name);
        }
    }
}

void AmsBackendAfc::apply_hub(const std::string& hub_name, const afc::HubDelta& data) {
    if (data.state) {
        const bool state = *data.state;
        hub_sensors_[hub_name] = state;
        spdlog::trace("[AMS AFC] Hub sensor {}: {}", hub_name, state);

        for (auto& unit : system_info_.units) {
            apply_unit_hub_sensor_locked(unit);
        }
    }

    if (data.cut) {
        hub_cut_[hub_name] = *data.cut;
        refresh_tip_method_locked();
    }

    // Kept per hub: a CANVAS's 8 mm hub at the toolhead and a Box Turtle's long bowden can
    // sit on one printer, and each slider must show and set its own hub's length.
    if (data.bowden_length) {
        hub_bowden_lengths_[hub_name] = *data.bowden_length;
        spdlog::trace("[AMS AFC] Hub {} bowden length: {}mm", hub_name, *data.bowden_length);
    }
}

void AmsBackendAfc::apply_buffer(const std::string& buffer_name, const afc::BufferDelta& data) {
    // A frame that moves only `state` names no lanes.
    if (data.lanes) {
        buffer_lane_names_[buffer_name] = *data.lanes;
    }

    // Read and written per buffer: a unit's copy may be another buffer's.
    BufferHealth& health = buffer_health_[buffer_name];
    afc::apply_buffer_delta(health, data);

    spdlog::trace("[AMS AFC] Buffer {}: fault_detect={} dist={} sensitivity={} state={} "
                  "active_lane={} mult={} rot_dist={} fault_timer={}",
                  buffer_name, health.fault_detection_enabled, health.distance_to_fault,
                  health.error_sensitivity, health.state, health.active_lane, health.multiplier,
                  health.rotation_distance, health.fault_timer);

    // Buffer health lives at unit level — the buffer sits between hub and
    // toolhead, not per-lane.
    apply_buffer_health_to_units();
}

bool AmsBackendAfc::apply_oams_environment(
    const std::vector<afc::OamsEnvironmentReading>& readings) {
    for (const auto& reading : readings) {
        auto& env = oams_env_[reading.unit];
        if (reading.temperature_c) {
            env.temperature_c = *reading.temperature_c;
        }
        if (reading.humidity_pct) {
            env.humidity_pct = *reading.humidity_pct;
            env.has_humidity = true;
        }
    }
    if (readings.empty()) {
        return false;
    }
    apply_unit_environment();
    return true;
}

void AmsBackendAfc::apply_ace_unit(const AfcUnitInfo& unit_info, const afc::AceUnitDelta& data) {
    AfcAceUnit& ace = ace_units_[unit_info.type + " " + unit_info.name];
    if (ace.name.empty()) {
        ace.name = unit_info.name;
        ace.dryer = helix::ace::ace_pro_dryer_info();
    }
    if (data.dryer_status) {
        ace.has_dryer = true;
        ace.dryer.active = afc::ace_dryer_running(*data.dryer_status);
    }
    if (data.dry_rotate) {
        // AFC_ACE_DRY ROTATE=1 turns every spool free to spin, one heater for the box.
        ace.dryer.supports_rotation = true;
        ace.dryer.rotating = *data.dry_rotate;
    }
    if (data.dryer_target_c) {
        ace.dryer.target_temp_c = *data.dryer_target_c;
    }
    if (data.dryer_duration_min) {
        ace.dryer.duration_min = *data.dryer_duration_min;
    }
    if (data.dryer_remaining_min) {
        ace.dryer.remaining_min = *data.dryer_remaining_min;
    }
    if (data.slot_tags) {
        ace.slot_tags = *data.slot_tags;
    }
    // The action names what the ACE does only while it is busy; at rest it is stale or empty.
    if (data.status)
        ace.busy = *data.status == "busy";
    if (data.status || data.action) {
        ace.action = ace.busy && data.action ? afc::parse_ace_action(*data.action)
                     : ace.busy              ? ace.action
                                             : std::nullopt;
    }
    if (data.temperature_c || data.humidity_pct) {
        EnvironmentData env = ace.environment.value_or(EnvironmentData{});
        if (data.temperature_c) {
            env.temperature_c = *data.temperature_c;
            ace.dryer.current_temp_c = *data.temperature_c;
        }
        if (data.humidity_pct) {
            env.humidity_pct = *data.humidity_pct;
            env.has_humidity = true;
        }
        ace.environment = env;
    }
    apply_unit_environment();
}

void AmsBackendAfc::apply_bambu_unit(const AfcUnitInfo& unit_info,
                                     const afc::BambuUnitDelta& data) {
    const std::string key = unit_info.type + " " + unit_info.name;
    auto it = bambu_units_.find(key);
    if (it == bambu_units_.end()) {
        // A unit is one once it has said whether it has a heater; any other
        // unit object can carry a `temperature` or `drying` of its own.
        if (!data.has_heater) {
            return;
        }
        it = bambu_units_.emplace(key, AfcBambuUnit{}).first;
        it->second.name = unit_info.name;
        // AFC takes any TEMP from 0 up, so the floor is this screen's own. It
        // refuses a TIME over 24 hours (DRY_TIME_MAX in AFC_BambuAMS.py).
        it->second.dryer.min_temp_c = 35.0f;
        it->second.dryer.max_duration_min = 24 * 60;
        it->second.dryer.allows_during_print = true;
        // The unit turns every spool free to spin, one heater for the box.
        it->second.dryer.supports_rotation = true;
    }
    AfcBambuUnit& bambu = it->second;
    DryerInfo& dryer = bambu.dryer;
    if (data.has_heater) {
        bambu.has_heater = *data.has_heater;
    }
    if (data.dry_max_temp_c) {
        dryer.max_temp_c = *data.dry_max_temp_c;
    }
    dryer.supported = bambu.has_heater && dryer.max_temp_c > 0.0f;
    if (data.drying) {
        dryer.active = *data.drying;
    }
    if (data.dry_target_c) {
        dryer.target_temp_c = data.dry_target_c->value_or(0.0f);
    }
    if (data.dry_remaining_min) {
        dryer.remaining_min = data.dry_remaining_min->value_or(0);
    }
    if (data.dry_duration_min) {
        dryer.duration_min = data.dry_duration_min->value_or(0);
    }
    if (data.dry_rotate) {
        dryer.rotating = data.dry_rotate->value_or(0) != 0;
    }
    if (data.model) {
        bambu.model = helix::text_io::to_lower(*data.model);
    }
    if (data.fw_version) {
        bambu.fw_version = data.fw_version->value_or("");
    }
    if (data.fw_model) {
        bambu.fw_model = data.fw_model->value_or("");
    }
    if (!dryer.active) {
        dryer.target_temp_c = 0.0f;
        dryer.remaining_min = 0;
        dryer.rotating = false;
    }
    if (data.temperature_c || data.humidity_pct) {
        EnvironmentData env = bambu.environment.value_or(EnvironmentData{});
        if (data.temperature_c) {
            env.temperature_c = data.temperature_c->value_or(0.0f);
            dryer.current_temp_c = env.temperature_c;
        }
        if (data.humidity_pct) {
            env.humidity_pct = data.humidity_pct->value_or(0.0f);
            env.has_humidity = data.humidity_pct->has_value();
        }
        bambu.environment.reset();
        if (env.has_temperature() || env.has_humidity) {
            bambu.environment = env;
        }
    }
    apply_unit_environment();
}

void AmsBackendAfc::apply_extruder_object(const std::string& ext_name, bool swap_in_flight,
                                          const afc::ExtruderObjectDelta& data) {
    // Absent fields keep what was last read.
    AfcExtruderSensors& sensors = extruder_sensors_[ext_name];

    if (data.tool_start) {
        sensors.tool_start = *data.tool_start;
    }
    if (data.tool_end) {
        sensors.tool_end = *data.tool_end;
    }
    // The pin options, read as the configfile's are: AFC publishes them raw.
    auto fitted = [](const afc::Clearable<std::string>& pin) {
        return pin->has_value() && afc::toolhead_sensor_pin_fitted(**pin);
    };
    if (data.tool_start_pin) {
        sensors.start_sensor_fitted = fitted(data.tool_start_pin);
    }
    if (data.tool_end_pin) {
        sensors.end_sensor_fitted = fitted(data.tool_end_pin);
    }
    if (data.tool_stn) {
        sensors.tool_stn = data.tool_stn;
    }
    if (data.tool_stn_unload) {
        sensors.tool_stn_unload = data.tool_stn_unload;
    }
    if (data.tool_sensor_after_extruder) {
        sensors.tool_sensor_after_extruder = data.tool_sensor_after_extruder;
    }

    // "Not reported" and "reported false" are not the same.
    if (data.on_shuttle) {
        sensors.on_shuttle = *data.on_shuttle;
        sensors.has_on_shuttle = true;
    }

    // A clear is AFC saying "nothing seated here", which is information:
    // drop the attribution. Absent is silence.
    if (data.lane_loaded) {
        sensors.lane_loaded = data.lane_loaded->value_or("");
    }

    // Every extruder gets an entry, so "nothing there" and "never reported" differ.
    {
        AfcToolState& ts = tool_states_[ext_name];
        if (data.status) {
            ts.status = *data.status;
        }
        if (data.next_pickup) {
            ts.next_pickup = *data.next_pickup;
        }
        if (data.is_standalone) {
            ts.is_standalone = *data.is_standalone;
        }
    }

    if (data.lane_loaded && data.lane_loaded->has_value()) {
        const std::string& lane = **data.lane_loaded;
        int loaded_slot = slots_.index_of(lane);
        if (loaded_slot >= 0) {
            // From th_extruder_name, not the section name, which may be anything. An unknown tool
            // claims nothing.
            const int ext_tool = tool_index_for_extruder_unlocked(ext_name);

            // Only update current_slot if this extruder is the active tool
            // or no authoritative source has set it yet
            bool is_active_tool = (ext_tool >= 0) && (system_info_.current_tool >= 0) &&
                                  (ext_tool == system_info_.current_tool);
            if (ext_tool < 0) {
                spdlog::trace("[AMS AFC] Extruder {}: lane_loaded={} ignored (tool number "
                              "unresolved)",
                              ext_name, lane);
            } else if (swap_in_flight) {
                // Mid-swap no head is on the carriage yet, so no lane is current.
                spdlog::trace("[AMS AFC] Extruder {}: lane_loaded={} ignored (swap in flight)",
                              ext_name, lane);
            } else if (system_info_.current_slot < 0 || is_active_tool) {
                current_lane_name_ = lane;
                system_info_.current_slot = loaded_slot;
                spdlog::trace("[AMS AFC] Extruder {} (T{}): lane_loaded={} -> slot {}", ext_name,
                              ext_tool, lane, loaded_slot);
            } else {
                spdlog::trace("[AMS AFC] Extruder {} (T{}): lane_loaded={} ignored "
                              "(active tool=T{}, current_slot={})",
                              ext_name, ext_tool, lane, system_info_.current_tool,
                              system_info_.current_slot);
            }
        }
    }

    spdlog::trace("[AMS AFC] Extruder {}: tool_start={} tool_end={} lane={}", ext_name,
                  sensors.tool_start, sensors.tool_end, current_lane_name_);
}

bool AmsBackendAfc::apply_lane_data_response(const nlohmann::json& response) {
    const nlohmann::json& value = afc::database_item_value(response);
    if (!value.is_object())
        return false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        apply_lane_data(afc::parse_lane_data(value));
    }
    return true;
}

void AmsBackendAfc::apply_lane_identity(SlotInfo& slot, LaneFirmwareReadings& firmware,
                                        const afc::LaneIdentity& identity) {
    if (identity.color) {
        if (identity.color->kind == ams::ColorReadingKind::Observed) {
            slot.color_rgb = identity.color->rgb;
            firmware.cache.color_rgb = identity.color->rgb;
        } else if (identity.color->kind == ams::ColorReadingKind::Cleared) {
            slot.color_rgb = kAmsDefaultSlotColor;
            firmware.cache.color_rgb.reset();
        }
    }

    if (identity.material) {
        slot.material = *identity.material;
        if (slot.material.empty()) {
            firmware.cache.material.reset();
        } else {
            firmware.cache.material = slot.material;
        }
    }

    // An empty name is AFC's clear at the eject.
    if (identity.spool_name) {
        slot.spool_name = *identity.spool_name;
        if (slot.spool_name.empty()) {
            firmware.cache.spool_name.reset();
        } else {
            firmware.cache.spool_name = slot.spool_name;
        }
    }

    // Null unlinks. Left standing, a later edit's Spoolman write would go to the wrong spool.
    if (identity.spool_id) {
        if (identity.spool_id->has_value()) {
            const int firmware_id = **identity.spool_id;
            slot.spoolman_id = firmware_id;
            if (firmware_id > 0) {
                firmware.cache.spoolman_id = firmware_id;
            } else {
                firmware.cache.spoolman_id.reset();
            }
        } else {
            slot.spoolman_id = 0;
            firmware.cache.spoolman_id.reset();
        }
    }

    // An empty vendor is AFC stating the lane has none (clear_values(), an
    // unlink), which takes the brand off the lane.
    if (identity.brand) {
        slot.brand = *identity.brand;
        if (identity.brand->empty()) {
            firmware.cache.brand.reset();
        } else {
            firmware.cache.brand = *identity.brand;
        }
    }
}

void AmsBackendAfc::apply_lane_data(const std::vector<afc::LaneDataRecord>& records) {
    // Records are keyed by lane name, or by T number on virtual-tools firmware (#832), with no lane
    // inside. A key that names a known lane is that lane, "T0" included.

    // Classify keys and resolve each slot's record up front.
    std::vector<const afc::LaneDataRecord*> slot_records(
        slots_.is_initialized() ? static_cast<size_t>(slots_.slot_count()) : 0, nullptr);
    std::vector<std::string> lane_keys; // lane-name keys, for bootstrap only
    bool has_unresolved_tool_key = false;

    for (const auto& record : records) {
        // Lane-name reading first (see comment above).
        if (slots_.is_initialized()) {
            const int slot = slots_.index_of(record.key);
            if (slot >= 0) {
                lane_keys.push_back(record.key);
                slot_records[slot] = &record;
                continue;
            }
        }

        if (record.tool < 0) {
            // Neither a known lane name nor a tool key. Old firmware with lanes
            // we have not discovered yet — hand it to bootstrap below.
            lane_keys.push_back(record.key);
            continue;
        }

        const int slot = slots_.is_initialized() ? slots_.slot_for_tool(record.tool) : -1;
        if (slot >= 0 && firmware_mapped_lanes_.count(slots_.name_of(slot)) > 0) {
            if (!slot_records[slot]) {
                slot_records[slot] = &record;
            }
        } else {
            // No lane claims this tool yet. The query is not repeated, so the payload waits for the
            // first frame that maps lanes, and is dropped after it (lane_data_parking_closed_).
            has_unresolved_tool_key = true;
        }
    }

    if (has_unresolved_tool_key && !lane_data_parking_closed_) {
        pending_tool_lane_data_ = records;
    } else {
        if (has_unresolved_tool_key) {
            spdlog::debug("[AMS AFC] lane_data: tool keys no mapped lane claims are dropped; "
                          "lane status already names every lane's spool");
        }
        pending_tool_lane_data_.reset();
    }

    std::sort(lane_keys.begin(), lane_keys.end(), natural_less);

    // Klipper's object list says which lanes exist, not this: AFC empties lane_data at every PREP
    // and writes each lane back as its prep ends. So it only fills an empty registry, never by tool
    // keys, which name no lane.
    //
    // By value: initialize_slots() clears discovered_lane_names_.
    if (!slots_.is_initialized()) {
        const std::vector<std::string> initial_lanes =
            !discovered_lane_names_.empty() ? discovered_lane_names_ : lane_keys;
        if (initial_lanes.empty()) {
            return; // Nothing names a lane yet; a later payload or discovery will.
        }
        initialize_slots(initial_lanes);
        // Bootstrap may have just created the slots lane_keys names; resolve
        // those records now so the loop below can apply them.
        slot_records.assign(static_cast<size_t>(slots_.slot_count()), nullptr);
        for (const auto& record : records) {
            const int slot = record.tool < 0 ? slots_.index_of(record.key) : -1;
            if (slot >= 0) {
                slot_records[slot] = &record;
            }
        }
    }

    // What the records say about the toolhead, for the ones that carry a lane's status.
    bool any_status_stated = false;
    bool any_tool_loaded = false;
    int tool_loaded_slot = -1;

    for (int i = 0; i < slots_.slot_count(); ++i) {
        const afc::LaneDataRecord* record = slot_records[i];
        if (record == nullptr || lane_released_locked(slots_.name_of(i))) {
            continue;
        }
        auto* entry = slots_.get_mut(i);
        if (!entry) {
            continue;
        }
        auto& slot = entry->info;

        auto& firmware = lane_firmware_readings_[slots_.name_of(i)];

        apply_lane_identity(slot, firmware, record->identity);

        // Absent status keys mean unchanged: AFC's real lane_data records carry
        // none, and a default would clobber the status AFC_stepper derived.
        if (record->status) {
            slot.status = *record->status;
            any_status_stated = true;
            if (slot.status == SlotStatus::LOADED) {
                any_tool_loaded = true;
                tool_loaded_slot = i;
            }
        }

        // From `firmware`, never `slot`, which carries the user's values too. lane_data reads no
        // sensor and its weight is not used.
        ams::ingest(lane_id(i), firmware.cache);

        paint_lane_locked(i, slot);

        // lane_data's `weight` is never read: v1.2.0 sends a stale one that looks the same as a
        // good one, and the subscription has the live value on every version.
        // FILAMENT_BACKEND_AFC.md § "Fields that do not mean what they say".
    }

    // Records that carry no status say nothing about the toolhead, and what the status
    // subscription found there stands. On a carriage apply_mount_state() alone decides.
    if (any_status_stated && num_extruders_ <= 1 && !carriage_can_be_empty_) {
        system_info_.filament_loaded = any_tool_loaded;
    }
    // On a toolchanger the first loaded lane need not be the active one.
    if (any_tool_loaded && system_info_.current_slot < 0) {
        system_info_.current_slot = tool_loaded_slot;
    }
    apply_bypass_to_system_info();
}

void AmsBackendAfc::apply_bypass_to_system_info() {
    // Bypass selects the external spool with no lane behind it. It is a switch, not a sensor, so
    // where the toolhead has a sensor that says whether filament is there.
    if (bypass_active_) {
        system_info_.current_slot = -2; // -2 = bypass mode
        const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked("");
        system_info_.filament_loaded = toolhead_sensor_known_fitted() && head != nullptr
                                           ? (head->tool_start || head->tool_end)
                                           : true;
    }
}

void AmsBackendAfc::apply_mount_state(bool extruder_set_active_slot, bool afc_stated_unloaded) {
    // AFC's own carriage signal. Only with more than one extruder: "no carriage" is not "carriage
    // empty". Counted from AFC.extruders, which arrives whole, not from the sensors, which arrive
    // one by one. Mid-change it reads false for both tools.
    if (num_extruders_ > 1 && system_info_.mount_state != MountState::CHANGING) {
        int reporters = 0;
        const AfcExtruderSensors* mounted = nullptr;
        std::string mounted_name;
        for (const auto& entry : extruder_sensors_) {
            if (!entry.second.has_on_shuttle) {
                continue;
            }
            ++reporters;
            if (entry.second.on_shuttle && mounted == nullptr) {
                mounted = &entry.second;
                mounted_name = entry.first;
            }
        }

        if (reporters > 0) {
            if (mounted == nullptr) {
                system_info_.mount_state = MountState::NONE;
                system_info_.mounted_tool = -1;
                system_info_.current_tool = -1;
                system_info_.current_slot = -1;
                system_info_.filament_loaded = false;
                return;
            }

            system_info_.mount_state = MountState::MOUNTED;
            // -1 is unknown; a default of 0 would make every renamed extruder T0.
            system_info_.mounted_tool = tool_index_for_extruder_unlocked(mounted_name);

            // The mounted extruder names its own seated lane. Precise even where
            // several lanes feed one extruder, which a lane→tool map cannot be.
            const int slot =
                mounted->lane_loaded.empty() ? -1 : slots_.index_of(mounted->lane_loaded);

            // The seated lane's tool, else the head's lowest. Not tool_number, which counts heads,
            // nor a tool derived from current_load, whose slot may since have moved (#2158).
            int tool = slot >= 0 ? slots_.tool_for_slot(slot) : -1;
            if (tool < 0) {
                tool = lowest_tool_on_extruder_unlocked(mounted_name);
            }
            system_info_.current_tool = tool;

            if (slot >= 0) {
                system_info_.current_slot = slot;
                const helix::printer::SlotEntry* entry = slots_.get(slot);
                if (entry != nullptr && entry->info.status != SlotStatus::UNKNOWN) {
                    system_info_.filament_loaded = (entry->info.status == SlotStatus::LOADED);
                }
                return;
            }

            // Mounted but holding nothing: a real state, not a reason to keep a
            // stale slot from whoever was mounted before.
            system_info_.current_slot = -1;
            system_info_.filament_loaded = false;
            return;
        }
    }

    // No carriage, or no signal yet: what the parsers settled on stands.
    if (system_info_.mount_state == MountState::UNKNOWN) {
        return;
    }

    // Mid-change the sources disagree, so nothing is current.
    if (system_info_.mount_state == MountState::CHANGING) {
        return;
    }

    if (system_info_.mount_state == MountState::NONE) {
        // Parked toolheads may hold filament. That makes none of them current (#1229).
        if (system_info_.current_slot != -1 || system_info_.filament_loaded) {
            spdlog::debug("[AMS AFC] Carriage empty — clearing elected slot {} (filament_loaded "
                          "was {})",
                          system_info_.current_slot, system_info_.filament_loaded);
        }
        // Nor does AFC.current_load naming a parked head's lane.
        system_info_.current_tool = -1;
        system_info_.current_slot = -1;
        system_info_.filament_loaded = false;
        return;
    }

    // MOUNTED: the tool on the carriage decides, every frame. Several lanes can feed one extruder,
    // so the lane its own lane_loaded names beats the tool map (#379).
    if (extruder_set_active_slot) {
        return;
    }

    // AFC said in this frame that the toolhead is empty: the tool stays current, with no lane
    // (#1229).
    if (afc_stated_unloaded) {
        // ...unless the mounted extruder names a lane. AFC.current_load is that lane_loaded read
        // through Klipper's active extruder, so where they differ the two have not converged and
        // the extruder's own word is the finer one. Other extruders' lanes do not count: parked
        // heads hold filament as a rule.
        const AfcExtruderSensors* mounted_sensors = nullptr;
        for (const auto& entry : extruder_sensors_) {
            const int tool_num = tool_index_for_extruder_unlocked(entry.first);
            if (tool_num >= 0 && tool_num == system_info_.mounted_tool) {
                mounted_sensors = &entry.second;
                break;
            }
        }

        // No per-extruder evidence at all: nothing contradicts AFC, so believe it.
        if (mounted_sensors == nullptr || mounted_sensors->lane_loaded.empty()) {
            if (system_info_.current_slot != -1 || system_info_.filament_loaded) {
                spdlog::debug("[AMS AFC] AFC reports nothing at the toolhead — mounted T{} elects "
                              "no slot (was {})",
                              system_info_.mounted_tool, system_info_.current_slot);
            }
            system_info_.current_slot = -1;
            system_info_.filament_loaded = false;
            return;
        }
    }

    if (!slots_.is_initialized() || system_info_.mounted_tool < 0) {
        return;
    }
    const int slot = slots_.slot_for_tool(system_info_.mounted_tool);
    if (slot < 0 || slot >= slots_.slot_count()) {
        // Tool is mounted but maps to no lane we know about. Say "unknown"
        // rather than keeping a stale slot from a previous mount.
        system_info_.current_slot = -1;
        system_info_.filament_loaded = false;
        return;
    }
    if (system_info_.current_slot != slot) {
        spdlog::debug("[AMS AFC] Mounted T{} -> slot {} (was {})", system_info_.mounted_tool, slot,
                      system_info_.current_slot);
    }
    system_info_.current_slot = slot;

    // Only when the lane's status is known: UNKNOWN is not "not loaded".
    const helix::printer::SlotEntry* entry = slots_.get(slot);
    if (entry != nullptr && entry->info.status != SlotStatus::UNKNOWN) {
        system_info_.filament_loaded = (entry->info.status == SlotStatus::LOADED);
    }
}

std::optional<helix::ams::TagReading>
AmsBackendAfc::lane_rfid_tag_locked(const std::string& lane_name) const {
    if (const auto cfs = cfs_lane_tags_.find(lane_name); cfs != cfs_lane_tags_.end()) {
        return cfs->second;
    }
    int slot = -1;
    const AfcAceUnit* ace = ace_slot_of_locked(lane_name, slot);
    if (!ace || slot < 0 || static_cast<size_t>(slot) >= ace->slot_tags.size()) {
        return std::nullopt;
    }
    return ace->slot_tags[static_cast<size_t>(slot)];
}

const AmsBackendAfc::AfcAceUnit* AmsBackendAfc::ace_slot_of_locked(const std::string& lane_name,
                                                                   int& slot) const {
    slot = -1;
    for (const auto& unit : unit_infos_) {
        const auto lane = std::find(unit.lanes.begin(), unit.lanes.end(), lane_name);
        if (lane == unit.lanes.end()) {
            continue;
        }
        const auto ace = ace_units_.find(unit.type + " " + unit.name);
        if (ace == ace_units_.end()) {
            return nullptr;
        }
        const auto position = lane_unit_positions_.find(lane_name);
        slot = position != lane_unit_positions_.end() ? position->second - 1
                                                      : static_cast<int>(lane - unit.lanes.begin());
        return &ace->second;
    }
    return nullptr;
}

bool AmsBackendAfc::refresh_lane_motion_locked() {
    bool changed = false;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        auto* entry = slots_.get_mut(i);
        if (!entry) {
            continue;
        }
        const auto sensors = lane_sensors_.find(entry->backend_name);
        const bool known = sensors != lane_sensors_.end();
        int slot = -1;
        const AfcAceUnit* ace = ace_slot_of_locked(entry->backend_name, slot);
        // A lane motor stages a spool just inserted.
        const auto staging_ends = prep_staging_ends_locked(entry->backend_name);
        const bool staging = staging_ends && std::chrono::steady_clock::now() < *staging_ends;
        // AFC leaves a lane Ejecting when its eject stops short (a standalone extruder's, or one
        // that raised); only a busy AFC is winding it back.
        std::string status = known ? sensors->second.status : std::string();
        if (status == "Ejecting" && !ams_action_is_busy(system_info_.action))
            status.clear();
        const LaneMotion motion = lane_motion_for(
            afc::lane_drive(status, staging, ace ? ace->action : std::nullopt, slot),
            known && (sensors->second.prep || sensors->second.load));
        if (entry->info.motion != motion) {
            entry->info.motion = motion;
            changed = true;
        }
    }
    return changed;
}

std::string AmsBackendAfc::tag_lane_name(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slots_.name_of(slot_index);
}

void AmsBackendAfc::refresh_tag_readings_locked() {
    tag_readings_.clear();
    for (int i = 0; i < slots_.slot_count(); ++i) {
        // Only what the spool's tag states: a TD-1 color is the slot's scan.
        if (auto tag = lane_rfid_tag_locked(slots_.name_of(i)); tag && !tag->empty()) {
            tag_readings_.emplace(i, std::move(*tag));
        }
    }
}

} // namespace helix
