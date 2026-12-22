// SPDX-License-Identifier: GPL-3.0-or-later

#include "rotation_distance_runner.h"

#include "ui_temperature_utils.h"

#include "ams_state.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "core/timer_guard.h"
#include "filament_op_heater.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "moonraker_error.h"
#include "panel_widget_manager.h"
#include "post_op_cooldown_manager.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "setting_rules.h"
#include "temperature_controller.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "hv/json.hpp"

namespace helix::ui {

using rotation_distance::Actions;
using rotation_distance::EndReason;
using rotation_distance::SaveOutcome;
using rotation_distance::Stage;
using rotation_distance::Verdict;

namespace {

constexpr const char* kLogTag = "[RotationDistance]";
constexpr const char* kResponseHandler = "rotation_distance_live";
constexpr uint32_t kTickMs = 1000;

constexpr const char* kMatchLabelNames[RotationDistanceRunner::kMatchRows] = {
    "rot_dist_match_label_0", "rot_dist_match_label_1", "rot_dist_match_label_2",
    "rot_dist_match_label_3"};
constexpr const char* kMatchDetailNames[RotationDistanceRunner::kMatchRows] = {
    "rot_dist_match_detail_0", "rot_dist_match_detail_1", "rot_dist_match_detail_2",
    "rot_dist_match_detail_3"};

std::string mm_text(double mm, int decimals) {
    return fmt::format("{:.{}f} mm", mm, decimals);
}

/// "Gears 50:17", or that the config names none.
std::string gear_line(const std::string& gear_text) {
    return gear_text.empty() ? std::string(lv_tr("No gear ratio set"))
                             : fmt::format(fmt::runtime(lv_tr("Gear ratio {}")), gear_text);
}

const char* refusal_message(RotationDistanceRefusal refusal) {
    switch (refusal) {
    case RotationDistanceRefusal::Ok:
        break;
    case RotationDistanceRefusal::JobHoldsMachine:
        return lv_tr("A print holds the printer.");
    case RotationDistanceRefusal::PreheatPending:
        return lv_tr("Another filament operation is heating the nozzle.");
    case RotationDistanceRefusal::NotReady:
        return lv_tr("The printer is not ready.");
    case RotationDistanceRefusal::NoHeater:
        return lv_tr("The active tool has no nozzle heater.");
    case RotationDistanceRefusal::NoDrive:
        return lv_tr("The config has no rotation distance for this extruder.");
    case RotationDistanceRefusal::LaneLoaded:
        return lv_tr("Unload the lane first. This needs a loose piece of filament fed by hand.");
    }
    return "";
}

const char* end_message(EndReason reason) {
    switch (reason) {
    case EndReason::Timeout:
        return lv_tr("It waited too long, so the nozzle was turned off.");
    case EndReason::ForeignTarget:
        return lv_tr("Something else changed the nozzle temperature.");
    case EndReason::JobStarted:
        return lv_tr("A print started.");
    case EndReason::ToolChanged:
        return lv_tr("Another tool was selected.");
    case EndReason::Interrupted:
        return lv_tr("The connection dropped while filament was moving. Mark the filament again.");
    case EndReason::Refused:
        return lv_tr("The printer refused to extrude.");
    case EndReason::None:
    case EndReason::Canceled:
        break;
    }
    return lv_tr("Nothing was changed.");
}

} // namespace

RotationDistanceRunner* get_rotation_distance_runner() {
    return PanelWidgetManager::instance().shared_resource<RotationDistanceRunner>();
}

RotationDistanceButtons rotation_distance_buttons(const rotation_distance::Flow& f) {
    using Act = RotationDistanceAct;
    RotationDistanceButtons b;
    b.back = {Act::Leave, lv_tr("Stop")};
    switch (f.stage()) {
    case Stage::Setup:
    case Stage::Heating:
    case Stage::Extruding:
        break;
    case Stage::Mark:
        if (f.mark_mm() > 0.0) {
            b.skip = {Act::EnterDistance, lv_tr("Change distance")};
        } else {
            b.skip = {Act::Prime,
                      fmt::format(fmt::runtime(lv_tr("Load {} mm")), std::lround(f.prime_mm()))};
        }
        if (f.planned_mm() > 0.0) {
            b.primary = {Act::Extrude, fmt::format(fmt::runtime(lv_tr("Extrude {} mm")),
                                                   std::lround(f.planned_mm()))};
        } else {
            b.primary = {Act::EnterDistance, lv_tr("Enter distance to mark")};
        }
        b.primary_off = f.busy();
        break;
    case Stage::Measure:
        b.skip = {Act::MarkGone, lv_tr("The mark went in")};
        b.primary = {Act::EnterDistance, lv_tr("Enter remaining distance")};
        break;
    case Stage::Result: {
        const RotationDistanceButton again{Act::Again, lv_tr("Run again")};
        b.back = {Act::Leave, lv_tr("Close")};
        b.primary = again;
        if (f.result().verdict == Verdict::Trim) {
            b.skip = again;
            b.primary = {Act::Save, lv_tr("Save")};
        } else if (f.result().verdict == Verdict::Accurate) {
            b.back = {};
            b.primary = {Act::Leave, lv_tr("Done")};
        } else if (!f.matches().empty()) {
            b.skip = again;
            b.primary = {Act::ShowGears, lv_tr("Fix the gears")};
        } else if (f.result().verdict == Verdict::GearSuspect && f.far_off_repeated()) {
            b.skip = {Act::Save, lv_tr("Save anyway")};
        }
        break;
    }
    case Stage::Gear:
        b.back = {Act::BackToResult, lv_tr("Back")};
        b.skip = {Act::NoMatch, lv_tr("None of these")};
        b.primary = {Act::SaveGear, lv_tr("Save and restart")};
        break;
    case Stage::Saving:
        b.back = {};
        break;
    case Stage::Saved:
        b.back = {};
        b.primary = {Act::Leave, lv_tr("Done")};
        if (f.must_verify()) {
            b.back = {Act::Leave, lv_tr("Close")};
            b.primary = {Act::Again, lv_tr("Run again")};
        } else if (f.save_outcome() == SaveOutcome::Applied) {
            b.skip = {Act::Again, lv_tr("Run again")};
        }
        break;
    case Stage::Ended:
        b.back = {};
        b.primary = {Act::Leave, lv_tr("Done")};
        break;
    }
    if (f.busy()) {
        b.skip = {};
    }
    return b;
}

RotationDistanceRunner::RotationDistanceRunner(PrinterState& state, Clock clock)
    : state_(state), clock_(std::move(clock)) {}

RotationDistanceRunner::~RotationDistanceRunner() {
    before_disconnect();
    lifetime_.invalidate();
    awake_.reset();
    if (subjects_initialized_) {
        subjects_initialized_ = false;
        subjects_.deinit_all();
    }
}

void RotationDistanceRunner::before_disconnect() {
    if (running()) {
        spdlog::info("{} Shutting down mid-run", kLogTag);
        cancel();
    }
    stop_listening();
    watch(false);
    heater_hold_.set(false);
}

RotationDistanceRunner::TimePoint RotationDistanceRunner::now() const {
    return clock_ ? clock_() : std::chrono::steady_clock::now();
}

void RotationDistanceRunner::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(stage_, 0, "rot_dist_stage", subjects_);
    UI_MANAGED_SUBJECT_INT(refusal_, 0, "rot_dist_refusal", subjects_);
    UI_MANAGED_SUBJECT_INT(preset_subject_, 0, "rot_dist_preset", subjects_);
    UI_MANAGED_SUBJECT_INT(progress_, 0, "rot_dist_progress", subjects_);
    UI_MANAGED_SUBJECT_INT(busy_, 0, "rot_dist_busy", subjects_);
    UI_MANAGED_SUBJECT_INT(has_result_, 0, "rot_dist_has_result", subjects_);
    UI_MANAGED_SUBJECT_INT(has_marks_, 0, "rot_dist_has_marks", subjects_);
    UI_MANAGED_SUBJECT_INT(has_detail_, 0, "rot_dist_has_detail", subjects_);
    UI_MANAGED_SUBJECT_INT(mark_tenths_, 0, "rot_dist_mark_tenths", subjects_);
    UI_MANAGED_SUBJECT_INT(asked_tenths_, 0, "rot_dist_asked_tenths", subjects_);
    UI_MANAGED_SUBJECT_INT(fed_tenths_, 0, "rot_dist_fed_tenths", subjects_);
    UI_MANAGED_SUBJECT_INT(marking_, 0, "rot_dist_marking", subjects_);
    UI_MANAGED_SUBJECT_INT(match_count_, 0, "rot_dist_match_count", subjects_);
    UI_MANAGED_SUBJECT_INT(match_, 0, "rot_dist_match", subjects_);
    UI_MANAGED_SUBJECT_INT(back_hidden_, 0, "rot_dist_back_hidden", subjects_);
    UI_MANAGED_SUBJECT_INT(skip_hidden_, 1, "rot_dist_skip_hidden", subjects_);
    UI_MANAGED_SUBJECT_INT(primary_hidden_, 1, "rot_dist_primary_hidden", subjects_);
    UI_MANAGED_SUBJECT_INT(primary_off_, 0, "rot_dist_primary_off", subjects_);
    UI_MANAGED_SUBJECT_STRING(refusal_text_.subject, refusal_text_.buf, "", "rot_dist_refusal_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(now_value_.subject, now_value_.buf, "", "rot_dist_now", subjects_);
    UI_MANAGED_SUBJECT_STRING(now_gear_.subject, now_gear_.buf, "", "rot_dist_now_gear", subjects_);
    UI_MANAGED_SUBJECT_STRING(heat_badge_.subject, heat_badge_.buf, "", "rot_dist_heat", subjects_);
    UI_MANAGED_SUBJECT_STRING(title_.subject, title_.buf, "", "rot_dist_title", subjects_);
    UI_MANAGED_SUBJECT_STRING(detail_.subject, detail_.buf, "", "rot_dist_detail", subjects_);
    UI_MANAGED_SUBJECT_STRING(live_.subject, live_.buf, "", "rot_dist_live", subjects_);
    UI_MANAGED_SUBJECT_STRING(mark_label_.subject, mark_label_.buf, "", "rot_dist_mark", subjects_);
    UI_MANAGED_SUBJECT_STRING(marks_.subject, marks_.buf, "", "rot_dist_marks", subjects_);
    UI_MANAGED_SUBJECT_STRING(moved_.subject, moved_.buf, "", "rot_dist_moved", subjects_);
    UI_MANAGED_SUBJECT_STRING(error_.subject, error_.buf, "", "rot_dist_error", subjects_);
    UI_MANAGED_SUBJECT_STRING(target_.subject, target_.buf, "", "rot_dist_target", subjects_);
    UI_MANAGED_SUBJECT_STRING(new_value_.subject, new_value_.buf, "", "rot_dist_new", subjects_);
    UI_MANAGED_SUBJECT_STRING(back_.subject, back_.buf, "", "rot_dist_back", subjects_);
    UI_MANAGED_SUBJECT_STRING(skip_.subject, skip_.buf, "", "rot_dist_skip", subjects_);
    UI_MANAGED_SUBJECT_STRING(primary_.subject, primary_.buf, "", "rot_dist_primary", subjects_);
    for (size_t i = 0; i < kMatchRows; ++i) {
        UI_MANAGED_SUBJECT_STRING(match_label_[i].subject, match_label_[i].buf, "",
                                  kMatchLabelNames[i], subjects_);
        UI_MANAGED_SUBJECT_STRING(match_detail_[i].subject, match_detail_[i].buf, "",
                                  kMatchDetailNames[i], subjects_);
    }
    subjects_initialized_ = true;
}

bool RotationDistanceRunner::job_holds() const {
    return job_holds_machine(state_.print_state().get_print_lifecycle());
}

bool RotationDistanceRunner::tool_is_ours() const {
    return flow_ && state_.temperature_state().active_extruder_name() == flow_->params().heater;
}

RotationDistanceRefusal RotationDistanceRunner::can_start() const {
    if (job_holds()) {
        return RotationDistanceRefusal::JobHoldsMachine;
    }
    if (const FilamentOpHeater* heater = get_filament_op_heater(); heater && heater->pending()) {
        return RotationDistanceRefusal::PreheatPending;
    }
    if (!printer_reachable(state_) || applier_.busy()) {
        return RotationDistanceRefusal::NotReady;
    }
    auto& temps = state_.temperature_state();
    const std::string& extruder = temps.active_extruder_name();
    if (extruder.empty() || !temps.get_extruder_temp_subject(extruder)) {
        return RotationDistanceRefusal::NoHeater;
    }
    if (!state_.get_discovery().extruder_drive(extruder)) {
        return RotationDistanceRefusal::NoDrive;
    }
    // A plain tool changer reports its mounted tool as loaded, which says nothing about
    // filament.
    const AmsBackend* ams = AmsState::instance().get_backend();
    if (AmsState::instance().lane_seated() && is_filament_system(ams->get_type())) {
        return RotationDistanceRefusal::LaneLoaded;
    }
    return RotationDistanceRefusal::Ok;
}

int RotationDistanceRunner::preset_target_c(const std::string& heater) const {
    SafetyLimits limits;
    if (auto* api = get_moonraker_api()) {
        limits = api->get_safety_limits();
    }
    const int floor_c = temperature::extrusion_floor_c(limits, heater);
    const int max_c = std::max(floor_c, temperature::nozzle_max_temp_c(limits, heater));
    const auto temps = presets::slot_temps(preset_);
    return std::clamp(temps ? temps->nozzle : 0, floor_c, max_c);
}

void RotationDistanceRunner::prepare_setup() {
    if (running() || !subjects_initialized_) {
        return;
    }
    // A flow still holding a heater out of reach stays to turn it off.
    if (flow_ && !flow_->holds_heater()) {
        flow_.reset();
    }
    lv_subject_set_int(&stage_, static_cast<int>(Stage::Setup));
    const auto refusal = can_start();
    publish_refusal(refusal);
    publish_setup();
    // The config's value is as old as the last restart; a live save is newer.
    if (refusal == RotationDistanceRefusal::Ok) {
        ask_live_distance(state_.temperature_state().active_extruder_name());
    }
}

void RotationDistanceRunner::select_preset(int slot) {
    if (slot >= 0 && slot < presets::kPresetCount) {
        preset_ = slot;
        publish_preset();
    }
}

void RotationDistanceRunner::publish_refusal(RotationDistanceRefusal refusal) {
    if (!subjects_initialized_) {
        return;
    }
    refusal_text_.set(refusal_message(refusal));
    lv_subject_set_int(&refusal_, static_cast<int>(refusal));
}

void RotationDistanceRunner::publish_setup() {
    if (!subjects_initialized_) {
        return;
    }
    const std::string& extruder = state_.temperature_state().active_extruder_name();
    const auto* drive = state_.get_discovery().extruder_drive(extruder);
    now_value_.set(drive ? mm_text(drive->rotation_distance, 3) : "");
    now_gear_.set(drive ? gear_line(drive->gear_text) : "");
    publish_preset();
}

void RotationDistanceRunner::publish_preset() {
    if (!subjects_initialized_) {
        return;
    }
    const std::string& extruder = state_.temperature_state().active_extruder_name();
    lv_subject_set_int(&preset_subject_, preset_);
    heat_badge_.set(fmt::format(fmt::runtime(lv_tr("heats to {}")),
                                units::format_display_temp(preset_target_c(extruder))));
}

RotationDistanceRefusal RotationDistanceRunner::start() {
    if (running()) {
        return RotationDistanceRefusal::NotReady;
    }
    const auto refusal = can_start();
    publish_refusal(refusal);
    if (refusal != RotationDistanceRefusal::Ok) {
        spdlog::info("{} Start refused ({})", kLogTag, static_cast<int>(refusal));
        return refusal;
    }
    rotation_distance::Params p;
    p.heater = state_.temperature_state().active_extruder_name();
    p.drive = *state_.get_discovery().extruder_drive(p.heater);
    p.target_c = preset_target_c(p.heater);
    if (flow_ && flow_->holds_heater() && flow_->params().heater != p.heater) {
        send_heater(flow_->params().heater, 0);
    }
    spdlog::info("{} Start: {} at {}°C, rotation_distance {}, gear_ratio '{}'", kLogTag, p.heater,
                 p.target_c, p.drive.rotation_distance, p.drive.gear_text);
    ++flow_gen_;
    save_error_.clear();
    gear_ = 0;
    flow_.emplace(std::move(p));
    watch(true);
    step(flow_->start(now()));
    ask_live_distance(flow_->params().heater);
    return refusal;
}

void RotationDistanceRunner::ask_live_distance(const std::string& extruder) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        return;
    }
    stop_listening();
    api->register_method_callback(
        "notify_gcode_response", kResponseHandler,
        [tok = lifetime_.token(), extruder, this](const nlohmann::json& msg) {
            const std::string* line = first_gcode_response_param(msg);
            const auto value =
                line ? rotation_distance::parse_live_reply(*line, extruder) : std::nullopt;
            if (value) {
                tok.defer("RotationDistanceRunner::live_value", [this, extruder, v = *value]() {
                    stop_listening();
                    spdlog::info("{} Klipper runs {}", kLogTag, v);
                    if (flow_ && flow_->live()) {
                        flow_->set_live_distance(v);
                    } else if (extruder == state_.temperature_state().active_extruder_name()) {
                        now_value_.set(mm_text(v, 3));
                    }
                });
            }
        });
    listening_on_ = api;
    // A firmware without the command never answers: the config's value stays, and a save
    // waits for the next restart.
    api->execute_gcode("SET_EXTRUDER_ROTATION_DISTANCE EXTRUDER=" + extruder, nullptr, nullptr,
                       /*timeout_ms=*/0, /*silent=*/true);
}

