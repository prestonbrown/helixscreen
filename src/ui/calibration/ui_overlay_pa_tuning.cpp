// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_pa_tuning.h"

#include "ui_calibration_time.h"
#include "ui_callback_helpers.h"
#include "ui_overlay_pa_nonlinear.h"

#include "active_material_provider.h"
#include "ams_state.h"
#include "app_globals.h"
#include "calibration_catalog.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "filament_database.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "material_settings_manager.h"
#include "max_flow.h"
#include "nozzle_size.h"
#include "pa_tower_plan.h"
#include "pa_tower_start.h"
#include "panel_widget_size.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <string>

namespace helix::ui {

namespace {

/// The material loaded for @p tool (-1: the printer's one head) and the nozzle
/// and bed temperatures and catalog product its lane or spool record gives it, when a spool is
/// loaded and names a material.
struct LoadedMaterial {
    std::string material;
    int nozzle = 0;
    int bed = 0;
    std::string catalog_id;
};
std::optional<LoadedMaterial> loaded_material(int tool) {
    const auto active = helix::get_material_for_tool(tool);
    if (!active || active->material_name.empty()) {
        return std::nullopt;
    }
    const int nozzle = active->material_info.nozzle_recommended();
    if (nozzle <= 0) {
        return std::nullopt;
    }
    return LoadedMaterial{active->material_name, nozzle, active->material_info.bed_temp,
                          active->catalog_id};
}

/// The material chip that stands for the loaded spool's material (ABS/ASA for ASA), or -1.
int loaded_chip(const std::optional<LoadedMaterial>& loaded) {
    return loaded ? helix::presets::slot_for_material(loaded->material) : -1;
}

/// A material chip's print temperatures: the loaded spool's when the chip stands for
/// its material, since the spool's own record outranks a material default;
/// otherwise the preset's.
std::optional<helix::presets::SlotTemps> chip_temps(int slot,
                                                    const std::optional<LoadedMaterial>& loaded) {
    auto temps = helix::presets::slot_temps(slot);
    if (temps && slot == loaded_chip(loaded)) {
        temps->nozzle = loaded->nozzle;
        if (loaded->bed > 0) {
            temps->bed = loaded->bed;
        }
    }
    return temps;
}

int user_int(lv_event_t* e) {
    return helix::ui::event_user_int(e).value_or(0);
}

} // namespace

PaTuningOverlay::~PaTuningOverlay() {
    active_tool_observer_.reset();
    if (!StaticPanelRegistry::is_destroyed()) {
        deinit_subjects();
    }
}

// SUBJECTS

void PaTuningOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        heads_.init_subjects("pa_tune", subjects_);
        for (int i = 0; i < kPresetSlots; ++i) {
            UI_MANAGED_SUBJECT_INT(preset_selected_[i], i == 0 ? 1 : 0,
                                   fmt::format("pa_tune_preset_selected_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(preset_temp_[i], preset_temp_buf_[i], "",
                                      fmt::format("pa_tune_preset_temp_{}", i).c_str(), subjects_);
        }
        UI_MANAGED_SUBJECT_INT(kind_subject_, 0, "pa_tune_kind", subjects_);
        UI_MANAGED_SUBJECT_STRING(nl_accel_, nl_accel_buf_, "", "pa_tune_nl_accel", subjects_);
        UI_MANAGED_SUBJECT_STRING(flow_note_, flow_note_buf_, "", "pa_tune_flow_note", subjects_);
        UI_MANAGED_SUBJECT_INT(flow_state_, 0, "pa_tune_flow_state", subjects_);
        UI_MANAGED_SUBJECT_INT(can_start_, 1, "pa_tune_can_start", subjects_);
        UI_MANAGED_SUBJECT_STRING(error_, error_buf_, "", "pa_tune_error", subjects_);
        UI_MANAGED_SUBJECT_INT(has_error_, 0, "pa_tune_has_error", subjects_);
        UI_MANAGED_SUBJECT_STRING(time_line_, time_line_buf_, "", "pa_tune_time_line", subjects_);
        UI_MANAGED_SUBJECT_STRING(time_sub_, time_sub_buf_, "", "pa_tune_time_sub", subjects_);
        UI_MANAGED_SUBJECT_STRING(material_temps_, material_temps_buf_, "",
                                  "pa_tune_material_temps", subjects_);
        UI_MANAGED_SUBJECT_INT(nl_pass_count_, 3, "pa_tune_nl_pass_count", subjects_);
        for (int i = 0; i < kNlPassCards; ++i) {
            UI_MANAGED_SUBJECT_STRING(nl_pass_[i], nl_pass_buf_[i], "",
                                      fmt::format("pa_tune_nl_pass_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(nl_look_[i], nl_look_buf_[i], "",
                                      fmt::format("pa_tune_nl_look_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(nl_look_short_[i], nl_look_short_buf_[i], "",
                                      fmt::format("pa_tune_nl_look_short_{}", i).c_str(),
                                      subjects_);
            UI_MANAGED_SUBJECT_POINTER(nl_thumb_[i], nullptr,
                                       fmt::format("pa_tune_nl_thumb_{}", i).c_str(), subjects_);
        }
    });
}

void PaTuningOverlay::deinit_subjects() {
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void PaTuningOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_pa_tune_tool",
         [](lv_event_t* e) { get_global_pa_tuning_overlay().select_head(user_int(e)); }},
        {"on_pa_tune_preset",
         [](lv_event_t* e) { get_global_pa_tuning_overlay().select_preset(user_int(e)); }},
        {"on_pa_tune_kind",
         [](lv_event_t* e) {
             get_global_pa_tuning_overlay().set_kind(
                 static_cast<helix::pa::ExtruderKind>(user_int(e) == 1 ? 1 : 0));
         }},
        {"on_pa_tune_primary", [](lv_event_t*) { get_global_pa_tuning_overlay().start_tuning(); }},
    });
}

