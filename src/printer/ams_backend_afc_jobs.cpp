// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Jobs: loads, tool changes, ejects, lane moves, bypass and a unit's dryer.

#include "ace_slot_parse.h"
#include "ams_backend_afc_internal.h"
#include "ams_bypass_policy.h"
#include "core/error_reporting.h"
#include "core/update_queue.h"
#include "dryer_request.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>

namespace helix {

using namespace ams_backend_afc_detail;

const AmsBackendAfc::AfcAceUnit* AmsBackendAfc::ace_unit_locked(int unit) const {
    if (unit < 0 || static_cast<size_t>(unit) >= system_info_.units.size()) {
        return nullptr;
    }
    const auto it = ace_units_.find(system_info_.units[static_cast<size_t>(unit)].name);
    return it != ace_units_.end() && it->second.has_dryer ? &it->second : nullptr;
}

std::optional<AmsBackendAfc::UnitDryer> AmsBackendAfc::unit_dryer_locked(int unit) const {
    if (const AfcAceUnit* ace = ace_unit_locked(unit)) {
        return UnitDryer{ace->name, ace->dryer, false};
    }
    if (unit < 0 || static_cast<size_t>(unit) >= system_info_.units.size()) {
        return std::nullopt;
    }
    const auto it = bambu_units_.find(system_info_.units[static_cast<size_t>(unit)].name);
    if (it == bambu_units_.end() || !it->second.dryer.supported) {
        return std::nullopt;
    }
    return UnitDryer{it->second.name, it->second.dryer, true};
}

std::optional<DryerInfo> AmsBackendAfc::dryer_locked(int unit) const {
    const auto found = unit_dryer_locked(unit);
    return found ? std::optional(found->dryer) : std::nullopt;
}

AmsError AmsBackendAfc::unit_dryer_gcode_locked(int unit, const char* ace_command,
                                                const char* bambu_command,
                                                std::string& gcode) const {
    const auto found = unit_dryer_locked(unit);
    if (!found) {
        return AmsErrorHelper::not_supported("Dryer");
    }
    if (!IMoonrakerAPI::is_safe_gcode_param(found->name)) {
        return AmsErrorHelper::invalid_parameter("unit name " + found->name);
    }
    gcode = fmt::format("{} UNIT={}", found->bambu ? bambu_command : ace_command, found->name);
    return AmsErrorHelper::success();
}

AmsError AmsBackendAfc::dryer_start_gcode_locked(const DryingRequest& request,
                                                 std::string& gcode) const {
    // AFC runs it as a script of its own, behind whatever load is under way.
    if (AmsError refused = ready_for_locked(Need::Idle); !refused.success()) {
        return refused;
    }
    AmsError named =
        unit_dryer_gcode_locked(request.unit, "AFC_ACE_DRY", "AFC_BAMBU_HEATER_START", gcode);
    const auto found = unit_dryer_locked(request.unit);
    gcode += fmt::format(" TEMP={} {}={}{}", static_cast<int>(request.temp_c),
                         found && found->bambu ? "TIME" : "DURATION", request.duration_min,
                         request.rotate ? " ROTATE=1" : "");
    return named;
}

AmsError AmsBackendAfc::dryer_stop_gcode_locked(int unit, std::string& gcode) const {
    return unit_dryer_gcode_locked(unit, "AFC_ACE_DRY_STOP", "AFC_BAMBU_HEATER_STOP", gcode);
}

bool AmsBackendAfc::supports_tool_park() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return has_toolchanger_unit_locked();
}

// Filament Operations

