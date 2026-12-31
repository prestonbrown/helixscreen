// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cold_pull_runner.h"

#include "ui_manual_pull_prompt.h"
#include "ui_modal.h"
#include "ui_temperature_utils.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "core/timer_guard.h"
#include "fan_gcode.h"
#include "filament_op_heater.h"
#include "filament_sensor_manager.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "material_settings_manager.h"
#include "moonraker_error.h"
#include "panel_widget_manager.h"
#include "post_op_cooldown_manager.h"
#include "printer_fan_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "target_tool.h"
#include "temperature_controller.h"
#include "tool_change_request.h"
#include "tool_state.h"
#include "toolhead_homing.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "hv/json.hpp"

namespace helix::ui {

namespace {

constexpr uint32_t kTickMs = 1000;
constexpr const char* kLogTag = "[ColdPull]";
/// How long a start waits for the chosen tool: homing, putting one tool back and taking
/// the next.
constexpr std::chrono::minutes kToolChangeTimeout{4};

/// The part fan this head's tip cools under: its tool's own, else the printer's.
/// Empty when the screen may not command it.
std::string commandable_part_fan(PrinterState& state) {
    std::string fan;
    if (const ToolInfo* tool = ToolState::instance().active_tool();
        tool && tool->fan_name && !tool->fan_name->empty()) {
        fan = *tool->fan_name;
    } else {
        fan = state.fan_state().classify_primary_fans().part;
    }
    if (fan.empty() || fan_gcode(fan, 0).empty()) {
        return {};
    }
    return fan;
}

/// Whether a tool number says which head is on the carriage. On a lane system over fixed
/// heads it names a lane: with nothing loaded the active tool is a guess, and sending T<n>
/// loads filament.
bool tools_name_heads() {
    if (!ToolState::instance().tools_are_lanes()) {
        return true;
    }
    const AmsBackend* backend = AmsState::instance().get_backend();
    return backend && backend->carriage_can_be_empty();
}

/// The physical head on the carriage, or -1.
int mounted_head() {
    const ToolState& tools = ToolState::instance();
    return head_index_for_tool(tools.physical_heads(), tools.active_tool_index());
}

/// Whether @p heater's head is on the carriage. A single head always is. Where heads dock,
/// Klipper keeps naming the last extruder active after a park, so its word alone does not say.
bool head_is_mounted(const std::string& heater, const PrinterState& state) {
    const ToolState& tools = ToolState::instance();
    if (!tools.has_multiple_toolheads()) {
        return true;
    }
    if (!tools_name_heads()) {
        return state.temperature_state().active_extruder_name() == heater;
    }
    return tools.extruder_name_for_tool(tools.active_tool_index()) == heater;
}

} // namespace

ColdPullRefusal cold_pull_refusal(PrintState lifecycle, bool preheat_pending, bool klippy_ready,
                                  bool head_mounted, bool head_has_heater, bool running) {
    if (job_holds_machine(lifecycle)) {
        return ColdPullRefusal::JobHoldsMachine;
    }
    if (preheat_pending) {
        return ColdPullRefusal::PreheatPending;
    }
    if (!klippy_ready) {
        return ColdPullRefusal::NotReady;
    }
    if (!head_mounted) {
        return ColdPullRefusal::NoTool;
    }
    if (!head_has_heater) {
        return ColdPullRefusal::NoHeater;
    }
    if (running) {
        return ColdPullRefusal::Running;
    }
    return ColdPullRefusal::Ok;
}

ColdPullRunner* get_cold_pull_runner() {
    return PanelWidgetManager::instance().shared_resource<ColdPullRunner>();
}

ColdPullRunner::ColdPullRunner(PrinterState& state, Clock clock)
    : state_(state), clock_(std::move(clock)) {
    material_ = MaterialSettingsManager::instance().get_cold_pull_material();
    setup_temps_ = MaterialSettingsManager::instance().get_cold_pull_temps(material_);
}

ColdPullRunner::~ColdPullRunner() {
    if (running()) {
        spdlog::info("{} Shutting down mid-pull: heater off, fan restored", kLogTag);
        apply(flow_->exit_actions(job_holds_machine(state_.print_state().get_print_lifecycle())));
    }
    watch(false);
    forget_tool_change();
    target_tool_observer_.reset();
    lifetime_.invalidate();
    awake_.reset();
    if (subjects_initialized_) {
        subjects_initialized_ = false;
        subjects_.deinit_all();
    }
}

void ColdPullRunner::before_disconnect() {
    // The printer is reachable but its answer would land after the disconnect.
    if (owed_ && owed_query_in_flight_) {
        finish_owed_from_subject();
    }
    owed_.reset();
    owed_query_in_flight_ = false;
    forget_tool_change();
    if (running()) {
        spdlog::info("{} Disconnecting mid-pull: heater off, fan restored", kLogTag);
        apply(flow_->exit_actions(job_holds_machine(state_.print_state().get_print_lifecycle())));
        (void)flow_->disconnected();
        after_event();
    }
    sync_heater_cleanup_pending();
    watch(false);
}

void ColdPullRunner::sync_heater_cleanup_pending() {
    // An owed cleanup counts only with its query out: before_disconnect() can send it
    // then, and with the link down no shutdown could.
    heater_hold_.set((running() && flow_->owned_target_c().value_or(0) != 0) ||
                     owed_query_in_flight_);
}

ColdPullRunner::TimePoint ColdPullRunner::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

void ColdPullRunner::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(stage_, 0, "cold_pull_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(feed_stage_, 0, "cold_pull_feed_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(pass_, 1, "cold_pull_pass", subjects_);
    UI_MANAGED_SUBJECT_INT(end_reason_, 0, "cold_pull_end_reason", subjects_);
    UI_MANAGED_SUBJECT_INT(has_fan_, 1, "cold_pull_has_fan", subjects_);
    UI_MANAGED_SUBJECT_INT(can_home_park_, 0, "cold_pull_can_home_park", subjects_);
    UI_MANAGED_SUBJECT_INT(busy_, 0, "cold_pull_busy", subjects_);
    UI_MANAGED_SUBJECT_INT(toolhead_loaded_, 0, "cold_pull_toolhead_loaded", subjects_);
    UI_MANAGED_SUBJECT_INT(feed_mode_, 0, "cold_pull_feed_mode", subjects_);
    UI_MANAGED_SUBJECT_INT(lane_needs_reseat_, 0, "cold_pull_lane_needs_reseat", subjects_);
    UI_MANAGED_SUBJECT_INT(material_subject_, static_cast<int>(material_), "cold_pull_material",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(hold_pressure_, 0, "cold_pull_hold_pressure", subjects_);
    UI_MANAGED_SUBJECT_INT(refusal_, 0, "cold_pull_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(nozzle_choice_, 0, "cold_pull_nozzle_choice", subjects_);
    UI_MANAGED_SUBJECT_INT(changing_tool_, 0, "cold_pull_changing_tool", subjects_);
    UI_MANAGED_SUBJECT_INT(progress_, 0, "cold_pull_progress", subjects_);
    UI_MANAGED_SUBJECT_STRING(soak_text_, soak_text_buf_, "", "cold_pull_soak_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(pull_text_, pull_text_buf_, "", "cold_pull_pull_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(temp_text_, temp_text_buf_, "", "cold_pull_temp_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(pass_text_, pass_text_buf_, "", "cold_pull_pass_text", subjects_);
    subjects_initialized_ = true;
    publish_setup();
}

bool ColdPullRunner::printer_ready() const {
    return printer_reachable(state_);
}

ColdPullRefusal ColdPullRunner::can_start() const {
    const std::string& extruder = state_.temperature_state().active_extruder_name();
    return refusal_for(extruder, head_is_mounted(extruder, state_));
}

ColdPullRefusal ColdPullRunner::setup_refusal() const {
    return offers_nozzle_choice() ? refusal_for(setup_heater(), true) : can_start();
}

ColdPullRefusal ColdPullRunner::refusal_for(const std::string& extruder, bool mounted) const {
    const FilamentOpHeater* heater = get_filament_op_heater();
    auto& temps = state_.temperature_state();
    const bool has_heater = !extruder.empty() && temps.get_extruder_temp_subject(extruder);
    return cold_pull_refusal(state_.print_state().get_print_lifecycle(),
                             heater && heater->pending(), printer_ready(), mounted, has_heater,
                             running());
}

void ColdPullRunner::prepare_setup() {
    if (running()) {
        return;
    }
    flow_.reset();
    awake_.reset();
    forget_tool_change();
    target_tool_observer_.reset();
    if (offers_nozzle_choice()) {
        // Another nozzle's range may differ: Setup's numbers follow the one aimed at.
        auto& target = TargetTool::instance();
        target.attach(state_);
        target_tool_observer_ = observe<int>(
            target.subject(), this,
            [](ColdPullRunner* self, int) {
                if (!self->running()) {
                    self->publish_setup();
                }
            },
            target.get_subjects_lifetime());
    }
    if (subjects_initialized_) {
        lv_subject_set_int(&stage_, static_cast<int>(ColdPullStage::Setup));
        lv_subject_set_int(&end_reason_, 0);
        lv_subject_set_int(&refusal_, static_cast<int>(setup_refusal()));
    }
    publish_setup();
}

bool ColdPullRunner::running() const {
    return flow_ && flow_->stage() != ColdPullStage::Setup && !flow_->ended();
}

ColdPullRefusal ColdPullRunner::start(ColdPullMaterial material, ColdPullTemps temps,
                                      bool hold_pressure) {
    const ColdPullRefusal refusal = can_start();
    if (subjects_initialized_) {
        lv_subject_set_int(&refusal_, static_cast<int>(refusal));
    }
    if (refusal != ColdPullRefusal::Ok) {
        spdlog::info("{} Start refused ({})", kLogTag, static_cast<int>(refusal));
        return refusal;
    }

    auto& temps_state = state_.temperature_state();
    ColdPullParams p;
    p.heater = temps_state.active_extruder_name();
    SafetyLimits limits;
    if (auto* api = get_moonraker_api()) {
        limits = api->get_safety_limits();
    }
    p.floor_c = temperature::extrusion_floor_c(limits, p.heater);
    p.temps = clamp_for(temps, p.heater);
    p.part_fan = commandable_part_fan(state_);
    if (!p.part_fan.empty()) {
        lv_subject_t* speed = state_.fan_state().get_fan_speed_subject(p.part_fan);
        p.prior_fan_percent = speed ? lv_subject_get_int(speed) : 0;
    }
    p.homed = toolhead_is_homed(state_);
    p.has_park_macro = !StandardMacros::instance().get(StandardMacroSlot::ParkToolhead).is_empty();
    p.toolhead_loaded = AmsState::instance().lane_seated();
    p.hold_pressure = hold_pressure;

    spdlog::info("{} Start: {} soak {}°C pull {}°C, fan '{}' (was {}%), floor {}°C, homed {}, "
                 "park macro {}, lane seated {}, hold pressure {}",
                 kLogTag, p.heater, p.temps.soak_c, p.temps.pull_c, p.part_fan, p.prior_fan_percent,
                 p.floor_c, p.homed, p.has_park_macro, p.toolhead_loaded, p.hold_pressure);
    (void)material;
    // A cleanup still owed to this printer goes out before the new pull heats.
    if (owed_) {
        finish_owed_from_subject();
    }
    ++flow_gen_;
    flow_.emplace(std::move(p));
    flow_head_ = mounted_head();
    watch(true);
    apply(flow_->start(now()));
    after_event();
    return ColdPullRefusal::Ok;
}

void ColdPullRunner::watch(bool on) {
    temp_observer_.reset();
    target_observer_.reset();
    lifecycle_observer_.reset();
    connection_observer_.reset();
    klippy_observer_.reset();
    sensor_observer_.reset();
    tool_observer_.reset();
    cancel_tick_timer();
    if (!on) {
        return;
    }
    auto& temps = state_.temperature_state();
    const SubjectLifetime life = state_.get_subjects_lifetime();
    // The heater chosen at start, not the active one: a tool change elsewhere must
    // not leave this head at the soak while the pull follows another.
    const std::string& heater = flow_->params().heater;
    SubjectLifetime temp_life;
    SubjectLifetime target_life;
    if (lv_subject_t* temp = temps.get_extruder_temp_subject(heater, temp_life)) {
        temp_observer_ = observe<int>(
            temp, this, [](ColdPullRunner* self, int) { self->on_temperature(); }, temp_life);
    }
    if (lv_subject_t* target = temps.get_extruder_target_subject(heater, target_life)) {
        target_observer_ = observe<int>(
            target, this, [](ColdPullRunner* self, int) { self->on_temperature(); }, target_life);
    }
    lifecycle_observer_ = observe<int>(
        state_.print_state().get_print_lifecycle_subject(), this,
        [](ColdPullRunner* self, int) { self->on_lifecycle(); }, life);
    connection_observer_ = observe<int>(
        state_.network_state().get_printer_connection_state_subject(), this,
        [](ColdPullRunner* self, int) { self->on_connection(); }, life);
    klippy_observer_ = observe<int>(
        state_.network_state().get_klippy_state_subject(), this,
        [](ColdPullRunner* self, int) { self->on_connection(); }, life);
    auto& sensors = FilamentSensorManager::instance();
    if (lv_subject_t* toolhead = sensors.get_toolhead_detected_subject()) {
        last_sensor_ = lv_subject_get_int(toolhead);
        sensor_observer_ = observe<int>(
            toolhead, this, [](ColdPullRunner* self, int v) { self->on_sensor(v); },
            sensors.subjects_lifetime());
    }
    if (auto& tools = ToolState::instance(); tools.subjects_initialized()) {
        tool_observer_ = observe<int>(
            tools.get_active_tool_subject(), this,
            [](ColdPullRunner* self, int) {
                // At Inspect nothing is hot; Repeat asks again.
                if (self->flow_ && self->flow_->stage() != ColdPullStage::Inspect) {
                    self->drop_if_unmounted();
                }
            },
            tools.get_subjects_lifetime());
    }
    // TIMER_DTOR_OK: cancelled in the destructor through watch(false).
    tick_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<ColdPullRunner*>(lv_timer_get_user_data(t));
            if (self->flow_) {
                self->apply(self->flow_->tick(self->now()));
                self->after_event();
            }
        },
        kTickMs, this);
}

void ColdPullRunner::cancel_tick_timer() {
    lv_timer_cancel_safe(tick_timer_);
    tick_timer_ = nullptr;
}

void ColdPullRunner::after_event() {
    sync_heater_cleanup_pending();
    if (!flow_) {
        return;
    }
    if (flow_->hold_awake()) {
        awake_.acquire();
    } else {
        awake_.reset();
    }
    if (flow_->ended()) {
        spdlog::info("{} Ended: stage {}, reason {}", kLogTag, static_cast<int>(flow_->stage()),
                     static_cast<int>(flow_->end_reason()));
        watch(false);
        // A disconnect keeps watching the link for the cleanup it owes.
        if (owed_) {
            auto& net = state_.network_state();
            const SubjectLifetime life = state_.get_subjects_lifetime();
            connection_observer_ = observe<int>(
                net.get_printer_connection_state_subject(), this,
                [](ColdPullRunner* self, int) { self->settle_owed(); }, life);
            klippy_observer_ = observe<int>(
                net.get_klippy_state_subject(), this,
                [](ColdPullRunner* self, int) { self->settle_owed(); }, life);
        }
    }
    publish();
}

void ColdPullRunner::apply(const ColdPullActions& a) {
    if (a.empty() || !flow_) {
        return;
    }
    // Set before the heat command leaves; after_event() clears it once the off has.
    if (running() && flow_->owned_target_c().value_or(0) != 0) {
        heater_hold_.set(true);
    }
    const ColdPullParams& p = flow_->params();
    IMoonrakerAPI* api = get_moonraker_api();
    send_heater_and_fan(p.heater, p.part_fan, a);
    if (!a.gcode.empty()) {
        send_gcode(a.gcode, a.command_id);
    }
    if (a.run_park && api) {
        spdlog::info("{} Parking", kLogTag);
        StandardMacros::instance().execute(
            StandardMacroSlot::ParkToolhead, api, [] {},
            [](const MoonrakerError& e) {
                spdlog::warn("{} Park failed: {}", kLogTag, e.message);
            });
    }
    if (a.home_then_park && api) {
        spdlog::info("{} Homing then parking", kLogTag);
        ensure_homed_then(
            api, lifetime_,
            [] {
                if (auto* api2 = get_moonraker_api()) {
                    StandardMacros::instance().execute(
                        StandardMacroSlot::ParkToolhead, api2, [] {},
                        [](const MoonrakerError& e) {
                            spdlog::warn("{} Park failed: {}", kLogTag, e.message);
                        });
                }
            },
            [](const MoonrakerError& e) {
                spdlog::warn("{} Homing failed: {}", kLogTag, e.message);
            });
    }
    if (a.reset_meter) {
        // No cold pull maintenance meter exists yet (#1901); nothing to reset.
        spdlog::debug("{} Done: no cold pull meter to reset", kLogTag);
    }
}

void ColdPullRunner::send_heater_and_fan(const std::string& heater, const std::string& part_fan,
                                         const ColdPullActions& a) {
    if (a.heater_target_c) {
        const int c = *a.heater_target_c;
        spdlog::info("{} Heater {} -> {}°C", kLogTag, heater, c);
        if (c > 0) {
            // A post-op cooldown left by an earlier unload would turn this off mid-pull.
            PostOpCooldownManager::instance().cancel(heater);
            PostOpCooldownManager::instance().cancel(std::string());
        }
        if (auto* tc = get_temperature_controller()) {
            tc->set_target(heater, static_cast<double>(c),
                           {.toast = false, .keep_previous_hot = a.keep_previous_hot});
        }
    }
    if (a.fan_percent && !part_fan.empty()) {
        const std::string g = state_.fan_command(part_fan, *a.fan_percent);
        spdlog::info("{} Part fan {} -> {}%", kLogTag, part_fan, *a.fan_percent);
        send_gcode(g, /*command_id=*/0);
    }
}

void ColdPullRunner::send_gcode(const std::string& gcode, uint32_t command_id) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (gcode.empty()) {
        return;
    }
    if (!api) {
        if (command_id != 0 && flow_) {
            apply(flow_->command_finished(command_id, false, now()));
            after_event();
        }
        return;
    }
    auto finished = [this, command_id, gen = flow_gen_](bool ok) {
        if (command_id != 0 && flow_ && gen == flow_gen_) {
            apply(flow_->command_finished(command_id, ok, now()));
            after_event();
        }
    };
    // Queued behind a blocking op, the command will run but neither reply comes;
    // the step moves on rather than waiting for one.
    api->execute_gcode(
        gcode, lifetime_.bg_cb("ColdPullRunner::gcode_ok", [finished]() { finished(true); }),
        lifetime_.bg_cb("ColdPullRunner::gcode_err",
                        [finished](const MoonrakerError& e) {
                            spdlog::warn("{} Command failed: {}", kLogTag, e.message);
                            finished(false);
                        }),
        /*timeout_ms=*/0, /*silent=*/false,
        /*on_queued=*/
        lifetime_.bg_cb("ColdPullRunner::gcode_queued",
                        [finished]() {
                            spdlog::info("{} Command queued behind a running operation", kLogTag);
                            finished(true);
                        }),
        /*caller_surfaces_errors=*/false); // the callback only logs: Klipper's message shows
}

void ColdPullRunner::on_temperature() {
    if (!flow_) {
        return;
    }
    apply(flow_->temperature(heater_temp_c(), heater_target_c(), now()));
    after_event();
}

void ColdPullRunner::on_lifecycle() {
    if (flow_ && job_holds_machine(state_.print_state().get_print_lifecycle())) {
        apply(flow_->job_started());
        after_event();
    }
}

void ColdPullRunner::on_connection() {
    if (!flow_ || printer_ready()) {
        return;
    }
    if (running()) {
        const std::optional<int> target = flow_->owned_target_c();
        ColdPullActions cleanup = flow_->exit_actions(false);
        if (!cleanup.empty()) {
            owed_ =
                Owed{flow_->params().heater, flow_->params().part_fan, target.value_or(0), cleanup};
        }
    }
    apply(flow_->disconnected());
    after_event();
}

void ColdPullRunner::settle_owed() {
    if (!owed_ || owed_query_in_flight_ || !printer_ready()) {
        return;
    }
    IMoonrakerClient* client = get_moonraker_client();
    if (!client) {
        return;
    }
    // The heater's subject still holds what it read before the link went down, so the
    // printer is asked for the target it has now.
    owed_query_in_flight_ = true;
    sync_heater_cleanup_pending();
    const uint32_t gen = ++owed_gen_;
    const std::string heater = owed_->heater;
    const json params = {{"objects", {{heater, helix::json_util::string_array({"target"})}}}};
    client->send_jsonrpc(
        "printer.objects.query", params,
        lifetime_.bg_cb("ColdPullRunner::owed_target",
                        [this, heater, gen](const json& response) {
                            if (gen != owed_gen_ || !owed_query_in_flight_) {
                                return;
                            }
                            owed_query_in_flight_ = false;
                            std::optional<int> target;
                            const json* v = json_util::find_member(response, "result");
                            for (const char* key : {"status", heater.c_str(), "target"}) {
                                v = v ? json_util::find_member(*v, key) : nullptr;
                            }
                            if (v && v->is_number()) {
                                target = static_cast<int>(std::lround(json_util::as_double(*v)));
                            }
                            finish_owed(target);
                        }),
        lifetime_.bg_cb("ColdPullRunner::owed_target_err",
                        [this, gen](const MoonrakerError& e) {
                            if (gen != owed_gen_ || !owed_query_in_flight_) {
                                return;
                            }
                            owed_query_in_flight_ = false;
                            sync_heater_cleanup_pending();
                            spdlog::warn("{} Could not read the owed heater's target: {}", kLogTag,
                                         e.message);
                            // Still connected, no other ready edge is coming: go by
                            // what the subject shows. Dropped again, the next one asks.
                            if (printer_ready()) {
                                finish_owed_from_subject();
                            }
                        }),
        /*timeout_ms=*/0, /*silent=*/true);
}

void ColdPullRunner::finish_owed(std::optional<int> target) {
    if (!owed_) {
        return;
    }
    // Runs after the sends below, on every way out.
    struct ResyncOnExit {
        ColdPullRunner* runner;
        ~ResyncOnExit() {
            runner->sync_heater_cleanup_pending();
        }
    } resync{this};
    const Owed owed = std::move(*owed_);
    owed_.reset();
    connection_observer_.reset();
    klippy_observer_.reset();
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        return;
    }
    // A Klipper restart already zeroed it; a changed target is someone else's.
    if (owed.target_c == 0 || target != owed.target_c) {
        if (owed.actions.fan_percent) {
            ColdPullActions fan_only;
            fan_only.fan_percent = owed.actions.fan_percent;
            send_heater_and_fan(owed.heater, owed.part_fan, fan_only);
        }
        return;
    }
    spdlog::info("{} Reconnected with our {}°C target still on {}: cleaning up", kLogTag,
                 owed.target_c, owed.heater);
    send_heater_and_fan(owed.heater, owed.part_fan, owed.actions);
}

void ColdPullRunner::finish_owed_from_subject() {
    if (!owed_) {
        return;
    }
    owed_query_in_flight_ = false;
    lv_subject_t* s = state_.temperature_state().get_extruder_target_subject(owed_->heater);
    finish_owed(
        s ? std::optional<int>(helix::temperature_rules::deci_to_degrees(lv_subject_get_int(s)))
          : std::nullopt);
}

void ColdPullRunner::on_sensor(int value) {
    const int prev = std::exchange(last_sensor_, value);
    if (flow_ && prev == 0 && value == 1) {
        apply(flow_->filament_detected(now()));
        after_event();
    }
}

void ColdPullRunner::drop_if_unmounted() {
    // Nozzles that share a heater differ only in the head.
    if (running() && (!head_is_mounted(flow_->params().heater, state_) ||
                      (ToolState::instance().has_multiple_toolheads() && tools_name_heads() &&
                       mounted_head() != flow_head_))) {
        apply(flow_->tool_unmounted());
        after_event();
    }
}

#define COLD_PULL_FORWARD(method)                                                                  \
    void ColdPullRunner::method() {                                                                \
        if (!flow_) {                                                                              \
            return;                                                                                \
        }                                                                                          \
        apply(flow_->method(now()));                                                               \
        after_event();                                                                             \
    }

/// A step that heats or extrudes: the head is checked first, and an ended flow drops it.
#define COLD_PULL_FORWARD_MOUNTED(method)                                                          \
    void ColdPullRunner::method() {                                                                \
        drop_if_unmounted();                                                                       \
        if (!flow_) {                                                                              \
            return;                                                                                \
        }                                                                                          \
        apply(flow_->method(now()));                                                               \
        after_event();                                                                             \
    }

COLD_PULL_FORWARD(home_and_park)
COLD_PULL_FORWARD_MOUNTED(toolhead_ready)
COLD_PULL_FORWARD_MOUNTED(extrude)
COLD_PULL_FORWARD_MOUNTED(fed)
COLD_PULL_FORWARD(pulled)
COLD_PULL_FORWARD_MOUNTED(repeat)
COLD_PULL_FORWARD(done)

#undef COLD_PULL_FORWARD
#undef COLD_PULL_FORWARD_MOUNTED

void ColdPullRunner::cancel() {
    if (!flow_) {
        return;
    }
    if (job_holds_machine(state_.print_state().get_print_lifecycle())) {
        apply(flow_->job_started());
    } else {
        apply(flow_->cancel());
    }
    after_event();
}

// Setup

void ColdPullRunner::select_material(ColdPullMaterial material) {
    material_ = material;
    setup_temps_ = MaterialSettingsManager::instance().get_cold_pull_temps(material);
    MaterialSettingsManager::instance().set_cold_pull_material(material);
    publish_setup();
}

ColdPullTemps ColdPullRunner::clamp_for(ColdPullTemps temps, const std::string& heater) const {
    SafetyLimits limits;
    if (auto* api = get_moonraker_api()) {
        limits = api->get_safety_limits();
    }
    return clamp_cold_pull_temps(temps, temperature::extrusion_floor_c(limits, heater),
                                 temperature::nozzle_max_temp_c(limits, heater));
}

int ColdPullRunner::heater_temp_c() const {
    lv_subject_t* s =
        flow_ ? state_.temperature_state().get_extruder_temp_subject(flow_->params().heater)
              : nullptr;
    return s ? helix::temperature_rules::deci_to_degrees(lv_subject_get_int(s)) : 0;
}

int ColdPullRunner::heater_target_c() const {
    lv_subject_t* s =
        flow_ ? state_.temperature_state().get_extruder_target_subject(flow_->params().heater)
              : nullptr;
    return s ? helix::temperature_rules::deci_to_degrees(lv_subject_get_int(s)) : 0;
}

void ColdPullRunner::adjust_soak(int delta_c) {
    ColdPullTemps t = setup_temps_;
    t.soak_c += delta_c;
    setup_temps_ = t;
    publish_setup();
}

void ColdPullRunner::adjust_pull(int delta_c) {
    ColdPullTemps t = setup_temps_;
    t.pull_c += delta_c;
    setup_temps_ = t;
    publish_setup();
}

bool ColdPullRunner::offers_nozzle_choice() {
    const ToolState& tools = ToolState::instance();
    return tools.has_multiple_toolheads() && tools_name_heads() &&
           tools.tool_count() <= static_cast<int>(tools.physical_heads().size());
}

std::string ColdPullRunner::setup_heater() const {
    return offers_nozzle_choice() ? TargetTool::instance().extruder_name()
                                  : state_.temperature_state().active_extruder_name();
}

void ColdPullRunner::forget_tool_change() {
    if (wait_) {
        spdlog::info("{} No longer waiting for T{}", kLogTag, wait_->tool);
    }
    wait_.reset();
    wait_lifetime_.invalidate();
    for (ObserverGuard& observer : wait_observers_) {
        observer.reset();
    }
    lv_timer_cancel_safe(wait_timer_);
    wait_timer_ = nullptr;
    if (lv_obj_t* dialog = confirm_dialog_.get()) {
        confirm_dialog_ = nullptr;
        Modal::hide(dialog);
    }
    if (subjects_initialized_) {
        lv_subject_set_int(&changing_tool_, 0);
    }
}

void ColdPullRunner::start_on_target() {
    if (changing_tool()) {
        return;
    }
    const TargetTool& target = TargetTool::instance();
    if (!offers_nozzle_choice() || target.mounted()) {
        (void)start_from_setup();
        return;
    }
    // What would refuse the pull refuses it before anything moves.
    const ColdPullRefusal refusal = setup_refusal();
    if (subjects_initialized_) {
        lv_subject_set_int(&refusal_, static_cast<int>(refusal));
    }
    if (refusal != ColdPullRefusal::Ok) {
        spdlog::info("{} Start refused ({})", kLogTag, static_cast<int>(refusal));
        return;
    }

    const int tool = target.tool();
    spdlog::info("{} Changing to T{} first", kLogTag, tool);
    wait_lifetime_.invalidate();
    wait_ = ToolWait{tool, now()};
    if (subjects_initialized_) {
        lv_subject_set_int(&changing_tool_, 1);
    }
    const auto recheck = [](ColdPullRunner* self, int) { self->check_tool_wait(); };
    auto& tools = ToolState::instance();
    const SubjectLifetime life = state_.get_subjects_lifetime();
    wait_observers_[0] =
        observe<int>(tools.get_active_tool_subject(), this, recheck, tools.get_subjects_lifetime());
    wait_observers_[1] =
        observe<int>(state_.print_state().get_print_lifecycle_subject(), this, recheck, life);
    wait_observers_[2] = observe<int>(state_.network_state().get_printer_connection_state_subject(),
                                      this, recheck, life);
    wait_observers_[3] =
        observe<int>(state_.network_state().get_klippy_state_subject(), this, recheck, life);
    if (auto& ams = AmsState::instance(); ams.are_subjects_initialized()) {
        wait_observers_[4] =
            observe<int>(ams.get_ams_action_subject(), this, recheck, ams.get_subjects_lifetime());
    }
    // TIMER_DTOR_OK: cancelled in the destructor through forget_tool_change().
    wait_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            static_cast<ColdPullRunner*>(lv_timer_get_user_data(t))->check_tool_wait();
        },
        kTickMs, this);

    ToolChangeHooks hooks;
    hooks.owner_token = wait_lifetime_.token();
    hooks.dialog = &confirm_dialog_;
    // Success and failure may arrive off the main thread.
    hooks.on_success = wait_lifetime_.bg_cb("ColdPullRunner::tool_change_ok", [this]() {
        if (wait_) {
            wait_->accepted = true;
            check_tool_wait();
        }
    });
    hooks.on_failed = wait_lifetime_.bg_cb("ColdPullRunner::tool_change_failed",
                                           [this]() { forget_tool_change(); });
    hooks.on_declined = [this]() {
        // The dialog is closing itself.
        confirm_dialog_ = nullptr;
        forget_tool_change();
    };
    (void)offer_tool_change(state_, tool, std::move(hooks));
}