// LIFECYCLE

void PaTuningOverlay::on_activate() {
    OverlayBase::on_activate();
    auto& tools = helix::ToolState::instance();
    active_tool_observer_ = helix::ui::observe<int>(
        tools.get_active_tool_subject(), this,
        [](PaTuningOverlay* self, int) { self->heads_.refresh(); }, tools.get_subjects_lifetime());
    heads_.refresh();
    set_error("");
    pick_loaded_material();
    query_max_accel();
}

void PaTuningOverlay::cleanup() {
    preset_picked_ = false;
    active_tool_observer_.reset();
    OverlayBase::cleanup();
}

// SETUP

PaTuningOverlay::ChosenHead PaTuningOverlay::choose_head(const std::vector<PhysicalHead>& heads,
                                                         bool multi_extruder, int selected,
                                                         int active_tool,
                                                         const std::string& active_extruder) {
    ChosenHead out{-1, active_extruder};
    if (heads.empty()) {
        return out;
    }
    const auto& head =
        heads[static_cast<size_t>(std::clamp(selected, 0, static_cast<int>(heads.size()) - 1))];
    if (head.extruder_name) {
        out.extruder = *head.extruder_name;
    }
    // Only several physical extruders make a tool worth selecting: lanes into
    // one hotend are a filament choice, and selecting one is a lane change.
    if (multi_extruder) {
        out.tool = head.representative_tool(active_tool);
    }
    return out;
}

PaTuningOverlay::ChosenHead PaTuningOverlay::chosen_head() const {
    auto& tools = helix::ToolState::instance();
    return choose_head(tools.heated_heads(), tools.has_multiple_extruders(), heads_.selected(),
                       tools.active_tool_index(),
                       get_printer_state().temperature_state().active_extruder_name());
}

void PaTuningOverlay::select_head(int head) {
    heads_.select(head);
    // Another head holds another spool: it picks the material again, and
    // gives a tapped chip that head's temperatures.
    pick_loaded_material();
}

void PaTuningOverlay::select_preset(int slot) {
    if (const auto temps = chip_temps(slot, loaded_material(chosen_head().tool))) {
        selected_preset_ = slot;
        preset_picked_ = true;
        nozzle_temp_ = temps->nozzle;
        bed_temp_ = temps->bed;
    }
    refresh_presets();
    refresh_setup();
}