AmsError AmsBackendAfc::execute_gcode_notify(const std::string& gcode,
                                             const std::string& success_msg,
                                             const std::string& error_prefix,
                                             helix::SharedCallback<void()> on_success) {
    if (!api_) {
        return AmsErrorHelper::not_connected("IMoonrakerAPI not available");
    }

    spdlog::info("[AMS AFC] Executing G-code: {}", gcode);

    // Both callbacks run on the WebSocket thread; the toasts queue themselves to main.
    api_->execute_gcode(
        gcode,
        [success_msg, on_success]() {
            if (!success_msg.empty()) {
                NOTIFY_SUCCESS("{}", success_msg);
            }
            if (on_success) {
                on_success();
            }
        },
        [gcode, error_prefix](const MoonrakerError& err) {
            if (err.type == MoonrakerErrorType::TIMEOUT) {
                spdlog::warn("[AMS AFC] G-code response timed out (may still be running): {}",
                             gcode);
                if (!error_prefix.empty()) {
                    // On the main thread: a language switch there frees what lv_tr() returns.
                    helix::ui::run_on_main("AmsBackendAfc::gcode_timeout", [error_prefix]() {
                        NOTIFY_WARNING(::fmt::runtime(lv_tr("{} — response timed out")),
                                       error_prefix);
                    });
                }
            } else if (!error_prefix.empty()) {
                NOTIFY_ERROR("{}: {}", error_prefix, err.message);
            } else {
                spdlog::error("[AMS AFC] G-code failed: {} - {}", gcode, err.message);
            }
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs);

    return AmsErrorHelper::success();
}

bool AmsBackendAfc::bypass_strand_at_toolhead_locked() const {
    // A toolchanger's parked heads hold their own filament, and which head a
    // bypass strand runs to is not published, so only a single head can confirm.
    const AfcExtruderSensors* head = extruder_sensors_for_lane_unlocked("");
    return bypass_active_ && num_extruders_ <= 1 && toolhead_sensor_known_fitted() &&
           head != nullptr && (head->tool_start || head->tool_end);
}

AmsError AmsBackendAfc::lane_load_refusal_locked() const {
    // With bypass on AFC refuses every load, with no G-code error, and a virtual bypass stays on
    // after its spool is gone.
    if (!bypass_active_) {
        return AmsErrorHelper::success();
    }
    // A hardware switch cannot be turned off from the screen, and a strand at the toolhead has to
    // come out first.
    if (system_info_.has_hardware_bypass_sensor || bypass_strand_at_toolhead_locked()) {
        return AmsError(AmsResult::WRONG_STATE, "Lane load refused: bypass filament present",
                        lv_tr("Bypass filament is loaded"),
                        lv_tr("Remove the bypass spool from the toolhead first"));
    }
    return AmsError(AmsResult::WRONG_STATE, "Lane load refused: bypass mode is on",
                    lv_tr("Bypass mode is on"), lv_tr("Turn off bypass mode to load from a lane"));
}

void AmsBackendAfc::cool_lane_nozzle_locked(int slot_index, JobPlan& plan) const {
    plan.nozzle_done = true;
    const auto* entry = slots_.get(slot_index);
    // Until configfile answers, a lane may carry AFC's own section name, which heats nothing.
    if (entry && helix::tool_number_for_extruder(entry->info.extruder_name)) {
        plan.heater = entry->info.extruder_name;
    }
}

AmsError AmsBackendAfc::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    switch (want.kind) {
    case JobKind::Load:
        return plan_load_locked(want, plan);
    case JobKind::Unload: {
        // filament_loaded speaks only for the mounted head: a named lane seated in another head
        // unloads too.
        const helix::printer::SlotEntry* entry = slots_.get(want.target);
        const bool lane_seated = entry != nullptr && entry->info.status == SlotStatus::LOADED;
        if (!system_info_.filament_loaded && !lane_seated) {
            return AmsErrorHelper::not_loaded();
        }
        // With LANE, AFC picks up that lane's tool first; without it, it unloads the active
        // lane (#999). A sentinel names no lane.
        const std::string lane = slots_.name_of(want.target);
        plan.gcode = lane.empty() ? "TOOL_UNLOAD" : "TOOL_UNLOAD LANE=" + lane;
        plan.action = AmsAction::UNLOADING;
        cool_lane_nozzle_locked(lane.empty() ? system_info_.current_slot : want.target, plan);
        break;
    }
    case JobKind::ChangeTool:
        if (AmsError refused = plan_tool_change_locked(want.target, plan); !refused.success()) {
            return refused;
        }
        break;
    case JobKind::Park:
        if (!has_toolchanger_unit_locked()) {
            return not_offered(want);
        }
        if (system_info_.mount_state == MountState::CHANGING) {
            return AmsErrorHelper::busy("tool change");
        }
        if (system_info_.mount_state != MountState::MOUNTED) {
            return AmsErrorHelper::not_loaded();
        }
        // Never raw UNSELECT_TOOL: AFC's own also updates its extruder status, lane LEDs and
        // active spool.
        plan.gcode = "AFC_UNSELECT_TOOL";
        plan.action = AmsAction::UNLOADING;
        break;
    case JobKind::Cancel:
        plan.gcode = "RESET_FAILURE";
        return AmsErrorHelper::success();
    case JobKind::Recover:
    case JobKind::Reset:
        plan.gcode = "AFC_RESET";
        plan.needs_idle = want.kind == JobKind::Reset;
        return AmsErrorHelper::success();
    case JobKind::BypassOn:
    case JobKind::BypassOff:
        return plan_bypass_locked(want.kind == JobKind::BypassOn, plan);
    default: // Select too: only CHANGE_TOOL loads filament, and nothing selects without loading
        return not_offered(want);
    }
    plan.firmware_phases = true;
    plan.home_first = true;
    return AmsErrorHelper::success();
}