void RotationDistanceRunner::stop_listening() {
    if (listening_on_ && listening_on_ == get_moonraker_api()) {
        listening_on_->unregister_method_callback("notify_gcode_response", kResponseHandler);
    }
    listening_on_ = nullptr;
}

void RotationDistanceRunner::watch(bool on) {
    temp_observer_.reset();
    target_observer_.reset();
    lifecycle_observer_.reset();
    connection_observer_.reset();
    klippy_observer_.reset();
    lv_timer_cancel_safe(tick_timer_);
    tick_timer_ = nullptr;
    if (!on) {
        return;
    }
    using Self = RotationDistanceRunner;
    auto& temps = state_.temperature_state();
    const SubjectLifetime life = state_.get_subjects_lifetime();
    const std::string& heater = flow_->params().heater;
    SubjectLifetime temp_life;
    SubjectLifetime target_life;
    if (lv_subject_t* s = temps.get_extruder_temp_subject(heater, temp_life)) {
        temp_observer_ =
            observe<int>(s, this, [](Self* self, int) { self->on_temperature(); }, temp_life);
    }
    if (lv_subject_t* s = temps.get_extruder_target_subject(heater, target_life)) {
        target_observer_ =
            observe<int>(s, this, [](Self* self, int) { self->on_temperature(); }, target_life);
    }
    lifecycle_observer_ = observe<int>(
        state_.print_state().get_print_lifecycle_subject(), this,
        [](Self* self, int) {
            if (self->flow_ && self->job_holds()) {
                self->step(self->flow_->job_started());
            }
        },
        life);
    connection_observer_ = observe<int>(
        state_.network_state().get_printer_connection_state_subject(), this,
        [](Self* self, int) { self->on_connection(); }, life);
    klippy_observer_ = observe<int>(
        state_.network_state().get_klippy_state_subject(), this,
        [](Self* self, int) { self->on_connection(); }, life);
    // TIMER_DTOR_OK: cancelled in the destructor through watch(false).
    tick_timer_ = lv_timer_create(
        [](lv_timer_t* t) { static_cast<Self*>(lv_timer_get_user_data(t))->on_tick(); }, kTickMs,
        this);
}