void PaTuningOverlay::pick_loaded_material() {
    // The tuned head's spool picks the material until the user taps another chip.
    const auto loaded = loaded_material(chosen_head().tool);
    if (const int chip = loaded_chip(loaded); chip >= 0 && !preset_picked_) {
        selected_preset_ = chip;
    }
    if (const auto temps = chip_temps(selected_preset_, loaded)) {
        nozzle_temp_ = temps->nozzle;
        bed_temp_ = temps->bed;
    }
    refresh_presets();
    refresh_setup();
}

void PaTuningOverlay::refresh_presets() {
    const auto loaded = loaded_material(chosen_head().tool);
    for (int i = 0; i < kPresetSlots; ++i) {
        const auto temps = chip_temps(i, loaded);
        lv_subject_set_string(
            &preset_temp_[i],
            // The nozzle's alone: it fits beside the name in the narrow chips;
            // the picked material's bed temperature is on the caption line.
            temps ? fmt::format("{}°", helix::units::to_display_temp_whole(temps->nozzle)).c_str()
                  : "");
        lv_subject_set_int(&preset_selected_[i], i == selected_preset_ ? 1 : 0);
    }
}

void PaTuningOverlay::set_kind(helix::pa::ExtruderKind kind) {
    kind_ = kind;
    lv_subject_set_int(&kind_subject_, static_cast<int>(kind));
    refresh_setup();
}

helix::pa::TestPrintParams PaTuningOverlay::build_params() const {
    helix::pa::TestPrintParams p;
    p.nozzle_temp = nozzle_temp_;
    p.bed_temp = bed_temp_;
    p.material = helix::presets::name(selected_preset_);
    auto& state = get_printer_state();
    p.heated_bed = state.get_discovery().has_heater_bed();
    const ChosenHead head = chosen_head();
    p.nozzle_diameter_mm =
        static_cast<float>(helix::nozzle_size::nozzle_on_extruder(state, head.extruder)
                               .value_or(helix::nozzle_size::kDefaultNozzleMm));
    if (head.tool >= 0) {
        select_test_print_head(p, head.tool);
    }
    const auto branded = MaterialSettingsManager::instance().get_preset_filament(selected_preset_);
    std::string catalog_id = branded ? branded->filament_id : std::string();
    // The loaded spool's own product where the chip names its material, as for the temperatures.
    const auto loaded = loaded_material(head.tool);
    if (selected_preset_ == loaded_chip(loaded) && !loaded->catalog_id.empty()) {
        catalog_id = loaded->catalog_id;
    }
    add_test_print_commands(p, catalog_id);
    p.heater = head.extruder;
    const auto limit = helix::max_flow::limit_for(
        p.material, catalog_id,
        helix::ToolState::instance().head_number_for_nozzle(head.extruder).value_or(-1));
    p.max_flow_mm3_s = limit.mm3_s;
    p.max_flow_is_hotend_cap = limit.source == helix::max_flow::Source::Hotend;
    return p;
}

void PaTuningOverlay::query_max_accel() {
    refresh_accel_note();
    if (!api_) {
        return;
    }
    api_->advanced().get_machine_limits(
        object_lifetime_.bg_cb("PaTuningOverlay::max_accel",
                               [this](const MachineLimits& limits) {
                                   max_accel_ = limits.max_accel;
                                   refresh_accel_note();
                               }),
        object_lifetime_.bg_cb(
            "PaTuningOverlay::max_accel_failed", [this](const MoonrakerError& err) {
                spdlog::debug("[{}] No toolhead limits: {}", get_name(), err.message);
            }));
}

void PaTuningOverlay::refresh_accel_note() {
    // Kalico's guide: the tower runs at the [printer] acceleration, which should
    // be the highest the user prints with while extruding. The smallest screens
    // have one line for it.
    const auto bp = helix::widget_size::current_breakpoint();
    const bool small = bp == UiBreakpoint::Micro || bp == UiBreakpoint::Tiny;
    std::string note;
    if (max_accel_ > 0.0) {
        note = fmt::format(
            fmt::runtime(small ? lv_tr("max_accel {:.0f} mm/s²: set it to your highest.")
                               : lv_tr("Towers print at max_accel, {:.0f} mm/s². Set it to the "
                                       "highest you print with.")),
            max_accel_);
    } else {
        note = small ? lv_tr("Set max_accel to your highest.")
                     : lv_tr("Towers print at max_accel. Set it to the highest you print with.");
    }
    lv_subject_set_string(&nl_accel_, note.c_str());
}