AmsError AmsBackendAfc::plan_load_locked(const JobRequest& want, JobPlan& plan) const {
    const int slot_index = want.target;
    if (AmsError refusal = lane_load_refusal_locked(); !refusal) {
        return refusal;
    }
    const auto* entry = slots_.get(slot_index);
    if (entry && entry->info.status == SlotStatus::EMPTY) {
        return AmsErrorHelper::slot_not_available(lane_noun(), slot_index);
    }
    const std::string lane = slots_.name_of(slot_index);
    if (lane.empty()) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
    }
    // By lane on every machine: AFC finds the lane's extruder and swaps to that head itself. A
    // T number is no name for a lane, since SET_MAP moves it and several lanes can feed a head.
    plan.gcode = "CHANGE_TOOL LANE=" + lane;
    plan.action = AmsAction::LOADING;
    plan.target_slot = slot_index;
    cool_lane_nozzle_locked(slot_index, plan);
    if (want.head >= 0) {
        const std::vector<std::string> extruders = switch_extruders_locked(lane);
        const auto chosen =
            std::find_if(extruders.begin(), extruders.end(), [&](const std::string& extruder) {
                return head_of_extruder_unlocked(extruder) == want.head;
            });
        if (chosen == extruders.end()) {
            return AmsErrorHelper::invalid_parameter("head " + std::to_string(want.head));
        }
        // The first is where the lane loads already.
        if (chosen != extruders.begin()) {
            if (!IMoonrakerAPI::is_safe_gcode_param(*chosen)) {
                return AmsErrorHelper::invalid_parameter("extruder " + *chosen);
            }
            // The switch moves the lane to the chosen extruder first, unloading it where it is
            // loaded. In a paused print AFC answers ok to a move it refused.
            plan.first = fmt::format("AFC_BRIDGEBOX_SWITCH_ASSIGN LANE={} EXTRUDER={} UNLOAD=1",
                                     lane, *chosen);
            plan.first_head = want.head;
            plan.first_lane = lane;
            const std::string& heater = heads_[static_cast<size_t>(want.head)].klipper;
            plan.heater = helix::tool_number_for_extruder(heater) ? heater : std::string();
        }
    }
    plan.firmware_phases = true;
    plan.home_first = true;
    return AmsErrorHelper::success();
}

AmsError AmsBackendAfc::send_job(const JobPlan& plan, helix::SharedCallback<void()> ran,
                                 helix::SharedCallback<void(const MoonrakerError&)> failed,
                                 helix::SharedCallback<void(const MoonrakerError&)> not_sent,
                                 helix::SharedCallback<bool()> still_wanted) {
    if (plan.first.empty()) {
        return AmsEngineBackend::send_job(plan, std::move(ran), std::move(failed),
                                          std::move(not_sent), std::move(still_wanted));
    }
    JobPlan move = plan;
    move.gcode = plan.first;
    const bool paused =
        api_ && api_->printer_state().print_state().get_print_lifecycle() == PrintState::Paused;
    const auto load = [this, plan, ran, failed, not_sent, still_wanted]() {
        if (!still_wanted()) {
            return;
        }
        // The assign can take minutes, and a print may have started meanwhile.
        if (!refuse_load_if_printing().success()) {
            not_sent(MoonrakerError::refusal(
                "CHANGE_TOOL", TR_NOOP("Cannot run filament operation while printing")));
            return;
        }
        // A load that cannot go out is told to `failed`, as nobody is left to return it to.
        AmsEngineBackend::send_job(plan, ran, failed, not_sent, still_wanted);
    };
    // Unanswered for so long, the assign may still run: wait for its end, then say what came of it.
    auto token = lifetime_.token();
    const auto assign_failed = [this, token, failed, not_sent](const MoonrakerError& err) {
        if (!err.command_may_still_run()) {
            failed(err);
            return;
        }
        token.defer("AmsBackendAfc::assign_overdue", [this, failed, not_sent]() {
            wait_out_script(
                [not_sent]() {
                    not_sent(MoonrakerError::refusal(
                        "AFC_BRIDGEBOX_SWITCH_ASSIGN",
                        TR_NOOP("Switching toolheads took too long, so nothing was loaded")));
                },
                failed);
        });
    };
    return AmsEngineBackend::send_job(
        move,
        [this, plan, paused, load, not_sent]() {
            // A Resume sent during the assign, from any screen, waits in Klipper's queue behind it:
            // once the queue is through, Klipper says whether the print is still paused.
            wait_out_script(
                [this, plan, paused, load, not_sent]() {
                    confirm_lane_feeds(plan.first_lane, plan.first_head, paused, load, not_sent);
                },
                not_sent);
        },
        assign_failed, not_sent, still_wanted);
}