void RotationDistanceRunner::on_tick() {
    if (!flow_) {
        return;
    }
    if (!tool_is_ours()) {
        step(flow_->tool_changed());
    }
    // A command can be lost without the connection subject ever changing.
    if (printer_reachable(state_)) {
        flow_->reachable(job_holds(), now());
    }
    // The reading too: after a reconnect the target may be unchanged, so no observer fires.
    on_temperature();
    step(flow_->tick(now()));
}

void RotationDistanceRunner::on_temperature() {
    if (flow_) {
        step(flow_->temperature(heater_temp_c(), heater_target_c(), now()));
    }
}

void RotationDistanceRunner::on_connection() {
    if (!flow_) {
        return;
    }
    if (printer_reachable(state_)) {
        flow_->reachable(job_holds(), now());
        step({});
    } else {
        step(flow_->unreachable());
    }
}

void RotationDistanceRunner::step(const Actions& a) {
    if (!flow_) {
        return;
    }
    if (a.heater_target_c) {
        if (*a.heater_target_c > 0) {
            heater_hold_.set(true);
        }
        send_heater(flow_->params().heater, *a.heater_target_c);
    }
    if (a.save_distance) {
        apply_setting(settings_apply::rules::rotation_distance(flow_->params().drive.section,
                                                               *a.save_distance,
                                                               flow_->live_command_known()),
                      *a.save_distance);
    }
    if (a.save_gear) {
        apply_setting(settings_apply::rules::extruder_gearing(flow_->params().drive.section,
                                                              a.save_gear->rotation_distance,
                                                              a.save_gear->gear_text),
                      a.save_gear->rotation_distance);
    }
    if (flow_->live()) {
        awake_.acquire();
    } else {
        awake_.reset();
    }
    // Out of reach, no shutdown could send the off.
    heater_hold_.set(flow_->holds_heater() && printer_reachable(state_));
    // An ended run whose heater is out of reach watches on until it can turn it off.
    if (tick_timer_ && !flow_->live() && !flow_->holds_heater()) {
        watch(false);
    } else if (!tick_timer_ && flow_->live()) {
        watch(true);
    }
    publish();
    if (!a.gcode.empty()) {
        send_gcode(a.gcode, a.command_id);
    }
}