void ColdPullRunner::check_tool_wait() {
    if (!wait_) {
        return;
    }
    AmsAction action = AmsAction::IDLE;
    bool faulted = false;
    if (AmsBackend* backend = AmsState::instance().get_backend()) {
        action = backend->get_system_info().action;
        faulted = action == AmsAction::ERROR || action == AmsAction::PAUSED ||
                  backend->current_error().has_value();
    }
    if (faulted || job_holds_machine(state_.print_state().get_print_lifecycle()) ||
        !printer_ready() || now() - wait_->since >= kToolChangeTimeout) {
        spdlog::warn("{} Not starting on T{}", kLogTag, wait_->tool);
        forget_tool_change();
        return;
    }
    // The status names a tool before its pickup is verified, so the change has to have
    // finished too.
    const ToolState& tools = ToolState::instance();
    if (!wait_->accepted || action != AmsAction::IDLE || tools.active_tool_index() != wait_->tool ||
        tools.extruder_name_for_tool(wait_->tool) !=
            state_.temperature_state().active_extruder_name()) {
        return;
    }
    spdlog::info("{} T{} is on the carriage: starting", kLogTag, wait_->tool);
    forget_tool_change();
    (void)start_from_setup();
}

ColdPullRefusal ColdPullRunner::start_from_setup() {
    setup_temps_ = clamp_for(setup_temps_, state_.temperature_state().active_extruder_name());
    const bool hold = subjects_initialized_ && lv_subject_get_int(&hold_pressure_) != 0;
    if (setup_temps_ == cold_pull_default_temps(material_)) {
        MaterialSettingsManager::instance().reset_cold_pull_temps(material_);
    } else {
        MaterialSettingsManager::instance().set_cold_pull_temps(material_, setup_temps_);
    }
    return start(material_, setup_temps_, hold);
}