void AmsBackendAfc::confirm_lane_feeds(
    const std::string& lane, int head, bool paused, helix::SharedCallback<void()> moved,
    helix::SharedCallback<void(const MoonrakerError&)> not_moved) {
    std::string object;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [name, sw] : switches_) {
            if (sw.lanes.count(lane) != 0) {
                object = "AFC_BridgeBox_switch " + name;
            }
        }
    }
    const auto stayed = [not_moved]() {
        not_moved(MoonrakerError::refusal(
            "AFC_BRIDGEBOX_SWITCH_ASSIGN",
            TR_NOOP("The lane did not switch toolheads, so nothing was loaded")));
    };
    if (!client_ || object.empty()) {
        stayed();
        return;
    }
    auto token = lifetime_.token();
    // Asked, not read from the last frame: the frame with the move can come after the answer to
    // the command that made it.
    client_->send_jsonrpc(
        "printer.objects.query",
        json_util::objects_params(json_util::null_object({object.c_str(), "pause_resume"})),
        [this, token, lane, object, head, paused, moved, not_moved,
         stayed](const nlohmann::json& response) {
            token.defer("AmsBackendAfc::confirm_lane_feeds", [this, lane, object, head, paused,
                                                              moved, not_moved, stayed,
                                                              response]() {
                const auto* still_paused =
                    json_util::find_path(response, "result", "status", "pause_resume", "is_paused");
                if (paused && still_paused && still_paused->is_boolean() &&
                    !still_paused->get<bool>()) {
                    not_moved(MoonrakerError::refusal(
                        "CHANGE_TOOL", TR_NOOP("Not run: the print is no longer paused")));
                    return;
                }
                const auto* now = json_util::find_path(response, "result", "status", object.c_str(),
                                                       "lanes", lane.c_str());
                bool feeds = false;
                if (now && now->is_string()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    feeds = head_of_extruder_unlocked(now->get<std::string>()) == head;
                }
                if (feeds) {
                    moved();
                } else {
                    stayed();
                }
            });
        },
        [token, not_moved](const MoonrakerError& err) {
            token.defer("AmsBackendAfc::confirm_lane_feeds_error",
                        [not_moved, err]() { not_moved(err); });
        });
}

AmsError AmsBackendAfc::plan_bypass_locked(bool on, JobPlan& plan) const {
    if (on) {
        plan.needs_idle = true;
        if (!helix::bypass_available_for(system_info_)) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                            lv_tr("This AFC system does not support bypass mode"), "");
        }
        // AFC would answer OK and change nothing.
        if (system_info_.filament_loaded) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is loaded at the toolhead. Unload it before enabling "
                                  "bypass."),
                            "");
        }
    } else {
        if (!bypass_active_) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not active",
                            lv_tr("Bypass mode is not currently active"), "");
        }
        // With bypass off AFC would feed a lane into the strand still in the toolhead.
        if (bypass_strand_at_toolhead_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Unload bypass filament first",
                            lv_tr("Bypass filament is at the toolhead. Unload it before turning "
                                  "off bypass."),
                            "");
        }
    }
    plan.gcode = fmt::format("SET_FILAMENT_SENSOR SENSOR={} ENABLE={}",
                             system_info_.has_hardware_bypass_sensor ? "bypass" : "virtual_bypass",
                             on ? 1 : 0);
    return AmsErrorHelper::success();
}