void RotationDistanceRunner::send_heater(const std::string& heater, int target_c) {
    spdlog::info("{} Heater {} -> {}°C", kLogTag, heater, target_c);
    if (target_c > 0) {
        // A cooldown left by an earlier unload would turn this off mid-run.
        PostOpCooldownManager::instance().cancel(heater);
        PostOpCooldownManager::instance().cancel(std::string());
    }
    if (auto* tc = get_temperature_controller()) {
        tc->set_target(heater, static_cast<double>(target_c), {.toast = false});
    }
}

void RotationDistanceRunner::send_gcode(const std::string& gcode, uint32_t command_id) {
    auto finished = [this, command_id, gen = flow_gen_](bool ok) {
        if (flow_ && gen == flow_gen_) {
            step(flow_->command_finished(command_id, ok, now()));
        }
    };
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        finished(false);
        return;
    }
    // The last look before filament moves.
    if (job_holds()) {
        step(flow_->job_started());
        return;
    }
    if (!tool_is_ours()) {
        step(flow_->tool_changed());
        return;
    }
    api->execute_gcode(
        gcode,
        lifetime_.bg_cb("RotationDistanceRunner::gcode_ok", [finished]() { finished(true); }),
        lifetime_.bg_cb("RotationDistanceRunner::gcode_err",
                        [this, finished, command_id, gen = flow_gen_](const MoonrakerError& e) {
                            spdlog::warn("{} Command failed: {}", kLogTag, e.message);
                            // A send the dead link refused counts too: the heater's off
                            // would be refused with it.
                            if (e.command_may_still_run(/*sent=*/true)) {
                                if (flow_ && gen == flow_gen_) {
                                    step(flow_->command_lost(command_id));
                                }
                                return;
                            }
                            // Klipper stopped inside the script, before its RESTORE.
                            if (e.raised_by_klipper()) {
                                restore_gcode_state();
                            }
                            finished(false);
                        }),
        IMoonrakerAPI::kExtrusionTimeoutMs, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false); // Klipper's own message says why
}