void PaTuningOverlay::refresh_flow_note(const helix::pa::TestPrintParams& params) {
    using helix::max_flow::flow_label;
    using helix::max_flow::speed_label;
    const std::string limit_name =
        params.max_flow_is_hotend_cap ? std::string(lv_tr("hotend")) : params.material;
    const std::string limit = flow_label(params.max_flow_mm3_s);
    const auto bp = helix::widget_size::current_breakpoint();
    const bool small = bp == UiBreakpoint::Micro || bp == UiBreakpoint::Tiny;
    std::string note;
    bool over = false;
    if (params.max_flow_mm3_s > 0.0f) {
        const auto plan = PaNonlinearOverlay::tower_plan(params);
        over = plan.config_over_limit;
        const auto& cfg = get_printer_state().get_discovery().pa_test_config();
        const float config_fast = cfg.value_or(helix::pa::PaTestConfig{}).fast_velocity_mm_s;
        const std::string fast = speed_label(plan.config.fast_velocity_mm_s);
        if (over) {
            note = small ? fmt::format(fmt::runtime(lv_tr("Over {}: prints at {}.")), limit, fast)
                         : fmt::format(fmt::runtime(lv_tr("At {} the tower needs {}, over the {} "
                                                          "limit of {}. It prints at {}.")),
                                       speed_label(config_fast), flow_label(plan.config_flow_mm3_s),
                                       limit_name, limit, fast);
        } else if (plan.changed) {
            note = small ? fmt::format(fmt::runtime(lv_tr("Fast: {}, {}.")), fast,
                                       flow_label(plan.flow_mm3_s))
                         : fmt::format(fmt::runtime(lv_tr(
                                           "Fast sections print at {}, {} of the {} limit of {}.")),
                                       fast, flow_label(plan.flow_mm3_s), limit_name, limit);
        }
    }
    lv_subject_set_int(&flow_state_, note.empty() ? 0 : (over ? 2 : 1));
    lv_subject_set_string(&flow_note_, note.c_str());
}

bool PaTuningOverlay::head_runs_model() const {
    return get_printer_state()
        .temperature_state()
        .extruder_pa_model(chosen_head().extruder)
        .selectable();
}

void PaTuningOverlay::start_tuning() {
    if (!head_runs_model()) {
        return; // the button is disabled; refresh_setup() says why
    }
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        set_error(lv_tr("A print is already running."));
        return;
    }
    // The towers heat their extruder by name, which no printer-side M104 guard sees, so the
    // filament system's refusal is checked here.
    if (const std::string blocked = AmsState::instance().nozzle_heat_blocked_reason();
        !blocked.empty()) {
        set_error(blocked);
        return;
    }
    const auto params = build_params();
    if (const std::string reason = head_mount_refusal(params); !reason.empty()) {
        set_error(reason);
        return;
    }
    set_error("");
    auto& nl = get_global_pa_nonlinear_overlay();
    nl.set_api(api_);
    nl.begin(params, kind_);
}