// Publishing

void ColdPullRunner::publish_setup() {
    // Setup shows what start() will send: a stored edit outside this head's range
    // shows clamped.
    setup_temps_ = clamp_for(setup_temps_, setup_heater());
    if (!subjects_initialized_) {
        return;
    }
    lv_subject_set_int(&nozzle_choice_, offers_nozzle_choice() ? 1 : 0);
    lv_subject_set_int(&material_subject_, static_cast<int>(material_));
    lv_subject_set_string(&soak_text_,
                          helix::units::format_display_temp(setup_temps_.soak_c).c_str());
    lv_subject_set_string(&pull_text_,
                          helix::units::format_display_temp(setup_temps_.pull_c).c_str());
    const bool fan = !commandable_part_fan(state_).empty();
    lv_subject_set_int(&has_fan_, fan ? 1 : 0);
}

void ColdPullRunner::publish() {
    if (!subjects_initialized_ || !flow_) {
        return;
    }
    const ColdPullFlow& f = *flow_;
    const ColdPullStage stage = f.stage();
    const int current = heater_temp_c();
    if (lv_subject_get_int(&stage_) != static_cast<int>(stage)) {
        ring_from_c_ = current;
    }
    lv_subject_set_int(&stage_, static_cast<int>(stage));
    lv_subject_set_int(&feed_stage_, static_cast<int>(f.feed_stage()));
    lv_subject_set_int(&pass_, f.pass());
    lv_subject_set_int(&end_reason_, static_cast<int>(f.end_reason()));
    lv_subject_set_int(&busy_, f.busy() ? 1 : 0);
    lv_subject_set_int(&toolhead_loaded_, f.params().toolhead_loaded ? 1 : 0);
    lv_subject_set_int(&feed_mode_, static_cast<int>(f.feed_mode()));
    lv_subject_set_int(&lane_needs_reseat_, f.lane_needs_reseat() ? 1 : 0);
    lv_subject_set_int(&has_fan_, f.params().part_fan.empty() ? 0 : 1);
    lv_subject_set_int(&can_home_park_, f.params().has_park_macro && !f.params().homed ? 1 : 0);
    lv_subject_set_string(&soak_text_,
                          helix::units::format_display_temp(f.params().temps.soak_c).c_str());
    lv_subject_set_string(&pull_text_,
                          helix::units::format_display_temp(f.params().temps.pull_c).c_str());

    const int goal = f.goal_c();
    int pct = 0;
    if (goal > 0) {
        pct = cold_pull_ring_percent(stage, ring_from_c_, current, goal);
        lv_subject_set_string(&temp_text_,
                              fmt::format("{} / {}", helix::units::to_display_temp_whole(current),
                                          helix::units::format_display_temp(goal))
                                  .c_str());
    } else {
        lv_subject_set_string(&temp_text_, helix::units::format_display_temp(current).c_str());
    }
    lv_subject_set_int(&progress_, pct);
    lv_subject_set_string(&pass_text_,
                          (std::string(lv_tr("Pass")) + " " + std::to_string(f.pass())).c_str());
}

} // namespace helix::ui