void RotationDistanceRunner::restore_gcode_state() {
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        api->execute_gcode("RESTORE_GCODE_STATE NAME=helix_rotation_distance", nullptr, nullptr,
                           /*timeout_ms=*/0, /*silent=*/true);
    }
}

void RotationDistanceRunner::apply_setting(settings_apply::SettingChange change,
                                           double rotation_distance) {
    // The save lands whether or not the screen that asked for it is still open.
    auto done = [this, rotation_distance, gen = flow_gen_](SaveOutcome outcome) {
        if (outcome != SaveOutcome::Failed) {
            record_history(rotation_distance);
        }
        if (flow_ && gen == flow_gen_) {
            step(flow_->saved(outcome));
        }
    };
    save_error_.clear();
    IMoonrakerAPI* api = get_moonraker_api();
    const bool sent =
        api &&
        applier_.apply(*api, std::move(change), [this, done](const settings_apply::Result& r) {
            using settings_apply::Outcome;
            if (r.outcome == Outcome::Applied) {
                done(SaveOutcome::Applied);
            } else if (r.outcome == Outcome::SavedForNextRestart) {
                done(SaveOutcome::NextRestart);
            } else {
                spdlog::warn("{} Save failed: {}", kLogTag, r.error);
                save_error_ = r.error;
                done(SaveOutcome::Failed);
            }
        });
    if (!sent) {
        // The flow is still inside the step that asked for the save.
        lifetime_.token().defer("RotationDistanceRunner::save_not_sent",
                                [done]() { done(SaveOutcome::Failed); });
    }
}