void PaTuningOverlay::refresh_setup() {
    const auto params = build_params();
    const bool busy = job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    const bool runs_model = head_runs_model();
    lv_subject_set_int(&can_start_, !busy && runs_model ? 1 : 0);
    set_error(runs_model ? "" : lv_tr("This extruder can't run a nonlinear model."));

    // The footer: how long it prints on its own, and what it needs from the user. The tower
    // count comes from the procedure itself, as the cards do.
    const helix::pa::NonlinearProcedure order(kind_, helix::pa::ModelKind::Tanh);
    refresh_flow_note(params);
    const auto est = helix::calibration::nonlinear_pa_run_estimate(
        order.pass_count(), PaNonlinearOverlay::tower_plan(params).seconds);
    // The calibration screens' shared wording for time. With room for it,
    // what pressure advance is for leads, over both times on one line.
    const std::string away = helix::calibration::time_away_line(
        helix::calibration::AwayKind::Prints, est.walk_away_minutes);
    const int hands = std::max(1, est.hands_minutes);
    const auto bp = helix::widget_size::current_breakpoint();
    if (bp == UiBreakpoint::Micro || bp == UiBreakpoint::Tiny) {
        lv_subject_set_string(&time_line_, away.c_str());
        lv_subject_set_string(
            &time_sub_,
            helix::calibration::time_you_line(hands, lv_tr("one look at each tower")).c_str());
    } else {
        lv_subject_set_string(&time_line_,
                              lv_tr("Pressure advance keeps corners sharp and lines even."));
        lv_subject_set_string(
            &time_sub_,
            fmt::format("{}. {}.", away, helix::calibration::time_you_line(hands)).c_str());
    }
    lv_subject_set_string(&material_temps_,
                          fmt::format("{}° / {}°",
                                      helix::units::to_display_temp_whole(nozzle_temp_),
                                      helix::units::to_display_temp_whole(bed_temp_))
                              .c_str());

    // The towers: what each sweeps and judges, its picture by the side judged.
    static const char* const kThumbLeft = "A:assets/images/pa/nl_pass_1_thumb.png";
    static const char* const kThumbBoth = "A:assets/images/pa/nl_pass_2_thumb.png";
    static const char* const kThumbFrontLit = "A:assets/images/pa/nl_pass_3_thumb.png";
    static const char* const kThumbFront = "A:assets/images/pa/nl_pass_front_thumb.png";
    lv_subject_set_int(&nl_pass_count_, std::min(order.pass_count(), kNlPassCards));
    for (int i = 0; i < kNlPassCards; ++i) {
        std::string name;
        std::string look;
        std::string look_short;
        if (i < order.pass_count()) {
            const auto& pass = order.pass_at(static_cast<size_t>(i));
            name = fmt::format("{}. {}", i + 1, nonlinear_param_label(pass.sweep.param));
            // The lamp means the time offset's side light and nothing else.
            const char* thumb =
                pass.sweep.param == helix::pa::NlParam::TimeOffset ? kThumbFrontLit : kThumbFront;
            switch (pass.judge) {
            case helix::pa::TowerSide::Left:
                look = lv_tr("Left: the slow middle's edges");
                look_short = lv_tr("Left: slow middle");
                thumb = kThumbLeft;
                break;
            case helix::pa::TowerSide::LeftVsFront:
                look = lv_tr("Where sides converge");
                thumb = kThumbBoth;
                break;
            case helix::pa::TowerSide::Front:
                if (pass.sweep.param == helix::pa::NlParam::TimeOffset) {
                    look = lv_tr("Front: pause, slow spot");
                } else if (const float kept = order.kept_fraction(pass); kept < 1.0f) {
                    look = fmt::format(fmt::runtime(lv_tr("Front, {:.0f}% kept")), kept * 100.0f);
                } else {
                    look = lv_tr("Front transitions");
                }
                break;
            }
            lv_subject_set_pointer(&nl_thumb_[i], const_cast<char*>(thumb));
        }
        lv_subject_set_string(&nl_pass_[i], name.c_str());
        lv_subject_set_string(&nl_look_[i], look.c_str());
        lv_subject_set_string(&nl_look_short_[i],
                              look_short.empty() ? look.c_str() : look_short.c_str());
    }
}

void PaTuningOverlay::set_error(const std::string& message) {
    lv_subject_set_string(&error_, message.c_str());
    lv_subject_set_int(&has_error_, message.empty() ? 0 : 1);
}

std::string PaTuningOverlay::head_mount_refusal(const helix::pa::TestPrintParams& params) {
    if (auto reason = test_print_head_refusal(params); !reason.empty()) {
        return reason;
    }
    // Klipper keeps one pressure advance per motor and reports none for a nozzle that has
    // no motor of its own: the tuned value could not be read back, and saving it would
    // change every nozzle on that motor.
    if (helix::ToolState::instance().motor_for_nozzle(params.heater) != params.heater) {
        return lv_tr("This nozzle shares its extruder motor with other nozzles. Pressure advance "
                     "can't be tuned for one of them alone.");
    }
    return {};
}

void open_pa_tuning_overlay(lv_obj_t* parent_screen, IMoonrakerAPI* api) {
    auto& overlay = get_global_pa_tuning_overlay();
    overlay.set_api(api);
    overlay.show(parent_screen);
}

} // namespace helix::ui