void AmsBackendAfc::on_job_ended_locked(JobKind kind, const JobPlan& /*plan*/, JobOutcome outcome) {
    if (outcome != JobOutcome::Ran) {
        return;
    }
    const char* done = nullptr;
    if (kind == JobKind::Recover) {
        done = TR_NOOP("AFC recovery complete");
    } else if (kind == JobKind::Reset) {
        done = TR_NOOP("AFC reset complete");
    } else if (kind == JobKind::Cancel) {
        done = TR_NOOP("AFC failure reset complete");
        clear_failure_locked();
    }
    if (done) {
        helix::ui::queue_update("AmsBackendAfc::job_done",
                                [done] { NOTIFY_SUCCESS("{}", lv_tr(done)); });
    }
}

namespace {
/// On a toolchanger this mounts the head the tool's lane feeds and moves no filament; elsewhere
/// AFC's T<n> swaps filament. Empty where the lane names no extruder yet.
std::string tool_change_gcode(bool toolchanger, const std::string& lane_extruder, int tool_number) {
    if (toolchanger) {
        // HEAD_LABEL_OK: AFC's tool change: a toolchanger mounts the lane's extruder, any other rig
        // runs the lane's own T<n>
        return lane_extruder.empty() ? std::string() : "AFC_SELECT_TOOL TOOL=" + lane_extruder;
    }
    return "T" + std::to_string(tool_number);
}
} // namespace

std::string AmsBackendAfc::head_select_gcode(int tool) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!tool_registered_locked(tool)) {
        return {};
    }
    std::string lane_extruder;
    const int lane = lane_carrying_tool_locked(tool);
    if (const auto* entry = lane >= 0 ? slots_.get(lane) : nullptr) {
        lane_extruder = entry->info.extruder_name;
    }
    return tool_change_gcode(has_toolchanger_unit_locked(), lane_extruder, tool);
}

AmsError AmsBackendAfc::plan_tool_change_locked(int tool_number, JobPlan& plan) const {
    if (!tool_registered_locked(tool_number)) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    const int lane = lane_carrying_tool_locked(tool_number);
    const auto* entry = lane >= 0 ? slots_.get(lane) : nullptr;
    const std::string lane_extruder = entry ? entry->info.extruder_name : std::string();
    const bool toolchanger = has_toolchanger_unit_locked();
    plan.gcode = tool_change_gcode(toolchanger, lane_extruder, tool_number);
    // Every state of AFC's tool change reads as SELECTING, and so does its time limit.
    plan.action = AmsAction::SELECTING;
    if (!toolchanger) {
        // T<n> runs CHANGE_TOOL.
        plan.target_slot = lane;
        if (!has_toolchanger_unit_locked()) { // there it only mounts a head
            cool_lane_nozzle_locked(lane, plan);
        }
        return lane_load_refusal_locked();
    }
    if (lane_extruder.empty()) {
        return AmsErrorHelper::invalid_parameter(
            "T" + std::to_string(tool_number) +
            " has no lane with a known extruder; cannot choose a toolhead");
    }
    // Sent all the same: the config is the only evidence, and a wrong refusal blocks a working
    // printer where a wrong send only waits.
    if (!head_is_mountable_locked(lane_extruder) &&
        unmountable_head_warned_.insert(lane_extruder).second) {
        spdlog::warn("[AMS AFC] T{} feeds {}, whose AFC_extruder sets no toolchanger_unit; AFC "
                     "will not mount it",
                     tool_number, lane_extruder);
    }
    return AmsErrorHelper::success();
}

bool AmsBackendAfc::lane_hand_feedable(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string lane = slots_.name_of(slot_index);
    for (const AfcUnitInfo& unit : unit_infos_) {
        if (std::find(unit.lanes.begin(), unit.lanes.end(), lane) != unit.lanes.end()) {
            const AfcUnitTypeRow* row = afc_unit_type_row(unit.type);
            return row && row->hand_feedable;
        }
    }
    return false;
}

std::optional<float> AmsBackendAfc::lane_hub_distance_mm(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto sensors = lane_sensors_.find(slots_.name_of(slot_index));
    if (sensors == lane_sensors_.end() || !(sensors->second.dist_hub > 0.0f)) {
        return std::nullopt;
    }
    return sensors->second.dist_hub;
}