void RotationDistanceRunner::record_history(double rotation_distance) const {
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        const std::string value = rotation_distance::format_distance(rotation_distance);
        calibration::CalibrationHistory::instance().record(*api, "rotation_distance", value + " mm",
                                                           {{"rotation_distance", value}});
    }
}

// User events

void RotationDistanceRunner::prime() {
    if (flow_) {
        step(flow_->prime(now()));
    }
}

void RotationDistanceRunner::set_mark(double mm) {
    if (flow_) {
        flow_->set_mark(mm, now());
        step({});
    }
}

void RotationDistanceRunner::extrude() {
    if (flow_) {
        step(flow_->extrude(now()));
    }
}

void RotationDistanceRunner::measured(double remaining_mm) {
    if (flow_) {
        step(flow_->measured(remaining_mm));
        const auto& r = flow_->result();
        spdlog::info("{} Asked {} mm, moved {:.2f} mm ({:+.2f}%): {} -> {}", kLogTag,
                     r.requested_mm, r.actual_mm, r.error_percent,
                     flow_->params().drive.rotation_distance, r.rotation_distance);
    }
}

void RotationDistanceRunner::mark_gone() {
    if (flow_) {
        step(flow_->mark_gone());
    }
}

void RotationDistanceRunner::correct_mark(double mm) {
    if (flow_) {
        flow_->correct_mark(mm);
        step({});
    }
}

void RotationDistanceRunner::edit_measurement() {
    if (flow_) {
        flow_->edit_measurement();
        step({});
    }
}

void RotationDistanceRunner::save() {
    if (flow_ && !applier_.busy()) {
        step(flow_->save());
    }
}

void RotationDistanceRunner::show_gears() {
    if (flow_) {
        gear_ = 0;
        step(flow_->show_gears());
    }
}

void RotationDistanceRunner::select_gear(int index) {
    if (flow_ && index >= 0 && static_cast<size_t>(index) < flow_->matches().size()) {
        gear_ = index;
        step({});
    }
}

void RotationDistanceRunner::save_gear() {
    if (flow_ && !applier_.busy()) {
        step(flow_->save_gear(static_cast<size_t>(gear_)));
    }
}

void RotationDistanceRunner::back_to_result() {
    if (flow_) {
        step(flow_->back_to_result());
    }
}

void RotationDistanceRunner::no_match() {
    if (flow_) {
        step(flow_->no_match());
    }
}

void RotationDistanceRunner::again() {
    if (!flow_) {
        return;
    }
    // Everything a first start checks can have changed while the caliper was out.
    const auto refusal = can_start();
    if (refusal != RotationDistanceRefusal::Ok || !tool_is_ours()) {
        spdlog::info("{} Another pass refused ({})", kLogTag, static_cast<int>(refusal));
        cancel();
        prepare_setup();
        return;
    }
    save_error_.clear();
    step(flow_->again(now()));
    ask_live_distance(flow_->params().heater);
}

void RotationDistanceRunner::cancel() {
    if (flow_) {
        step(job_holds() ? flow_->job_started() : flow_->cancel());
    }
}

int RotationDistanceRunner::heater_temp_c() const {
    lv_subject_t* s = state_.temperature_state().get_extruder_temp_subject(flow_->params().heater);
    return s ? temperature_rules::deci_to_degrees(lv_subject_get_int(s)) : 0;
}

int RotationDistanceRunner::heater_target_c() const {
    lv_subject_t* s =
        state_.temperature_state().get_extruder_target_subject(flow_->params().heater);
    return s ? temperature_rules::deci_to_degrees(lv_subject_get_int(s)) : 0;
}

// Publishing

