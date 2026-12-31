// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_first_layer_coach.h"

#include "ui_calibration_time.h"
#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_panel_print_select.h"
#include "ui_panel_print_status.h"
#include "ui_print_start_controller.h"
#include "ui_toast_manager.h"

#include "active_material_provider.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_catalog.h"
#include "calibration_history_store.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "core/timer_guard.h"
#include "gcode_response_lines.h"
#include "max_flow.h"
#include "nozzle_size.h"
#include "pa_tower_start.h"
#include "part_thumbnail.h"
#include "preset_materials.h"
#include "print_lifecycle_state.h"
#include "print_start_watch.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "system/usage_actions.h"
#include "tool_state.h"
#include "z_offset_persistence.h"
#include "z_offset_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <set>

namespace helix::ui {

namespace {

using helix::coach::Refusal;
using helix::coach::Session;

int user_int(lv_event_t* e) {
    return helix::ui::event_user_int(e).value_or(0);
}

std::string offset_text(int microns) {
    char buf[32];
    helix::zoffset::format_offset(microns, buf, sizeof(buf));
    return buf;
}

/// A step size as the coach says it: "0.05", "0.025".
std::string step_text(int microns) {
    std::string s = fmt::format("{:.3f}", std::abs(microns) / 1000.0);
    while (!s.empty() && s.back() == '0') {
        s.pop_back();
    }
    return s;
}

/// The material the test prints with: the loaded spool's, else the first preset's.
struct RunMaterial {
    std::string name;
    int nozzle = 210;
    int bed = 60;
    std::string catalog_id; ///< its catalog product, "" for none
};
RunMaterial run_material() {
    if (const auto active = helix::get_material_for_tool(-1);
        active && !active->material_name.empty() &&
        active->material_info.nozzle_recommended() > 0) {
        return {active->material_name, active->material_info.nozzle_recommended(),
                active->material_info.bed_temp > 0 ? active->material_info.bed_temp : 60,
                active->catalog_id};
    }
    RunMaterial m;
    m.name = helix::presets::name(0);
    if (const auto branded = MaterialSettingsManager::instance().get_preset_filament(0)) {
        m.catalog_id = branded->filament_id;
    }
    if (const auto temps = helix::presets::slot_temps(0)) {
        m.nozzle = temps->nozzle;
        m.bed = temps->bed;
    }
    return m;
}

/// "6 strips, 0.025 mm apart" for @p pass as it will print.
std::string steps_text(const helix::coach::Pass& pass) {
    const auto& rel = pass.relative_microns;
    if (rel.size() < 2) {
        return {};
    }
    // The end strips can sit closer where a limit cuts the pass short.
    int apart = 0;
    for (size_t i = 1; i < rel.size(); ++i) {
        apart = std::max(apart, std::abs(rel[i - 1] - rel[i]));
    }
    return fmt::format(fmt::runtime(lv_tr("{} strips, {} mm apart")), rel.size(), step_text(apart));
}

bool job_holds_machine_now() {
    return job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

} // namespace

FirstLayerCoachOverlay::FirstLayerCoachOverlay()
    : session_([this](const Session::Adjustment& a) { send_adjustment(a); }) {}

FirstLayerCoachOverlay::~FirstLayerCoachOverlay() {
    cancel_confirm_timer();
    print_state_observer_.reset();
    offset_observer_.reset();
    save_wait_observer_.reset();
    if (!StaticPanelRegistry::is_destroyed()) {
        deinit_subjects();
    }
}

// SUBJECTS

void FirstLayerCoachOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(stage_subject_, SETUP, "flc_stage", subjects_);
        UI_MANAGED_SUBJECT_INT(answer_subject_, 0, "flc_answer", subjects_);
        UI_MANAGED_SUBJECT_STRING(offset_text_, offset_text_buf_, "", "flc_offset_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(material_text_, material_text_buf_, "", "flc_material_text",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(steps_text_, steps_text_buf_, "", "flc_steps_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(time_line_, time_line_buf_, "", "flc_time_line", subjects_);
        UI_MANAGED_SUBJECT_STRING(time_sub_, time_sub_buf_, "", "flc_time_sub", subjects_);
        UI_MANAGED_SUBJECT_INT(can_start_, 0, "flc_can_start", subjects_);
        UI_MANAGED_SUBJECT_STRING(error_, error_buf_, "", "flc_error", subjects_);

        UI_MANAGED_SUBJECT_INT(strip_count_, kMaxStrips, "flc_strip_count", subjects_);
        for (int i = 0; i < kMaxStrips; ++i) {
            UI_MANAGED_SUBJECT_INT(strip_state_[i], Planned,
                                   fmt::format("flc_strip_state_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(strip_offset_[i], strip_offset_buf_[i], "",
                                      fmt::format("flc_strip_offset_{}", i).c_str(), subjects_);
        }
        UI_MANAGED_SUBJECT_STRING(now_offset_, now_offset_buf_, "--", "flc_now_offset", subjects_);
        UI_MANAGED_SUBJECT_STRING(strip_text_, strip_text_buf_, "", "flc_strip_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(next_text_, next_text_buf_, "", "flc_next_text", subjects_);
        UI_MANAGED_SUBJECT_INT(coarse_, 0, "flc_coarse", subjects_);
        UI_MANAGED_SUBJECT_INT(held_, 0, "flc_held", subjects_);
        UI_MANAGED_SUBJECT_INT(unconfirmed_, 0, "flc_unconfirmed", subjects_);
        UI_MANAGED_SUBJECT_INT(can_raise_, 0, "flc_can_raise", subjects_);
        UI_MANAGED_SUBJECT_INT(can_lower_, 0, "flc_can_lower", subjects_);

        UI_MANAGED_SUBJECT_STRING(judge_title_, judge_title_buf_, "", "flc_judge_title", subjects_);
        UI_MANAGED_SUBJECT_STRING(judge_offset_, judge_offset_buf_, "", "flc_judge_offset",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(judge_note_, judge_note_buf_, "", "flc_judge_note", subjects_);
        UI_MANAGED_SUBJECT_INT(judge_candidate_, 0, "flc_judge_candidate", subjects_);
        UI_MANAGED_SUBJECT_INT(judge_first_, 1, "flc_judge_first", subjects_);
        UI_MANAGED_SUBJECT_INT(judge_last_, 0, "flc_judge_last", subjects_);

        UI_MANAGED_SUBJECT_STRING(result_offset_, result_offset_buf_, "--", "flc_result_offset",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(before_offset_, before_offset_buf_, "", "flc_before_offset",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(result_note_, result_note_buf_, "", "flc_result_note", subjects_);
        UI_MANAGED_SUBJECT_STRING(refine_text_, refine_text_buf_, "", "flc_refine_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(save_note_, save_note_buf_, "", "flc_save_note", subjects_);
        UI_MANAGED_SUBJECT_INT(can_refine_, 0, "flc_can_refine", subjects_);
        UI_MANAGED_SUBJECT_INT(can_save_, 0, "flc_can_save", subjects_);
    });
}

void FirstLayerCoachOverlay::deinit_subjects() {
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void FirstLayerCoachOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_flc_answer",
         [](lv_event_t* e) { get_global_first_layer_coach_overlay().select_answer(user_int(e)); }},
        {"on_flc_start",
         [](lv_event_t*) { get_global_first_layer_coach_overlay().confirm_and_start(); }},
        {"on_flc_back_up",
         [](lv_event_t*) { get_global_first_layer_coach_overlay().back_off(false); }},
        {"on_flc_back_to_start",
         [](lv_event_t*) { get_global_first_layer_coach_overlay().back_off(true); }},
        {"on_flc_nudge",
         [](lv_event_t* e) { get_global_first_layer_coach_overlay().nudge(user_int(e)); }},
        {"on_flc_end", [](lv_event_t*) { get_global_first_layer_coach_overlay().end_test(); }},
        {"on_flc_judge",
         [](lv_event_t* e) { get_global_first_layer_coach_overlay().judge_step(user_int(e)); }},
        {"on_flc_judge_strip",
         [](lv_event_t* e) { get_global_first_layer_coach_overlay().judge_strip(user_int(e)); }},
        {"on_flc_pick", [](lv_event_t*) { get_global_first_layer_coach_overlay().pick(); }},
        {"on_flc_refine", [](lv_event_t*) { get_global_first_layer_coach_overlay().refine(); }},
        {"on_flc_save", [](lv_event_t*) { get_global_first_layer_coach_overlay().save(); }},
        {"on_flc_discard", [](lv_event_t*) { get_global_first_layer_coach_overlay().discard(); }},
        {"on_flc_done",
         [](lv_event_t*) { get_global_first_layer_coach_overlay().close_session(); }},
    });
}

// LIFECYCLE

void FirstLayerCoachOverlay::on_activate() {
    OverlayBase::on_activate();
    if (stage_ == SETUP) {
        refresh_setup();
    } else {
        refresh_running();
        refresh_map();
    }
    set_stage(stage_);
}

void FirstLayerCoachOverlay::on_deactivating(DeactivateReason reason) {
    decision_awake_.reset();
    OverlayBase::on_deactivating(reason);
    if (reason != DeactivateReason::NavigateAway || raise_in_progress()) {
        return;
    }
    // Covered (Print Status opening for the print) or closed by the user: only
    // a close leaves the stack.
    object_lifetime_.defer("FirstLayerCoachOverlay::left", [this]() {
        lv_obj_t* root = get_root();
        if (!raise_in_progress() && root && !helix::nav::is_in_stack(root)) {
            on_left();
        }
    });
}

void FirstLayerCoachOverlay::cleanup() {
    cancel_confirm_timer();
    decision_awake_.reset();
    asking_ = false;
    stop_observing();
    save_wait_observer_.reset();
    OverlayBase::cleanup();
}

bool FirstLayerCoachOverlay::session_active() const {
    return stage_ == STARTING || stage_ == RUNNING || stage_ == JUDGE;
}

void FirstLayerCoachOverlay::set_stage(Stage s) {
    stage_ = s;
    if (s == JUDGE || s == RESULT) {
        decision_awake_.acquire();
    } else {
        decision_awake_.reset();
    }
    if (subjects_initialized_) {
        lv_subject_set_int(&stage_subject_, s);
    }
}

// SETUP

std::string FirstLayerCoachOverlay::refusal_text(Refusal r) {
    switch (r) {
    case Refusal::OffsetUnknown:
        return lv_tr("The printer has not reported its Z offset yet, so the coach cannot tell "
                     "where to start. Try again once it is connected.");
    case Refusal::NoRespond:
        return lv_tr("The coach listens for a message the printer sends as each strip starts, "
                     "and this printer's configuration does not load the module that sends it. "
                     "Add this line to printer.cfg, restart Klipper, and try again: [respond]");
    case Refusal::NoRoom:
        return lv_tr("The bed is too small for the test strips, or its size is unknown.");
    case Refusal::StoresSteps:
        return lv_tr("Each head keeps its own Z offset on this printer. Use its tool offset "
                     "calibration instead.");
    case Refusal::None:
        break;
    }
    return {};
}

void FirstLayerCoachOverlay::select_answer(int answer) {
    if (stage_ != SETUP && stage_ != RESULT) {
        return;
    }
    answer_ = static_cast<helix::coach::Answer>(std::clamp(answer, 0, 3));
    // A new answer starts over: a refinement waiting from the last run no longer applies.
    next_pass_.reset();
    if (subjects_initialized_) {
        lv_subject_set_int(&answer_subject_, static_cast<int>(answer_));
    }
    refresh_setup();
}

Refusal FirstLayerCoachOverlay::current_refusal() const {
    auto& state = get_printer_state();
    if (helix::zoffset::firmware_applies_z_offset_per_head(state.get_discovery())) {
        return Refusal::StoresSteps;
    }
    std::optional<int> offset;
    if (state.motion_state().z_offset_reported()) {
        offset = helix::zoffset::displayed_z_offset_microns(state);
    }
    // Unknown until the configuration arrives: that never blocks a run.
    const bool respond = state.get_discovery().has_respond().value_or(true);
    return helix::coach::start_refusal(offset, respond,
                                       helix::coach::fit_strips(build_params()).has_value());
}

helix::coach::PrintParams FirstLayerCoachOverlay::build_params() const {
    helix::coach::PrintParams p;
    const RunMaterial m = run_material();
    p.material = m.name;
    p.nozzle_temp = m.nozzle;
    p.bed_temp = m.bed;
    auto& state = get_printer_state();
    p.heated_bed = state.get_discovery().has_heater_bed();
    p.heater = state.temperature_state().active_extruder_name();
    const auto& tools = helix::ToolState::instance();
    if (p.heater.empty() && !tools.has_multiple_extruders()) {
        p.heater = "extruder";
    }
    const auto head = tools.head_number_for_nozzle(p.heater);
    if (head && tools.has_multiple_extruders()) {
        select_test_print_head(p, *head);
    }
    p.filament_diameter_mm = state.get_discovery().filament_diameter_mm();
    add_test_print_commands(p, m.catalog_id);
    if (const auto area = test_print_area()) {
        p.area = *area;
    } else {
        p.area = {};
    }
    p.nozzle_diameter_mm =
        static_cast<float>(helix::nozzle_size::nozzle_on_extruder(state, p.heater)
                               .value_or(helix::nozzle_size::kDefaultNozzleMm));
    p.max_flow_mm3_s =
        helix::max_flow::limit_for(p.material, m.catalog_id, head.value_or(-1)).mm3_s;
    helix::coach::hold_to_flow_limit(p);
    return p;
}

helix::coach::OffsetLimits
FirstLayerCoachOverlay::current_limits(const helix::coach::PrintParams& p) const {
    // Klipper bounds the toolhead's machine position: the gcode Z plus the offset.
    const AxisBounds machine = get_printer_state().motion_state().get_axis_bounds();
    if (!machine.has_z) {
        return {};
    }
    return helix::coach::offset_limits(p, machine.z_min, machine.z_max);
}

void FirstLayerCoachOverlay::refresh_setup() {
    if (!subjects_initialized_) {
        return;
    }
    auto& state = get_printer_state();
    lv_subject_set_string(
        &offset_text_, state.motion_state().z_offset_reported()
                           ? offset_text(helix::zoffset::displayed_z_offset_microns(state)).c_str()
                           : "--");
    const auto p = build_params();
    lv_subject_set_string(&material_text_,
                          fmt::format("{} · {}° / {}°", p.material,
                                      helix::units::to_display_temp_whole(p.nozzle_temp),
                                      helix::units::to_display_temp_whole(p.bed_temp))
                              .c_str());
    std::optional<int> start;
    if (state.motion_state().z_offset_reported()) {
        start = helix::zoffset::displayed_z_offset_microns(state);
    }
    lv_subject_set_string(&steps_text_, steps_text(pass_to_print(p, start)).c_str());
    const auto layout = helix::coach::fit_strips(p);
    const auto t = helix::calibration::first_layer_coach_estimate(
        layout ? helix::coach::estimate_print_seconds(p, *layout) : 0);
    // In the order they happen: the heat-up and the start macro need nobody, the strips do.
    lv_subject_set_string(&time_line_,
                          fmt::format(fmt::runtime(lv_tr("First it heats and homes, about {}")),
                                      helix::calibration::time_duration_text(t.walk_away_minutes))
                              .c_str());
    lv_subject_set_string(&time_sub_, helix::calibration::time_you_line(
                                          t.hands_minutes, lv_tr("watch each strip, then judge"))
                                          .c_str());
    const Refusal refusal = current_refusal();
    lv_subject_set_int(&can_start_, refusal == Refusal::None ? 1 : 0);
    lv_subject_set_string(&error_, refusal_text(refusal).c_str());
}

helix::coach::Pass FirstLayerCoachOverlay::pass_to_print(const helix::coach::PrintParams& p,
                                                         std::optional<int> start) const {
    const auto pass =
        next_pass_.value_or(helix::coach::pass_for(answer_, helix::coach::layer_height_mm(p)));
    return start ? helix::coach::clamp_pass(pass, *start, current_limits(p)) : pass;
}

void FirstLayerCoachOverlay::confirm_and_start() {
    if (asking_ || (stage_ != SETUP && stage_ != RESULT)) {
        return;
    }
    if (refuse_empty_toolhead(-1, object_lifetime_.token())) {
        return;
    }
    const auto params = build_params();
    if (const auto reason = test_print_start_refusal(params.macros); !reason.empty()) {
        fail_start(reason);
        return;
    }
    asking_ = true;
    confirm_test_print(
        lv_tr("Print the first-layer test?"),
        lv_tr("Clear the bed, then stay and watch each strip."), params.macros,
        object_lifetime_.token(),
        []() {
            auto& self = get_global_first_layer_coach_overlay();
            self.asking_ = false;
            self.begin_upload();
        },
        []() { get_global_first_layer_coach_overlay().asking_ = false; });
}

void FirstLayerCoachOverlay::fail_start(const std::string& message) {
    if (!message.empty()) {
        spdlog::warn("[{}] {}", get_name(), message);
    }
    set_stage(SETUP);
    refresh_setup();
    if (subjects_initialized_) {
        lv_subject_set_string(&error_, message.c_str());
    }
}

void FirstLayerCoachOverlay::begin_upload() {
    if (stage_ != SETUP && stage_ != RESULT) {
        return;
    }
    if (!api_) {
        fail_start(lv_tr("No connection to the printer."));
        return;
    }
    if (job_holds_machine_now()) {
        fail_start(lv_tr("A print is already running."));
        return;
    }
    if (const std::string blocked = AmsState::instance().nozzle_heat_blocked_reason();
        !blocked.empty()) {
        fail_start(blocked);
        return;
    }
    if (const Refusal refusal = current_refusal(); refusal != Refusal::None) {
        fail_start(refusal_text(refusal));
        return;
    }
    auto params = build_params();
    if (const auto reason = test_print_head_refusal(params); !reason.empty()) {
        fail_start(reason);
        return;
    }
    run_layer_mm_ = helix::coach::layer_height_mm(params);
    const int start = helix::zoffset::displayed_z_offset_microns(get_printer_state());
    const auto limits = current_limits(params);
    run_pass_ = pass_to_print(params, start);
    next_pass_.reset();
    if (run_pass_.relative_microns.empty()) {
        fail_start(lv_tr("This printer's Z limits leave no room for the test strips."));
        return;
    }
    params.strips = static_cast<int>(run_pass_.relative_microns.size());
    params.restore_offset_microns = start;
    const auto layout = helix::coach::fit_strips(params);
    if (!layout || !session_.start(run_pass_, start, limits, run_layer_mm_)) {
        fail_start(refusal_text(Refusal::NoRoom));
        return;
    }
    refinement_.reset();
    saw_printing_ = false;
    judged_ = 0;
    lv_subject_set_string(&error_, "");
    set_stage(STARTING);
    refresh_map();
    refresh_running();

    // The thumbnail renders off the UI thread; the upload starts once it is in
    // the file, unless this run was given up or replaced meanwhile.
    const unsigned run = ++upload_run_;
    helix::thumbs::with_thumbnails_async(
        helix::coach::generate_gcode(params, *layout), helix::coach::strips_shape(params, *layout),
        helix::declared_color(helix::get_material_for_tool(params.tool)),
        object_lifetime_.bg_cb("FirstLayerCoachOverlay::thumbnailed",
                               [this, start, run](const std::string& gcode) {
                                   if (stage_ == STARTING && run == upload_run_) {
                                       upload_test_file(gcode, start);
                                   }
                               }));
}

void FirstLayerCoachOverlay::upload_test_file(const std::string& gcode, int start) {
    const std::string file = helix::coach::upload_filename();
    spdlog::info("[{}] Uploading {} ({} bytes): {} strips from {} um, step {} um", get_name(), file,
                 gcode.size(), run_pass_.relative_microns.size(), start, run_pass_.step_microns);
    api_->transfers().upload_file("gcodes", file, gcode,
                                  object_lifetime_.bg_cb("FirstLayerCoachOverlay::uploaded",
                                                         [this]() {
                                                             // Observe before starting, so the
                                                             // first "printing" report cannot slip
                                                             // past.
                                                             begin_observing();
                                                             start_uploaded_print();
                                                         }),
                                  object_lifetime_.bg_cb("FirstLayerCoachOverlay::upload_failed",
                                                         [this](const MoonrakerError& err) {
                                                             session_.abandon();
                                                             fail_start(err.message);
                                                         }));
}

void FirstLayerCoachOverlay::start_uploaded_print() {
    helix::usage::count(helix::usage::Action::CoachRunStarted);
    auto on_failed = [this](const std::string& message) {
        if (stage_ != STARTING) {
            return; // the other report of one failed start
        }
        stop_observing();
        session_.abandon();
        delete_test_file();
        fail_start(message.empty() ? std::string(lv_tr("The printer did not start the print."))
                                   : message);
    };
    const std::string file = helix::coach::upload_filename();
    // The ordinary start path, so a toolchanger's extruder map and the pre-start
    // sends apply as to any print.
    auto* select_panel = get_print_select_panel(get_printer_state(), api_);
    if (auto* controller = select_panel ? select_panel->get_print_start_controller() : nullptr) {
        auto tok = object_lifetime_.token();
        start_observer_ = helix::ui::watch_print_start(get_printer_state(), this,
                                                       [on_failed]() { on_failed({}); });
        controller->initiate_reprint_with_routing(
            file, std::set<int>{0}, std::map<int, int>{{0, 0}}, []() {},
            [tok, on_failed]() {
                tok.defer("FirstLayerCoachOverlay::start_failed", [on_failed]() { on_failed({}); });
            });
        return;
    }
    api_->job().start_print(
        file, []() {},
        object_lifetime_.bg_cb("FirstLayerCoachOverlay::start_failed",
                               [on_failed](const MoonrakerError& err) { on_failed(err.message); }));
}

void FirstLayerCoachOverlay::delete_test_file() {
    if (!api_) {
        return;
    }
    // Reprinted from history, the strips would run with no coach to step them.
    const std::string file = helix::coach::upload_filename();
    api_->files().delete_file(
        "gcodes/" + file, []() {},
        [file](const MoonrakerError& err) {
            spdlog::warn("[First-Layer Coach] Could not delete {}: {}", file, err.message);
        });
}

// RUN

void FirstLayerCoachOverlay::begin_observing() {
    auto& state = get_printer_state();
    offset_before_ = helix::zoffset::displayed_z_offset_microns(state);
    pending_before_ = state.motion_state().get_pending_z_offset_delta();
    run_tool_ = -1;
    const auto lifetime = state.get_subjects_lifetime();
    // What the printer reported, never the value zoffset::adjust() publishes
    // ahead of it: a send the printer never applied must not count as printed.
    offset_observer_ = helix::ui::observe<int>(
        state.motion_state().get_reported_z_offset_subject(), this,
        [](FirstLayerCoachOverlay* self, int microns) { self->on_offset_reported(microns); },
        lifetime);
    // RAW_PRINT_STATE_OK: the run follows the printer's own job for the uploaded
    // file, from the edge Klipper accepts it to the edge it ends, error included.
    print_state_observer_ = helix::ui::observe_print_state(
        state.print_state().get_print_state_enum_subject(), this,
        [](FirstLayerCoachOverlay* self, PrintJobState s) { self->on_print_state(s); }, lifetime);
    if (api_ && gcode_handler_.empty()) {
        static unsigned s_serial = 0;
        gcode_handler_ = "first_layer_coach_" + std::to_string(++s_serial);
        api_->register_method_callback(
            "notify_gcode_response", gcode_handler_,
            [tok = object_lifetime_.token()](const nlohmann::json& msg) {
                const std::string* line = helix::first_gcode_response_param(msg);
                if (!line || !helix::coach::parse_marker(*line)) {
                    return;
                }
                tok.defer("FirstLayerCoachOverlay::marker", [text = *line]() {
                    get_global_first_layer_coach_overlay().on_gcode_line(text);
                });
            });
    }
}

void FirstLayerCoachOverlay::stop_observing() {
    cancel_confirm_timer();
    reported_microns_.reset();
    mismatch_since_ms_.reset();
    if (subjects_initialized_) {
        lv_subject_set_int(&unconfirmed_, 0);
    }
    start_observer_.reset();
    print_state_observer_.reset();
    offset_observer_.reset();
    if (api_ && !gcode_handler_.empty()) {
        api_->unregister_method_callback("notify_gcode_response", gcode_handler_);
    }
    gcode_handler_.clear();
}

void FirstLayerCoachOverlay::on_print_state(PrintJobState state) {
    const std::string& file = get_printer_state().print_state().get_effective_print_filename();
    const bool ours = file.find(helix::coach::upload_filename()) != std::string::npos;

    if (printer_has_job(state)) {
        if (!ours || saw_printing_) {
            return;
        }
        saw_printing_ = true;
        session_.on_print_started();
        start_confirm_timer();
        set_stage(RUNNING);
        refresh_running();
        refresh_map();
        // Print Status opens itself on every print start; the coach is what
        // this print is for, so it goes back on top once that push has run.
        if (raise_on_start_) {
            object_lifetime_.defer("FirstLayerCoachOverlay::raise", [this]() { raise_to_top(); });
        }
        return;
    }
    // A finished state from an earlier print is still showing until ours
    // starts; only an end after our own start means anything.
    if (!saw_printing_) {
        return;
    }
    session_.on_print_ended();
    stop_observing();
    delete_test_file();
    if (session_.state() == Session::State::Picking) {
        // The printer keeps the last strip's offset after the print; until the
        // user picks, it gets the start back, so the next print is not the
        // lowest strip's.
        open_judging();
        session_.restore_start();
        leave_print_status();
        spdlog::info("[{}] Test print ended; {} strips to judge", get_name(),
                     run_pass_.relative_microns.size());
    } else {
        settle_adjustment();
        fail_start(lv_tr("The print ended before the first strip. Nothing was changed."));
    }
}

void FirstLayerCoachOverlay::on_gcode_line(const std::string& line) {
    if (stage_ != STARTING && stage_ != RUNNING) {
        return;
    }
    if (session_.on_gcode_response(line)) {
        if (const int tool = helix::ToolState::instance().active_tool_index(); tool >= 0) {
            run_tool_ = tool;
        }
        refresh_running();
        refresh_map();
    }
}

void FirstLayerCoachOverlay::on_offset_reported(int microns) {
    if (stage_ != STARTING && stage_ != RUNNING) {
        return;
    }
    reported_microns_ = microns;
    session_.on_offset_reported(microns);
    refresh_running();
    refresh_map();
}

void FirstLayerCoachOverlay::check_confirmation(uint32_t now_ms) {
    if (!subjects_initialized_) {
        return;
    }
    if (stage_ != RUNNING || !reported_microns_ || *reported_microns_ == session_.asked_microns()) {
        mismatch_since_ms_.reset();
        lv_subject_set_int(&unconfirmed_, 0);
        return;
    }
    if (!mismatch_since_ms_) {
        mismatch_since_ms_ = now_ms;
    }
    lv_subject_set_int(&unconfirmed_, now_ms - *mismatch_since_ms_ >= kUnconfirmedMs ? 1 : 0);
}

void FirstLayerCoachOverlay::start_confirm_timer() {
    if (confirm_timer_) {
        return;
    }
    confirm_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<FirstLayerCoachOverlay*>(lv_timer_get_user_data(t));
            self->check_confirmation(lv_tick_get());
        },
        kConfirmCheckMs, this);
}

void FirstLayerCoachOverlay::cancel_confirm_timer() {
    helix::ui::lv_timer_cancel_safe(confirm_timer_);
    confirm_timer_ = nullptr;
}

void FirstLayerCoachOverlay::send_adjustment(const Session::Adjustment& a) {
    auto& state = get_printer_state();
    // While the strips print, the delta is the session's, computed from what it
    // last asked, so a report still in flight cannot misplace a step. After the
    // print the target goes through the Z-offset tools' route from what the
    // printer shows, which knows the firmwares that clear the offset at the end.
    const bool printing = stage_ == STARTING || stage_ == RUNNING;
    if (!printing && blocked_after_print() != nullptr) {
        return;
    }
    const int base = printing ? a.target_microns - a.delta_microns
                              : helix::zoffset::displayed_z_offset_microns(state);
    const int delta = a.target_microns - base;
    // The offset shown counts a step the printer refused, so once the print is over
    // the target itself is sent, and also when only the printer's own report differs.
    const bool absolute =
        !printing && !helix::zoffset::firmware_applies_z_offset_per_head(state.get_discovery());
    const int held = helix::zoffset::displayed_z_offset_microns(
        lv_subject_get_int(state.motion_state().get_reported_z_offset_subject()),
        state.get_persisted_z_offset_microns(),
        lv_subject_get_int(state.print_state().get_print_active_subject()) != 0,
        state.profile_state().z_offset_reapplied_per_head());
    if (delta != 0 || (absolute && held != a.target_microns)) {
        spdlog::info("[{}] Z offset {} um -> {} um", get_name(), base, a.target_microns);
        helix::zoffset::adjust(api_, &state, base / 1000.0, base / 1000.0, delta / 1000.0,
                               absolute);
    }
    if (!printing) {
        settle_adjustment();
    }
}

const char* FirstLayerCoachOverlay::blocked_after_print() const {
    // RAW_PRINT_STATE_OK: any job on the printer, whoever started it.
    if (printer_has_job(get_printer_state().print_state().get_print_job_state())) {
        return lv_tr("A print is running. Apply the result after it ends.");
    }
    // A parked head (no active tool) is still the one that printed.
    const int tool = helix::ToolState::instance().active_tool_index();
    if (tool >= 0 && run_tool_ >= 0 && tool != run_tool_) {
        return lv_tr("A different toolhead than the one asked for is on the carriage.");
    }
    return nullptr;
}

void FirstLayerCoachOverlay::settle_adjustment() {
    // The steps sent do not add up to what changed: the file puts the start offset
    // back itself, and a print start can drop the unsaved adjustment.
    // A start the printer set itself (a head's or a material's own offset) replaced
    // the adjustment from before; the strips were judged without it.
    const int start = session_.start_microns();
    const int pending = (start == offset_before_ ? pending_before_ : 0) +
                        session_.result_microns().value_or(start) - start;
    helix::zoffset::settle_adjustment(get_printer_state(), pending);
}

void FirstLayerCoachOverlay::back_off(bool to_start) {
    if (stage_ != RUNNING) {
        return;
    }
    if (to_start ? session_.back_to_start() : session_.back_up_one_step()) {
        refresh_running();
        refresh_map();
    }
}

void FirstLayerCoachOverlay::nudge(int direction) {
    if (stage_ != RUNNING || direction == 0) {
        return;
    }
    if (session_.nudge(direction > 0 ? helix::coach::kNudgeMicrons
                                     : -helix::coach::kNudgeMicrons)) {
        refresh_running();
        refresh_map();
    }
}

void FirstLayerCoachOverlay::end_test() {
    if (stage_ != RUNNING && stage_ != STARTING) {
        return;
    }
    ConfirmOptions options;
    options.owner_token = object_lifetime_.token();
    modal_confirm(
        lv_tr("End the test print?"),
        lv_tr("The print is canceled and you judge the strips printed so far."),
        ModalSeverity::Warning, lv_tr("End Test"),
        []() {
            auto& self = get_global_first_layer_coach_overlay();
            if (!self.api_) {
                return;
            }
            self.api_->job().cancel_print([]() {},
                                          [](const MoonrakerError& err) {
                                              spdlog::warn("[First-Layer Coach] Cancel failed: {}",
                                                           err.message);
                                          });
        },
        options);
}

void FirstLayerCoachOverlay::leave_print_status() {
    // The test's Print Status page offers a Reprint that would run the strips
    // without the coach, so it goes, and the coach stays on top.
    if (auto* print_status = helix::lazy_global_if_exists<PrintStatusPanel>()) {
        lv_obj_t* page = print_status->get_panel();
        if (page && helix::nav::is_in_stack(page)) {
            helix::nav::close_overlay(page);
        }
    }
    if (raise_on_start_) {
        object_lifetime_.defer("FirstLayerCoachOverlay::raise", [this]() { raise_to_top(); });
    }
}

void FirstLayerCoachOverlay::on_left() {
    switch (stage_) {
    case STARTING:
    case RUNNING:
        // The back-off controls leave the screen with it, so the rest of the
        // strips print at the start height.
        if (session_.back_to_start(/*leaving=*/true)) {
            ToastManager::instance().show(
                ToastSeverity::INFO, lv_tr("The rest of the strips print at the start height."));
        }
        refresh_running();
        refresh_map();
        break;
    case JUDGE:
        discard();
        break;
    case SETUP:
    case RESULT:
        break;
    }
}

void FirstLayerCoachOverlay::refresh_running() {
    if (!subjects_initialized_) {
        return;
    }
    // What the printer reports is what is printing; the run's own value only
    // until the first report.
    lv_subject_set_string(
        &now_offset_, offset_text(reported_microns_.value_or(session_.asked_microns())).c_str());
    const int n = static_cast<int>(run_pass_.relative_microns.size());
    // The strip extruding, which a back-off counts against; the next strip's
    // offset goes out a few seconds before that strip starts.
    const int strip = session_.printing_strip();
    lv_subject_set_string(&strip_text_,
                          strip > 0
                              ? fmt::format(fmt::runtime(lv_tr("Strip {} of {}")), strip, n).c_str()
                              : lv_tr("Heating and homing"));
    const bool held = session_.mode() == Session::Mode::Manual;
    std::string next;
    if (held) {
        next = fmt::format(fmt::runtime(lv_tr("Holding {}: the rest print at this height")),
                           offset_text(session_.asked_microns()));
    } else if (const auto change = session_.next_change_microns(); change && *change != 0) {
        next = fmt::format(fmt::runtime(*change < 0 ? lv_tr("Next strip: {} lower")
                                                    : lv_tr("Next strip: {} higher")),
                           step_text(*change));
    } else if (strip > 0 && strip >= n) {
        next = lv_tr("Last strip");
    }
    lv_subject_set_string(&next_text_, next.c_str());
    lv_subject_set_int(&held_, held ? 1 : 0);
    lv_subject_set_int(&can_raise_, session_.can_nudge(helix::coach::kNudgeMicrons) ? 1 : 0);
    lv_subject_set_int(&can_lower_, session_.can_nudge(-helix::coach::kNudgeMicrons) ? 1 : 0);
    lv_subject_set_int(&coarse_, !held && run_pass_.step_microns > helix::coach::kFineStepMicrons);
}

void FirstLayerCoachOverlay::refresh_map() {
    if (!subjects_initialized_) {
        return;
    }
    const auto strips = session_.strips();
    const int n = std::min(kMaxStrips, static_cast<int>(strips.size()));
    lv_subject_set_int(&strip_count_, n);
    const bool judging = stage_ == JUDGE || stage_ == RESULT;
    for (int i = 0; i < kMaxStrips; ++i) {
        if (i >= n) {
            lv_subject_set_int(&strip_state_[i], Planned);
            lv_subject_set_string(&strip_offset_[i], "");
            continue;
        }
        const auto& s = strips[static_cast<size_t>(i)];
        StripLook look = Planned;
        if (judging && i == judged_) {
            look = Judged;
        } else if (s.backed_off) {
            look = BackedOff;
        } else if (stage_ == RUNNING && i == session_.printing_strip() - 1) {
            look = Printing;
        } else if (s.held) {
            look = Held;
        } else if (s.printed_microns) {
            look = Printed;
        }
        lv_subject_set_int(&strip_state_[i], look);
        // Once the descent stopped, a strip still to print will print at what was last set.
        const bool coming = stage_ == RUNNING && session_.mode() == Session::Mode::Manual &&
                            !s.backed_off && i >= session_.printing_strip();
        const int shown =
            coming ? session_.asked_microns() : s.printed_microns.value_or(s.planned_microns);
        // A held strip says so: two strips at one offset read as the descent
        // stopping, not as a repeat.
        lv_subject_set_string(
            &strip_offset_[i],
            s.held || coming
                ? fmt::format(fmt::runtime(lv_tr("Held at {}")), offset_text(shown)).c_str()
                : offset_text(shown).c_str());
    }
}

// JUDGING / RESULT

std::string FirstLayerCoachOverlay::judge_note(const Session::StripResult& strip,
                                               bool lowest_after_backoff) {
    if (strip.backed_off) {
        return lv_tr("You backed off while this strip printed: it is the too-low one. Pick "
                     "from the strips before it.");
    }
    if (!strip.printed_microns) {
        return lv_tr("This strip did not print.");
    }
    if (lowest_after_backoff) {
        return lv_tr("The lowest strip you can pick: the one before you backed off.");
    }
    return {};
}

void FirstLayerCoachOverlay::open_judging() {
    judged_ = 0;
    set_stage(JUDGE);
    refresh_judging();
    refresh_map();
}

void FirstLayerCoachOverlay::judge_step(int direction) {
    if (stage_ != JUDGE || direction == 0) {
        return;
    }
    judge_strip(judged_ + (direction > 0 ? 1 : -1));
}

void FirstLayerCoachOverlay::judge_strip(int strip) {
    if (stage_ != JUDGE) {
        return;
    }
    const int n = static_cast<int>(run_pass_.relative_microns.size());
    judged_ = std::clamp(strip, 0, std::max(0, n - 1));
    refresh_judging();
    refresh_map();
}

void FirstLayerCoachOverlay::refresh_judging() {
    if (!subjects_initialized_) {
        return;
    }
    const auto strips = session_.strips();
    const int n = static_cast<int>(strips.size());
    if (n == 0) {
        return;
    }
    judged_ = std::clamp(judged_, 0, n - 1);
    const auto& s = strips[static_cast<size_t>(judged_)];
    lv_subject_set_string(
        &judge_title_, fmt::format(fmt::runtime(lv_tr("Strip {} of {}")), judged_ + 1, n).c_str());
    lv_subject_set_string(&judge_offset_,
                          offset_text(s.printed_microns.value_or(s.planned_microns)).c_str());
    const auto backed_off = session_.backed_off_strip();
    const bool lowest =
        backed_off && judged_ < *backed_off && session_.lowest_candidate() == judged_;
    lv_subject_set_string(&judge_note_, judge_note(s, lowest).c_str());
    lv_subject_set_int(&judge_candidate_, s.candidate ? 1 : 0);
    lv_subject_set_int(&judge_first_, judged_ == 0 ? 1 : 0);
    lv_subject_set_int(&judge_last_, judged_ == n - 1 ? 1 : 0);
}

void FirstLayerCoachOverlay::pick() {
    if (stage_ != JUDGE) {
        return;
    }
    if (const char* blocked = blocked_after_print()) {
        ToastManager::instance().show(ToastSeverity::WARNING, blocked);
        return;
    }
    if (!session_.pick_strip(judged_)) {
        return;
    }
    refinement_ = session_.refinement();
    show_result();
}

void FirstLayerCoachOverlay::show_result() {
    helix::usage::count(helix::usage::Action::CoachResultShown);
    set_stage(RESULT);
    refresh_map();
    if (!subjects_initialized_) {
        return;
    }
    const auto result = session_.result_microns();
    if (result && api_) {
        helix::calibration::CalibrationHistory::instance().record(
            *api_, "first_layer_coach", offset_text(*result), {{"z_offset_microns", *result}});
    }
    lv_subject_set_string(&result_offset_, result ? offset_text(*result).c_str() : "--");
    lv_subject_set_string(&before_offset_, offset_text(session_.start_microns()).c_str());
    std::string refine_text;
    if (refinement_) {
        switch (refinement_->kind) {
        case helix::coach::NextPass::Fine:
            refine_text = lv_tr("Fine-tune it");
            break;
        case helix::coach::NextPass::ShiftUp:
            refine_text = lv_tr("Try higher");
            break;
        case helix::coach::NextPass::ShiftDown:
            refine_text = lv_tr("Try lower");
            break;
        case helix::coach::NextPass::None:
            break;
        }
    }
    lv_subject_set_string(&refine_text_, refine_text.c_str());
    lv_subject_set_int(&can_refine_, refine_text.empty() ? 0 : 1);

    const auto timing =
        helix::zoffset::save_timing(helix::zoffset::current_save_route(), job_holds_machine_now());
    const bool can_save = timing != helix::zoffset::SaveTiming::Nothing;
    const bool lost_unsaved = helix::zoffset::next_print_drops_adjustment();
    lv_subject_set_int(&can_save_, can_save ? 1 : 0);
    const char* note =
        lv_tr("Applied: the next print uses it. Save it to keep it after a restart.");
    if (lost_unsaved) {
        note = can_save ? lv_tr("Applied for now. Save it, or the next print goes back to the old "
                                "height.")
                        : lv_tr("Applied for now. The next print goes back to the old height.");
    }
    lv_subject_set_string(&result_note_, note);
    lv_subject_set_string(
        &save_note_, can_save || lost_unsaved
                         ? ""
                         : lv_tr("This printer keeps the Z offset on its own: nothing to save."));
}

void FirstLayerCoachOverlay::refine() {
    if (stage_ != RESULT || !refinement_ || refinement_->kind == helix::coach::NextPass::None) {
        return;
    }
    // The next run starts from the offset just applied, which the pass is relative to.
    next_pass_ = refinement_->pass;
    confirm_and_start();
}

void FirstLayerCoachOverlay::save() {
    if (stage_ != RESULT) {
        return;
    }
    helix::usage::count(helix::usage::Action::CoachResultSaved);
    const auto timing =
        helix::zoffset::save_timing(helix::zoffset::current_save_route(), job_holds_machine_now());
    if (timing == helix::zoffset::SaveTiming::Now) {
        // The shared save asks first and warns of the Klipper restart.
        helix::zoffset::save_dirty_offsets_shared();
        return;
    }
    if (timing != helix::zoffset::SaveTiming::AfterPrint) {
        return;
    }
    lv_subject_set_string(&save_note_,
                          lv_tr("Saving restarts Klipper, so it runs once the printer is idle."));
    auto& state = get_printer_state();
    save_wait_observer_ = helix::ui::observe<int>(
        state.print_state().get_job_holds_machine_subject(), this,
        [](FirstLayerCoachOverlay* self, int holds) {
            if (holds != 0) {
                return;
            }
            self->object_lifetime_.defer("FirstLayerCoachOverlay::save_after_print", [self]() {
                self->save_wait_observer_.reset();
                helix::zoffset::save_dirty_offsets_shared();
            });
        },
        state.get_subjects_lifetime());
}

void FirstLayerCoachOverlay::discard() {
    // abandon() asks for the start offset back when the run changed it and
    // produced no result.
    session_.abandon();
    close_session();
}

void FirstLayerCoachOverlay::close_session() {
    stop_observing();
    refinement_.reset();
    next_pass_.reset();
    set_stage(SETUP);
    refresh_setup();
    close();
}

} // namespace helix::ui