AmsError AmsBackendAfc::move_lane(int slot_index, float distance_mm,
                                  std::function<void(bool moved)> on_done) {
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, slots_.slot_count() - 1);
        }
    }
    // LANE_MOVE rejects a zero distance.
    if (!std::isfinite(distance_mm) || distance_mm == 0.0f) {
        return AmsErrorHelper::command_failed("LANE_MOVE", "zero or non-finite distance");
    }
    // DISTANCE is read with get_float (AFC.py cmd_LANE_MOVE). The reply comes once
    // the move has run, or with the refusal.
    helix::SharedCallback<void(bool)> done = std::move(on_done);
    return execute_gcode(
        fmt::format("LANE_MOVE LANE={} DISTANCE={:g}", lane_name, distance_mm),
        [done]() {
            if (done) {
                done(true);
            }
        },
        [done](const MoonrakerError& err) {
            if (done) {
                // A timeout or a lost socket says nothing about a move already started.
                done(err.command_may_still_run(true));
            }
        });
}

float AmsBackendAfc::jog_travel_limit_mm(int /*slot_index*/) const {
    return kHubClearMoveMm + kJogTravelMarginMm;
}

bool AmsBackendAfc::load_completed(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::string lane = slots_.name_of(slot_index);
    if (lane.empty() || toolhead_lane_ != lane) {
        return false;
    }
    // error_state stays set until AFC_RESUME, so the action says it: Idle after a load that
    // finished, Error on the lane after one that did not.
    if (system_info_.action == AmsAction::LOADING || system_info_.action == AmsAction::ERROR) {
        return false;
    }
    const auto sensors = lane_sensors_.find(lane);
    return sensors == lane_sensors_.end() || sensors->second.status != "Error";
}

AmsError AmsBackendAfc::eject_lane(int slot_index) {
    // AFC decides whether the lane may unload: its conditions differ by version and the version
    // cannot be read (#1258). On v1.2.0 it only logs "Lane is loaded in toolhead", so that refusal
    // is silent here. The print check stays, since every AFC version has it and the menu grays the
    // button by it.
    std::string lane_name;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (AmsError refused = ready_for_locked(Need::NoPrint); !refused.success()) {
            return refused;
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }

        lane_name = slots_.name_of(slot_index);
        if (lane_name.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                system_info_.total_slots - 1);
        }
    }

    return enqueue_lane_unload(lane_name);
}

AmsError AmsBackendAfc::enqueue_lane_unload(const std::string& lane_name) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!eject_queue_.empty()) {
            if (eject_queue_.back() != lane_name) { // a repeated tap
                eject_queue_.push_back(lane_name);
            }
            return AmsErrorHelper::success();
        }
        eject_queue_.push_back(lane_name);
    }
    return send_next_eject();
}

AmsError AmsBackendAfc::send_next_eject() {
    std::string lane;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // AFC reports Idle between two ejects, so the queue is the operation Cancel reaches.
        system_info_.hidden_operation = !eject_queue_.empty();
        lane = eject_queue_.empty() ? std::string() : eject_queue_.front();
        system_info_.operation_working_slot = lane.empty() ? -1 : slots_.index_of(lane);
    }
    emit_event(EVENT_STATE_CHANGED);
    if (lane.empty()) {
        return AmsErrorHelper::success();
    }
    const auto over = [this] {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            eject_queue_.pop_front();
        }
        send_next_eject();
    };
    return execute_gcode(
        "LANE_UNLOAD LANE=" + lane, over, [over](const MoonrakerError&) { over(); },
        /*silent=*/false);
}

void AmsBackendAfc::drop_waiting_ejects_locked() {
    // The first is with Klipper already; its answer empties the queue.
    if (eject_queue_.size() > 1) {
        spdlog::info("[AMS AFC] Dropping {} waiting LANE_UNLOAD", eject_queue_.size() - 1);
        eject_queue_.resize(1);
    }
}

AmsError AmsBackendAfc::do_cancel() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        drop_waiting_ejects_locked();
        if (system_info_.action == AmsAction::IDLE) {
            return AmsErrorHelper::success(); // the queue was all there was
        }
    }
    return AmsEngineBackend::do_cancel();
}

// Bypass Mode Operations

bool AmsBackendAfc::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bypass_active_;
}

AmsError AmsBackendAfc::can_load_lane(int /*slot_index*/) const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A strand the toolhead sensor confirms is plan_load()'s BypassLoaded
    // refusal, which reads the same filament_loaded.
    if (bypass_strand_at_toolhead_locked()) {
        return AmsErrorHelper::success();
    }
    return lane_load_refusal_locked();
}

} // namespace helix