void RotationDistanceRunner::publish() {
    if (!subjects_initialized_ || !flow_) {
        return;
    }
    const Flow& f = *flow_;
    const Stage stage = f.stage();
    // Closed and back on Setup while an ended run still waits to turn its heater off.
    if (stage == Stage::Ended && lv_subject_get_int(&stage_) == static_cast<int>(Stage::Setup)) {
        return;
    }
    int progress = 0;
    std::string live;
    bool marking = false;
    std::string title;
    std::string detail;
    switch (stage) {
    case Stage::Setup:
        break;
    case Stage::Heating:
        title = lv_tr("Heating the nozzle");
        detail = lv_tr("Keep a loose piece of filament, a marker and a caliper at hand.");
        progress = std::clamp(heater_temp_c() * 100 / std::max(1, f.params().target_c), 0, 100);
        live = fmt::format("{} / {}", units::to_display_temp_whole(heater_temp_c()),
                           units::format_display_temp(f.params().target_c));
        break;
    case Stage::Mark:
        if (f.busy()) {
            title = lv_tr("Extruding");
            detail = lv_tr("Filament should come out of the nozzle.");
        } else if (f.planned_mm() > 0.0) {
            title = lv_tr("Ready to extrude");
            detail = f.coarse() || f.planned_mm() >= rotation_distance::kFullLengthMm
                         ? std::string(lv_tr("Leave the filament free to move. This is slow on "
                                             "purpose."))
                         : fmt::format(fmt::runtime(lv_tr("Leave the filament free to move. A mark "
                                                          "at {} mm or more extrudes the full {} "
                                                          "mm, which is more exact.")),
                                       static_cast<int>(rotation_distance::kFullMarkMm),
                                       static_cast<int>(rotation_distance::kFullLengthMm));
        } else if (f.mark_mm() > 0.0) {
            title = lv_tr("The mark is too close");
            detail = fmt::format(
                fmt::runtime(lv_tr("Make it at least {} mm from the point you measure to.")),
                static_cast<int>(rotation_distance::kMinMarkMm));
        } else {
            title = lv_tr("Load and mark the filament");
            marking = true;
        }
        break;
    case Stage::Extruding:
        title = lv_tr("Extruding");
        detail = lv_tr("Do not touch the filament until this is done.");
        live = fmt::format("{:.0f} / {:.0f} mm", f.extruding_mm(now()), f.requested_mm());
        break;
    case Stage::Measure:
        title = lv_tr("Measure what remains");
        detail = fmt::format(
            fmt::runtime(lv_tr("{} mm was extruded. Measure from the same point to the mark.")),
            std::lround(f.requested_mm()));
        break;
    case Stage::Result:
        publish_result();
        break;
    case Stage::Gear:
        title = lv_tr("Which extruder is it?");
        detail = lv_tr("These would explain the result. Saving restarts Klipper.");
        break;
    case Stage::Saving:
        title = lv_tr("Saving");
        break;
    case Stage::Saved:
        title = lv_tr("Saved");
        if (f.save_outcome() == SaveOutcome::NextRestart) {
            detail = lv_tr(settings_apply::saved_for_next_restart_message());
        } else if (f.must_verify()) {
            detail = lv_tr("That was a big change. Run it again to check it.");
        } else {
            detail = lv_tr("Flow ratios tuned in your slicer were set on the old value. Check "
                           "them again.");
        }
        break;
    case Stage::Ended:
        title = lv_tr("Calibration stopped");
        detail = end_message(f.end_reason());
        break;
    }
    if (stage != Stage::Result) {
        set_words(title, detail);
    }
    lv_subject_set_int(&marking_, marking ? 1 : 0);
    live_.set(live);
    if (stage == Stage::Measure) {
        mark_label_.set("? mm");
    } else if (stage == Stage::Result && f.remaining_mm() > 0.0) {
        mark_label_.set(mm_text(f.remaining_mm(), 2));
    } else {
        mark_label_.set(f.mark_mm() > 0.0
                            ? mm_text(f.mark_mm(), 2)
                            : fmt::format("~{:.0f} mm", rotation_distance::kSuggestedMarkMm));
    }
    lv_subject_set_int(&mark_tenths_, static_cast<int>(std::lround(f.mark_mm() * 10.0)));
    const double fed = stage == Stage::Result ? f.result().actual_mm : f.extruding_mm(now());
    lv_subject_set_int(&asked_tenths_, static_cast<int>(std::lround(f.requested_mm() * 10.0)));
    lv_subject_set_int(&fed_tenths_, static_cast<int>(std::lround(fed * 10.0)));
    lv_subject_set_int(&progress_, progress);
    lv_subject_set_int(&busy_, f.busy() || stage == Stage::Saving ? 1 : 0);
    const auto& matches = f.matches();
    for (size_t i = 0; i < kMatchRows; ++i) {
        match_label_[i].set(i < matches.size() ? matches[i].name : "");
        match_detail_[i].set(i >= matches.size()            ? ""
                             : matches[i].gear_text.empty() ? lv_tr("no gears")
                                                            : matches[i].gear_text);
    }
    lv_subject_set_int(&match_count_, static_cast<int>(matches.size()));
    lv_subject_set_int(&match_, gear_);
    publish_buttons();
    // Last: the page the stage shows is complete when it appears.
    lv_subject_set_int(&stage_, static_cast<int>(stage));
}

void RotationDistanceRunner::publish_result() {
    const Flow& f = *flow_;
    const auto& r = f.result();
    const bool measured = r.verdict != Verdict::MarkGone;
    const bool usable = measured && r.verdict != Verdict::NoFeed;
    lv_subject_set_int(&has_marks_, f.remaining_mm() > 0.0 ? 1 : 0);
    marks_.set(f.remaining_mm() > 0.0
                   ? fmt::format("{:.2f} - {:.2f} mm", f.mark_mm(), f.remaining_mm())
                   : "");
    moved_.set(measured ? mm_text(r.actual_mm, 2) : "");
    error_.set(measured ? fmt::format("{:.0f} mm, {:+.1f}%", r.requested_mm, r.error_percent) : "");
    target_.set(fmt::format(fmt::runtime(lv_tr("should be {:.2f}")), f.mark_mm() - r.requested_mm));
    new_value_.set(usable ? mm_text(r.rotation_distance, 3) : "--");
    now_value_.set(mm_text(f.params().drive.rotation_distance, 3));
    now_gear_.set(gear_line(f.params().drive.gear_text));
    lv_subject_set_int(&has_result_, measured ? 1 : 0);
    std::string title;
    std::string detail;
    switch (r.verdict) {
    case Verdict::Accurate:
        title = lv_tr("Already accurate");
        detail = lv_tr("The difference is smaller than a caliper can tell. Nothing to change.");
        break;
    case Verdict::Trim:
        title =
            fmt::format(fmt::runtime(r.error_percent < 0.0 ? lv_tr("Extrudes {:.1f}% too little")
                                                           : lv_tr("Extrudes {:.1f}% too much")),
                        std::fabs(r.error_percent));
        detail = fmt::format(
            fmt::runtime(
                r.error_percent < 0.0
                    ? lv_tr("One turn of the gear moves {:.3f} mm, not {:.3f}. With the new "
                            "value Klipper turns it a little more.")
                    : lv_tr("One turn of the gear moves {:.3f} mm, not {:.3f}. With the new "
                            "value Klipper turns it a little less.")),
            r.rotation_distance, f.params().drive.rotation_distance);
        break;
    case Verdict::GearSuspect:
        title = lv_tr("Far off: check both distances");
        if (!f.matches().empty()) {
            detail = lv_tr("If they are right, the gear ratio in the config probably belongs to "
                           "another extruder.");
        } else if (f.far_off_repeated()) {
            title = lv_tr("Far off twice");
            detail = lv_tr("The gear ratio in the config is probably wrong, but no extruder we "
                           "know fits.");
        } else {
            detail = lv_tr("If they are right, run it again. A result that repeats can be saved.");
        }
        break;
    case Verdict::NoFeed:
        title = lv_tr("The filament hardly moved");
        detail = lv_tr("Check that the extruder grips it, the nozzle is not clogged, and it turns "
                       "the right way.");
        break;
    case Verdict::MarkGone:
        title = lv_tr("Far too much came out");
        detail = lv_tr("The gear ratio in the config is probably wrong. The next try extrudes only "
                       "20 mm, so the mark stays in sight.");
        break;
    case Verdict::Recheck:
        title = lv_tr("Close enough for a full test");
        detail = lv_tr("20 mm is too short to be exact. Run it again over the full length.");
        break;
    }
    if (f.save_outcome() == SaveOutcome::Failed) {
        title = lv_tr("Could not save");
        detail = save_error_.empty() ? std::string(lv_tr("Nothing was changed."))
                                     : std::string(lv_tr(save_error_.c_str()));
    }
    set_words(title, detail);
}

void RotationDistanceRunner::set_words(const std::string& title, const std::string& detail) {
    title_.set(title);
    detail_.set(detail);
    lv_subject_set_int(&has_detail_, detail.empty() ? 0 : 1);
}

void RotationDistanceRunner::publish_buttons() {
    const RotationDistanceButtons b = rotation_distance_buttons(*flow_);
    // A hidden button keeps its words, so nothing flickers on the way out.
    const auto show = [](const RotationDistanceButton& button, auto& text, lv_subject_t* hidden) {
        const bool shown = button.act != RotationDistanceAct::None;
        if (shown) {
            text.set(button.label);
        }
        lv_subject_set_int(hidden, shown ? 0 : 1);
    };
    show(b.back, back_, &back_hidden_);
    show(b.skip, skip_, &skip_hidden_);
    show(b.primary, primary_, &primary_hidden_);
    lv_subject_set_int(&primary_off_, b.primary_off ? 1 : 0);
}

} // namespace helix::ui
