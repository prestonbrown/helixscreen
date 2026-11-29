// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_pa_tuning.h"

#include "ui_calibration_time.h"
#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_overlay_pa_nonlinear.h"
#include "ui_pa_tower.h"
#include "ui_panel_print_select.h"
#include "ui_panel_print_status.h"
#include "ui_print_start_controller.h"
#include "ui_print_tune_overlay.h"
#include "ui_toast_manager.h"

#include "active_material_provider.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_plate_context.h"
#include "calibration_catalog.h"
#include "core/observer_factory.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "i_moonraker_api.h"
#include "klipper_extruder_naming.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "material_settings_manager.h"
#include "material_z_offset_state.h"
#include "max_flow.h"
#include "nozzle_size.h"
#include "pa_tower_plan.h"
#include "pa_tower_start.h"
#include "panel_widget_size.h"
#include "preset_materials.h"
#include "print_start_analyzer.h"
#include "printer_state.h"
#include "spoolman_types.h"
#include "tool_state.h"
#include "tune_controller.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <ctime>
#include <map>
#include <set>
#include <string>

namespace helix::ui {

namespace {

/// The material loaded for @p tool (-1: the printer's one head) and the nozzle
/// and bed temperatures its lane or spool record gives it, when a spool is
/// loaded and names a material.
struct LoadedMaterial {
    std::string material;
    int nozzle = 0;
    int bed = 0;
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
    return LoadedMaterial{active->material_name, nozzle, active->material_info.bed_temp};
}

/// The material chip that names the loaded spool's material, or -1.
int loaded_chip(const std::optional<LoadedMaterial>& loaded) {
    if (!loaded) {
        return -1;
    }
    for (int i = 0; i < helix::presets::kPresetCount; ++i) {
        if (helix::text_io::equals_ignore_case(helix::presets::name(i), loaded->material)) {
            return i;
        }
    }
    return -1;
}

/// A material chip's print temperatures: the loaded spool's when the chip names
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

/// Ramp endpoint step on the setup screen, per extruder kind.
float ramp_step(helix::pa::ExtruderKind kind) {
    return kind == helix::pa::ExtruderKind::Bowden ? 0.05f : 0.005f;
}

/// Outer clearance the tower needs on each side of its centre: the wall, the
/// brim, and a margin from the bed edge.
constexpr float kBedMarginMm = 10.0f;

std::string utc_now_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

int user_int(lv_event_t* e) {
    return helix::ui::event_user_int(e).value_or(0);
}

} // namespace

PaTuningOverlay::PaTuningOverlay() : session_([this](float k) { send_k(k); }) {}

bool PaTuningOverlay::may_send() const {
    // Outside our own print, a job on the machine is someone else's: K sent
    // now would land in their print.
    return session_.state() == helix::pa::TuningSession::State::Printing ||
           !job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

void PaTuningOverlay::send_k(float k) {
    if (!may_send()) {
        spdlog::warn("[{}] Not sending K={:.4f}: another print holds the machine", get_name(), k);
        return;
    }
    helix::tune::set_pressure_advance(api_, extruder_, k);
}

bool PaTuningOverlay::nudge_by(float delta) {
    if (stage_ != RUNNING || !session_.nudge(delta)) {
        return false;
    }
    refresh_running();
    return true;
}

PaTuningOverlay::~PaTuningOverlay() {
    print_state_observer_.reset();
    layer_observer_.reset();
    pa_observer_.reset();
    active_tool_observer_.reset();
    if (!StaticPanelRegistry::is_destroyed()) {
        deinit_subjects();
    }
}

// SUBJECTS

void PaTuningOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(stage_subject_, SETUP, "pa_tune_stage", subjects_);
        heads_.init_subjects("pa_tune", subjects_);
        for (int i = 0; i < kPresetSlots; ++i) {
            UI_MANAGED_SUBJECT_INT(preset_selected_[i], i == 0 ? 1 : 0,
                                   fmt::format("pa_tune_preset_selected_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(preset_temp_[i], preset_temp_buf_[i], "",
                                      fmt::format("pa_tune_preset_temp_{}", i).c_str(), subjects_);
        }
        UI_MANAGED_SUBJECT_INT(kind_subject_, 0, "pa_tune_kind", subjects_);
        UI_MANAGED_SUBJECT_STRING(start_k_, start_k_buf_, "0.0000", "pa_tune_start_k", subjects_);
        UI_MANAGED_SUBJECT_STRING(end_k_, end_k_buf_, "0.1000", "pa_tune_end_k", subjects_);
        UI_MANAGED_SUBJECT_STRING(summary_, summary_buf_, "", "pa_tune_summary", subjects_);
        UI_MANAGED_SUBJECT_STRING(nl_accel_, nl_accel_buf_, "", "pa_tune_nl_accel", subjects_);
        UI_MANAGED_SUBJECT_STRING(flow_note_, flow_note_buf_, "", "pa_tune_flow_note", subjects_);
        UI_MANAGED_SUBJECT_INT(flow_state_, 0, "pa_tune_flow_state", subjects_);
        UI_MANAGED_SUBJECT_INT(can_start_, 1, "pa_tune_can_start", subjects_);
        UI_MANAGED_SUBJECT_INT(nl_available_, 0, "pa_tune_nl_available", subjects_);
        UI_MANAGED_SUBJECT_INT(nl_mode_, 0, "pa_tune_nl_mode", subjects_);

        UI_MANAGED_SUBJECT_STRING(k_big_, k_big_buf_, "--", "pa_tune_k_big", subjects_);
        UI_MANAGED_SUBJECT_STRING(layer_text_, layer_text_buf_, "", "pa_tune_layer_text",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(mode_text_, mode_text_buf_, "", "pa_tune_mode_text", subjects_);
        UI_MANAGED_SUBJECT_INT(manual_, 0, "pa_tune_manual", subjects_);
        UI_MANAGED_SUBJECT_INT(step_idx_subject_, step_idx_, "pa_tune_step_idx", subjects_);

        UI_MANAGED_SUBJECT_INT(band_count_, 0, "pa_tune_band_count", subjects_);
        for (int i = 0; i < kMaxBands; ++i) {
            UI_MANAGED_SUBJECT_STRING(band_range_[i], band_range_buf_[i], "",
                                      fmt::format("pa_tune_band_range_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(band_k_[i], band_k_buf_[i], "",
                                      fmt::format("pa_tune_band_k_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_INT(band_selected_[i], 0,
                                   fmt::format("pa_tune_band_selected_{}", i).c_str(), subjects_);
        }
        UI_MANAGED_SUBJECT_INT(keep_selected_, 0, "pa_tune_keep_selected", subjects_);
        UI_MANAGED_SUBJECT_STRING(keep_text_, keep_text_buf_, "", "pa_tune_keep_text", subjects_);
        UI_MANAGED_SUBJECT_INT(has_pick_, 0, "pa_tune_has_pick", subjects_);

        UI_MANAGED_SUBJECT_STRING(result_k_, result_k_buf_, "--", "pa_tune_result_k", subjects_);
        UI_MANAGED_SUBJECT_STRING(result_note_, result_note_buf_, "", "pa_tune_result_note",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(spoolman_text_, spoolman_text_buf_, "", "pa_tune_spoolman_text",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(can_save_spool_, 0, "pa_tune_can_save_spool", subjects_);
        UI_MANAGED_SUBJECT_INT(can_save_config_, 0, "pa_tune_can_save_config", subjects_);
        UI_MANAGED_SUBJECT_INT(can_save_material_, 0, "pa_tune_can_save_material", subjects_);
        UI_MANAGED_SUBJECT_STRING(error_, error_buf_, "", "pa_tune_error", subjects_);
        UI_MANAGED_SUBJECT_STRING(time_line_, time_line_buf_, "", "pa_tune_time_line", subjects_);
        UI_MANAGED_SUBJECT_INT(lin_blocked_, 0, "pa_tune_lin_blocked", subjects_);
        UI_MANAGED_SUBJECT_STRING(time_sub_, time_sub_buf_, "", "pa_tune_time_sub", subjects_);
        UI_MANAGED_SUBJECT_STRING(primary_text_, primary_text_buf_, "", "pa_tune_primary_text",
                                  subjects_);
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
        UI_MANAGED_SUBJECT_STRING(next_text_, next_text_buf_, "", "pa_tune_next_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(hint_, hint_buf_, "", "pa_tune_hint", subjects_);
        UI_MANAGED_SUBJECT_STRING(look_, look_buf_, "", "pa_tune_look", subjects_);
        static const char* const kCorners[3] = {"A:assets/images/pa/lin_corner_right.png",
                                                "A:assets/images/pa/lin_corner_too_little.png",
                                                "A:assets/images/pa/lin_corner_too_much.png"};
        for (int i = 0; i < 3; ++i) {
            UI_MANAGED_SUBJECT_POINTER(ref_src_[i], const_cast<char*>(kCorners[i]),
                                       fmt::format("pa_tune_ref_src_{}", i).c_str(), subjects_);
        }
        UI_MANAGED_SUBJECT_STRING(pick_band_, pick_band_buf_, "", "pa_tune_pick_band", subjects_);
        UI_MANAGED_SUBJECT_INT(band_picked_, 0, "pa_tune_band_picked", subjects_);
        UI_MANAGED_SUBJECT_STRING(pick_range_, pick_range_buf_, "", "pa_tune_pick_range",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(pick_k_, pick_k_buf_, "", "pa_tune_pick_k", subjects_);
        UI_MANAGED_SUBJECT_STRING(before_k_, before_k_buf_, "", "pa_tune_before_k", subjects_);
        UI_MANAGED_SUBJECT_STRING(apply_text_, apply_text_buf_, "", "pa_tune_apply_text",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(save_material_, save_material_buf_, "", "pa_tune_save_material",
                                  subjects_);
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
             auto& self = get_global_pa_tuning_overlay();
             if (self.stage_ == SETUP) {
                 self.set_kind(static_cast<helix::pa::ExtruderKind>(user_int(e) == 1 ? 1 : 0));
             }
         }},
        {"on_pa_tune_start_k",
         [](lv_event_t* e) { get_global_pa_tuning_overlay().adjust_ramp_k(true, user_int(e)); }},
        {"on_pa_tune_end_k",
         [](lv_event_t* e) { get_global_pa_tuning_overlay().adjust_ramp_k(false, user_int(e)); }},
        {"on_pa_tune_primary", [](lv_event_t*) { get_global_pa_tuning_overlay().setup_primary(); }},
        {"on_pa_tune_tower_tap",
         [](lv_event_t* e) {
             get_global_pa_tuning_overlay().tower_tap(
                 pa_tower_tap_height(lv_event_get_current_target_obj(e)));
         }},
        {"on_pa_tune_model",
         [](lv_event_t* e) {
             auto& self = get_global_pa_tuning_overlay();
             if (self.stage_ == SETUP) {
                 self.nl_mode_choice_ = user_int(e) == 1;
                 self.refresh_setup();
             }
         }},
        {"on_pa_tune_nudge",
         [](lv_event_t* e) { get_global_pa_tuning_overlay().nudge(user_int(e)); }},
        {"on_pa_tune_step",
         [](lv_event_t* e) {
             auto& self = get_global_pa_tuning_overlay();
             self.step_idx_ = std::clamp(user_int(e), 0, helix::pa::kStepCount - 1);
             lv_subject_set_int(&self.step_idx_subject_, self.step_idx_);
             self.refresh_running();
         }},
        {"on_pa_tune_end", [](lv_event_t*) { get_global_pa_tuning_overlay().end_test(); }},
        {"on_pa_tune_keep",
         [](lv_event_t*) { get_global_pa_tuning_overlay().select_band(kMaxBands); }},
        {"on_pa_tune_apply", [](lv_event_t*) { get_global_pa_tuning_overlay().apply_pick(); }},
        {"on_pa_tune_save_config",
         [](lv_event_t*) { get_global_pa_tuning_overlay().save_to_config(); }},
        {"on_pa_tune_save_material",
         [](lv_event_t*) { get_global_pa_tuning_overlay().save_for_material(); }},
        {"on_pa_tune_save_spool",
         [](lv_event_t*) { get_global_pa_tuning_overlay().save_to_spool(); }},
        {"on_pa_tune_discard",
         [](lv_event_t*) {
             auto& self = get_global_pa_tuning_overlay();
             // abandon() restores the original K through send_k(), which
             // stays silent while a foreign print holds the machine.
             self.session_.abandon();
             self.close_session();
         }},
        {"on_pa_tune_done", [](lv_event_t*) { get_global_pa_tuning_overlay().close_session(); }},
    });
}

// LIFECYCLE

void PaTuningOverlay::on_activate() {
    OverlayBase::on_activate();
    if (stage_ == SETUP) {
        auto& tools = helix::ToolState::instance();
        active_tool_observer_ = helix::ui::observe<int>(
            tools.get_active_tool_subject(), this,
            [](PaTuningOverlay* self, int) { self->heads_.refresh(); },
            tools.get_subjects_lifetime());
        heads_.refresh();
        pick_loaded_material();
        analyze_start_macro();
        query_max_accel();
    } else if (stage_ == RUNNING || stage_ == STARTING) {
        refresh_running();
    }
    set_stage(stage_);
}

void PaTuningOverlay::on_deactivating(DeactivateReason reason) {
    // A covered or closed tuner no longer waits on the user; on_activate() re-applies.
    decision_awake_.reset();
    OverlayBase::on_deactivating(reason);
}

void PaTuningOverlay::cleanup() {
    preset_picked_ = false;
    decision_awake_.reset();
    active_tool_observer_.reset();
    stop_observing();
    OverlayBase::cleanup();
}

bool PaTuningOverlay::session_active() const {
    return stage_ == STARTING || stage_ == RUNNING || stage_ == PICK;
}

void PaTuningOverlay::set_stage(Stage s) {
    stage_ = s;
    if (s == PICK) {
        decision_awake_.acquire();
    } else {
        decision_awake_.reset();
    }
    if (subjects_initialized_) {
        lv_subject_set_int(&stage_subject_, s);
    }
    // The Tune row's Tuner button, inline on Print Status for the whole print.
    // Never builds the tune overlay: nothing shows the button without one.
    if (auto* tune = helix::lazy_global_if_exists<PrintTuneOverlay>()) {
        tune->set_pa_session_active(session_active());
    }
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
    if (stage_ != SETUP) {
        return;
    }
    heads_.select(head);
    // Another head holds another spool: it picks the material again, and
    // gives a tapped chip that head's temperatures.
    pick_loaded_material();
    refresh_model_choice();
}

void PaTuningOverlay::select_preset(int slot) {
    if (stage_ != SETUP) {
        return;
    }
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
            // The nozzle's alone: it fits beside the name in the nonlinear setup's narrow chips;
            // the picked material's bed temperature is on the caption line.
            temps ? fmt::format("{}°", helix::units::to_display_temp_whole(temps->nozzle)).c_str()
                  : "");
        lv_subject_set_int(&preset_selected_[i], i == selected_preset_ ? 1 : 0);
    }
}

void PaTuningOverlay::set_kind(helix::pa::ExtruderKind kind) {
    kind_ = kind;
    ramp_ = helix::pa::default_ramp(kind);
    lv_subject_set_int(&kind_subject_, static_cast<int>(kind));
    refresh_setup();
}

void PaTuningOverlay::adjust_ramp_k(bool start, int direction) {
    if (stage_ != SETUP || direction == 0) {
        return;
    }
    const float delta = ramp_step(kind_) * (direction > 0 ? 1.0f : -1.0f);
    float& k = start ? ramp_.start_k : ramp_.end_k;
    k = helix::pa::clamp_k(std::round((k + delta) * 10000.0f) / 10000.0f);
    refresh_setup();
}

helix::pa::TestPrintParams PaTuningOverlay::build_params() const {
    helix::pa::TestPrintParams p;
    p.bands = ramp_.bands;
    p.nozzle_temp = nozzle_temp_;
    p.bed_temp = bed_temp_;
    p.material = helix::presets::name(selected_preset_);
    if (const auto mat = filament::find_material(p.material)) {
        // An enclosure material warps under a full part-cooling fan.
        p.fan_percent = mat->needs_enclosure() ? 20 : 100;
    }
    auto& state = get_printer_state();
    p.filament_diameter_mm = state.get_discovery().filament_diameter_mm();
    p.macros = machine_macros();
    p.skip_prime = start_macro_purges_;
    if (const auto area = printable_area()) {
        p.bed_x_min = area->x_min;
        p.bed_x_max = area->x_max;
        p.bed_y_min = area->y_min;
        p.bed_y_max = area->y_max;
    } else {
        p.bed_x_min = p.bed_x_max = p.bed_y_min = p.bed_y_max = 0.0f;
    }
    const ChosenHead head = chosen_head();
    p.nozzle_diameter_mm = static_cast<float>(
        helix::nozzle_size::head_nozzle(helix::nozzle_size::inputs_from_state(state),
                                        helix::tool_number_for_extruder(head.extruder).value_or(0))
            .value_or(helix::nozzle_size::kDefaultNozzleMm));
    p.tool = head.tool;
    if (head.tool >= 0) {
        // Mount the head without a filament change: on a rig whose T<n> loads a
        // lane, the backend knows the head-only command.
        const AmsBackend* backend = AmsState::instance().get_backend();
        // HEAD_LABEL_OK: with no AMS backend a tool is a head
        p.select_head_gcode = backend
                                  ? backend->head_select_gcode(head.tool)
                                  : "T" + std::to_string(head.tool); // DISPLAY_NUMBERING_OK: gcode
    }
    p.heater = head.extruder;
    p.restore_k = state.temperature_state().extruder_pressure_advance(head.extruder);
    const auto branded = MaterialSettingsManager::instance().get_preset_filament(selected_preset_);
    const auto limit =
        helix::max_flow::limit_for(p.material, branded ? branded->filament_id : std::string(),
                                   helix::tool_number_for_extruder(head.extruder).value_or(0));
    p.max_flow_mm3_s = limit.mm3_s;
    p.max_flow_is_hotend_cap = limit.source == helix::max_flow::Source::Hotend;
    helix::pa::hold_to_flow_limit(p);
    return p;
}

helix::pa::MachineMacros PaTuningOverlay::machine_macros() {
    const auto& cache = MacroParamCache::instance();
    const std::vector<std::string> starts(std::begin(PrintStartAnalyzer::kMacroNames),
                                          std::end(PrintStartAnalyzer::kMacroNames));
    const std::vector<std::string> ends(std::begin(PrintStartAnalyzer::kEndMacroNames),
                                        std::end(PrintStartAnalyzer::kEndMacroNames));
    return helix::pa::pick_machine_macros(
        starts, ends, [&cache](const std::string& name) -> std::optional<std::vector<std::string>> {
            if (!cache.has_macro(name)) {
                return std::nullopt;
            }
            std::vector<std::string> params;
            for (const auto& param : cache.get(name).params) {
                params.push_back(param.name);
            }
            return params;
        });
}

std::optional<helix::pa::PrintArea> PaTuningOverlay::printable_area() {
    auto& state = get_printer_state();
    const AxisBounds machine = state.motion_state().get_axis_bounds();
    const AxisBounds gcode = state.motion_state().get_gcode_axis_bounds();
    helix::pa::AreaSources src;
    src.has_axes = gcode.has_x && gcode.has_y;
    src.axis_x_min = gcode.x_min;
    src.axis_x_max = gcode.x_max;
    src.axis_y_min = gcode.y_min;
    src.axis_y_max = gcode.y_max;
    const auto& discovery = state.get_discovery();
    src.round_bed = circular_bed_kinematics(discovery.kinematics());
    const BuildVolume& volume = discovery.build_volume();
    if (volume.plate_x_max > volume.plate_x_min && volume.plate_y_max > volume.plate_y_min) {
        // The plate is declared in machine space; shift it by the same offset
        // that turns the machine axes into gcode ones.
        const float dx = gcode.x_min - machine.x_min;
        const float dy = gcode.y_min - machine.y_min;
        src.has_plate = true;
        src.plate_x_min = volume.plate_x_min + dx;
        src.plate_x_max = volume.plate_x_max + dx;
        src.plate_y_min = volume.plate_y_min + dy;
        src.plate_y_max = volume.plate_y_max + dy;
    }
    return helix::pa::printable_area(src);
}

void PaTuningOverlay::analyze_start_macro() {
    if (!api_ || start_analysis_in_flight_) {
        return;
    }
    start_analysis_in_flight_ = true;
    auto tok = object_lifetime_.token();
    PrintStartAnalyzer analyzer;
    analyzer.analyze(
        api_,
        [tok, this](const PrintStartAnalysis& analysis) {
            tok.defer("PaTuningOverlay::start_macro_analysed",
                      [this, purges = analysis.has_operation(PrintStartOpCategory::PURGE_LINE)]() {
                          start_analysis_in_flight_ = false;
                          start_macro_purges_ = purges;
                          spdlog::debug("[{}] Start macro {} a purge line", get_name(),
                                        purges ? "draws" : "draws no");
                      });
        },
        [tok, this](const MoonrakerError& err) {
            tok.defer("PaTuningOverlay::start_macro_analysis_failed", [this, msg = err.message]() {
                start_analysis_in_flight_ = false;
                spdlog::debug("[{}] Start macro analysis failed: {}", get_name(), msg);
            });
        });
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

void PaTuningOverlay::refresh_flow_note(const helix::pa::TestPrintParams& params, bool nonlinear) {
    const auto limit_name = [&params]() -> std::string {
        return params.max_flow_is_hotend_cap ? std::string(lv_tr("hotend")) : params.material;
    };
    const auto mm3 = [](float v) { return helix::max_flow::text_for_field(v); };
    const auto bp = helix::widget_size::current_breakpoint();
    const bool small = bp == UiBreakpoint::Micro || bp == UiBreakpoint::Tiny;
    std::string note;
    bool over = false;
    if (params.max_flow_mm3_s > 0.0f && nonlinear) {
        const auto plan = PaNonlinearOverlay::tower_plan(params);
        over = plan.config_over_limit;
        const auto& cfg = get_printer_state().get_discovery().pa_test_config();
        const float config_fast = cfg.value_or(helix::pa::PaTestConfig{}).fast_velocity_mm_s;
        if (over) {
            note = small ? fmt::format(fmt::runtime(lv_tr("Over {} mm³/s: prints at {:.0f} mm/s.")),
                                       mm3(params.max_flow_mm3_s), plan.config.fast_velocity_mm_s)
                         : fmt::format(fmt::runtime(lv_tr(
                                           "At {:.0f} mm/s the tower needs {} mm³/s, over the {} "
                                           "limit of {} mm³/s. It prints at {:.0f} mm/s.")),
                                       config_fast, mm3(plan.config_flow_mm3_s), limit_name(),
                                       mm3(params.max_flow_mm3_s), plan.config.fast_velocity_mm_s);
        } else if (plan.changed) {
            note = small ? fmt::format(fmt::runtime(lv_tr("Fast: {:.0f} mm/s, {} mm³/s.")),
                                       plan.config.fast_velocity_mm_s, mm3(plan.flow_mm3_s))
                         : fmt::format(fmt::runtime(lv_tr("Fast sections print at {:.0f} mm/s, {} "
                                                          "mm³/s of the {} limit of {} mm³/s.")),
                                       plan.config.fast_velocity_mm_s, mm3(plan.flow_mm3_s),
                                       limit_name(), mm3(params.max_flow_mm3_s));
        }
    } else if (params.max_flow_mm3_s > 0.0f) {
        helix::pa::TestPrintParams asked = params;
        asked.wall_speed_mm_s = helix::pa::TestPrintParams{}.wall_speed_mm_s;
        over = params.wall_speed_mm_s < asked.wall_speed_mm_s;
        if (over) {
            note =
                small
                    ? fmt::format(fmt::runtime(lv_tr("Over {} mm³/s: prints at {:.0f} mm/s.")),
                                  mm3(params.max_flow_mm3_s), params.wall_speed_mm_s)
                    : fmt::format(
                          fmt::runtime(lv_tr("At {:.0f} mm/s the walls need {} mm³/s, over the {} "
                                             "limit of {} mm³/s. They print at {:.0f} mm/s.")),
                          asked.wall_speed_mm_s, mm3(helix::pa::wall_flow_mm3_s(asked)),
                          limit_name(), mm3(params.max_flow_mm3_s), params.wall_speed_mm_s);
        }
    }
    lv_subject_set_int(&flow_state_, note.empty() ? 0 : (over ? 2 : 1));
    lv_subject_set_string(&flow_note_, note.c_str());
}

void PaTuningOverlay::refresh_model_choice() {
    const auto model =
        get_printer_state().temperature_state().extruder_pa_model(chosen_head().extruder);
    const bool available = model.selectable();
    lv_subject_set_int(&nl_available_, available ? 1 : 0);
    lv_subject_set_int(&nl_mode_, available && nl_mode_choice_.value_or(model.nonlinear()) ? 1 : 0);
}

void PaTuningOverlay::start_nonlinear() {
    if (stage_ != SETUP || lv_subject_get_int(&nl_mode_) != 1) {
        return;
    }
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        fail_start(lv_tr("A print is already running."));
        return;
    }
    if (refuse_blocked_nozzle()) {
        return;
    }
    const auto params = build_params();
    if (refuse_unmountable_head(params)) {
        return;
    }
    lv_subject_set_string(&error_, "");
    auto& nl = get_global_pa_nonlinear_overlay();
    nl.set_api(api_);
    nl.begin(params, kind_);
}

void PaTuningOverlay::refresh_setup() {
    refresh_model_choice();
    lv_subject_set_string(&start_k_, helix::pa::format_k(ramp_.start_k).c_str());
    lv_subject_set_string(&end_k_, helix::pa::format_k(ramp_.end_k).c_str());

    const auto params = build_params();
    const int layers = helix::pa::layer_count(params.geometry, params.bands);
    // A classic K tower on a nonlinear model would overwrite part of it: the
    // sweep gives way to the reason, and the start refuses.
    const bool nl_model =
        get_printer_state().temperature_state().extruder_pa_model(params.heater).nonlinear();
    lv_subject_set_int(&lin_blocked_, nl_model && lv_subject_get_int(&nl_mode_) == 0 ? 1 : 0);
    const std::string text =
        nl_model
            ? std::string(lv_tr("This extruder runs the nonlinear model. A classic K tower would "
                                "overwrite part of it: use the Nonlinear tuner."))
            : fmt::format(
                  fmt::runtime(
                      lv_tr("{} bands, {} apart. Prints a {:.0f} mm square, {:.0f} mm tall.")),
                  ramp_.bands,
                  helix::pa::format_k(ramp_.bands > 1 ? (ramp_.end_k - ramp_.start_k) /
                                                            static_cast<float>(ramp_.bands - 1)
                                                      : 0.0f),
                  params.geometry.size_mm, helix::pa::layer_z(params.geometry, layers));
    // Whether the tower runs the user's own start macro or homes and heats by itself.
    const std::string starts =
        params.macros.start.empty()
            ? std::string(lv_tr("It homes and heats on its own (no start macro found)."))
            : fmt::format(fmt::runtime(lv_tr("It starts with your {} macro.")),
                          params.macros.start);
    lv_subject_set_string(&summary_,
                          nl_model ? text.c_str() : fmt::format("{} {}", text, starts).c_str());

    auto& state = get_printer_state();
    const bool busy = job_holds_machine(state.print_state().get_print_lifecycle());
    const bool nl = lv_subject_get_int(&nl_mode_) == 1;
    lv_subject_set_int(&can_start_, (!busy && (nl || ramp_.end_k > ramp_.start_k)) ? 1 : 0);

    // The footer: how long it prints on its own, and what it needs from the user.
    helix::calibration::TimeEstimate est;
    // The tower count comes from the procedure itself, as the cards do.
    const helix::pa::NonlinearProcedure order(kind_, helix::pa::ModelKind::Tanh);
    refresh_flow_note(params, nl);
    if (nl) {
        est = helix::calibration::nonlinear_pa_run_estimate(
            order.pass_count(), PaNonlinearOverlay::tower_plan(params).seconds);
    } else {
        est =
            helix::calibration::linear_pa_tower_estimate(helix::pa::estimate_print_seconds(params));
    }
    // The calibration screens' shared wording for time. With room for it,
    // what pressure advance is for leads, over both times on one line.
    const std::string away = helix::calibration::time_away_line(
        helix::calibration::AwayKind::Prints, est.walk_away_minutes);
    const auto bp = helix::widget_size::current_breakpoint();
    if (bp == UiBreakpoint::Micro || bp == UiBreakpoint::Tiny) {
        lv_subject_set_string(&time_line_, away.c_str());
        lv_subject_set_string(&time_sub_,
                              helix::calibration::time_you_line(std::max(1, est.hands_minutes),
                                                                nl ? lv_tr("one look at each tower")
                                                                   : lv_tr("pick the band"))
                                  .c_str());
    } else {
        lv_subject_set_string(&time_line_,
                              lv_tr("Pressure advance keeps corners sharp and lines even."));
        lv_subject_set_string(&time_sub_, fmt::format("{}. {}.", away,
                                                      helix::calibration::time_you_line(
                                                          std::max(1, est.hands_minutes)))
                                              .c_str());
    }
    lv_subject_set_string(&primary_text_, nl ? lv_tr("Start Tuning") : lv_tr("Print Tower"));
    lv_subject_set_string(&save_material_, fmt::format(fmt::runtime(lv_tr("Save for {}")),
                                                       helix::presets::name(selected_preset_))
                                               .c_str());
    lv_subject_set_string(&material_temps_,
                          fmt::format("{}° / {}°",
                                      helix::units::to_display_temp_whole(nozzle_temp_),
                                      helix::units::to_display_temp_whole(bed_temp_))
                              .c_str());

    // The nonlinear tuner's towers: what each sweeps and judges, its picture by the side judged.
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
    refresh_towers();
}

void PaTuningOverlay::setup_primary() {
    if (lv_subject_get_int(&nl_mode_) == 1) {
        start_nonlinear();
    } else {
        confirm_and_start();
    }
}

void PaTuningOverlay::refresh_towers() {
    lv_obj_t* root = overlay_root_;
    if (!root) {
        return;
    }
    const auto set = [root](const char* name, const PaTowerModel& m) {
        if (lv_obj_t* t = lv_obj_find_by_name(root, name)) {
            pa_tower_set_model(t, m);
        }
    };
    const bool planning = stage_ == SETUP;
    const auto& g = planning ? build_params().geometry : session_.geometry();
    const auto& ramp = planning ? ramp_ : session_.ramp();
    const int total = helix::pa::layer_count(g, ramp.bands);

    // The planned bands: where each starts and ends, and the K it prints at.
    PaTowerModel m;
    m.banded = true;
    m.height_mm = helix::pa::layer_z(g, total);
    std::vector<PaTowerBand> planned;
    int band = -2;
    for (int layer = 1; layer <= total; ++layer) {
        const int b = helix::pa::band_for_layer(g, ramp.bands, layer);
        const float z_low = layer > 1 ? helix::pa::layer_z(g, layer - 1) : 0.0f;
        if (b < 0) {
            m.base_mm = helix::pa::layer_z(g, layer);
            continue;
        }
        if (b != band) {
            planned.push_back({z_low, z_low,
                               helix::pa::format_k(helix::pa::ramp_k_for_layer(g, ramp, layer)),
                               PaBandState::Planned});
            band = b;
        }
        planned.back().z_high = helix::pa::layer_z(g, layer);
    }

    PaTowerModel setup = m;
    setup.bands = planned;
    setup.fill = PaTowerFill::Preview;
    set("pa_tune_setup_tower", setup);

    PaTowerModel run = m;
    run.bands = planned;
    const int layer = session_.layer();
    run.fill = stage_ == RUNNING && layer > 0 ? PaTowerFill::Live : PaTowerFill::Outline;
    run.printed_mm = layer > 0 ? helix::pa::layer_z(g, layer) : 0.0f;
    for (auto& b : run.bands) {
        b.state = run.printed_mm >= b.z_high - 1e-3f ? PaBandState::Printed
                  : run.printed_mm > b.z_low         ? PaBandState::Printing
                                                     : PaBandState::Planned;
    }
    if (session_.mode() == helix::pa::TuningSession::Mode::Manual) {
        run.held_from_mm = run.printed_mm;
        run.held_label = helix::pa::format_k(session_.current_k());
    }
    set("pa_tune_run_tower", run);

    // The pick: what the printer reported, band by band.
    PaTowerModel pick = m;
    pick.fill = PaTowerFill::Full;
    for (const auto& b : session_.bands(kMaxBands)) {
        pick.bands.push_back({b.z_low, b.z_high, helix::pa::format_k(b.k), PaBandState::Printed});
    }
    pick.selected = picked_ >= 0 && picked_ < kMaxBands ? picked_ : -1;
    set("pa_tune_pick_tower", pick);

    PaTowerModel inset = m;
    inset.bands = planned;
    inset.fill = PaTowerFill::Wall;
    inset.scale = false;
    set("pa_tune_ref_tower", inset);
}

ConfirmOptions PaTuningOverlay::owned_confirm() {
    ConfirmOptions options;
    options.owner_token = object_lifetime_.token();
    return options;
}

void PaTuningOverlay::confirm_and_start() {
    if (stage_ != SETUP) {
        return;
    }
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        fail_start(lv_tr("A print is already running."));
        return;
    }
    if (refuse_blocked_nozzle()) {
        return;
    }
    const auto params = build_params();
    if (refuse_unmountable_head(params) || refuse_nonlinear_model(params)) {
        return;
    }
    if (refuse_empty_toolhead(params.tool, object_lifetime_.token())) {
        return;
    }
    const std::string msg = fmt::format(
        "{}\n\n{}",
        fmt::format(fmt::runtime(lv_tr("Clear the plate and load {}. The tower prints in the "
                                       "middle of the bed.")),
                    params.material),
        lv_tr("Pressure advance climbs as the tower grows. Watch the corners: tap - or + "
              "whenever you like and the ramp stops so you can judge your own value."));
    confirm_tower_print(msg, object_lifetime_.token(),
                        []() { get_global_pa_tuning_overlay().begin_upload(); });
}

void PaTuningOverlay::fail_start(const std::string& message) {
    if (!message.empty()) {
        spdlog::warn("[{}] {}", get_name(), message);
    }
    lv_subject_set_string(&error_, message.c_str());
    set_stage(SETUP);
    refresh_setup();
}

std::string PaTuningOverlay::head_mount_refusal(const helix::pa::TestPrintParams& params) {
    if (params.tool < 0 || !params.select_head_gcode.empty()) {
        return {};
    }
    return lv_tr("The printer did not say how to pick up this toolhead yet. Try again once "
                 "its filament system has finished connecting.");
}

bool PaTuningOverlay::refuse_unmountable_head(const helix::pa::TestPrintParams& params) {
    const std::string reason = head_mount_refusal(params);
    if (reason.empty()) {
        return false;
    }
    fail_start(reason);
    return true;
}

bool PaTuningOverlay::refuse_nonlinear_model(const helix::pa::TestPrintParams& params) {
    // SET_PRESSURE_ADVANCE ADVANCE= under a nonlinear model replaces only
    // linear_advance and keeps the tuned offset: a mix nobody tuned.
    if (!helix::tune::pressure_advance_is_nonlinear(params.heater)) {
        return false;
    }
    nl_mode_choice_ = true;
    fail_start(lv_tr("This printer runs a nonlinear pressure advance model, and a classic K "
                     "tower would overwrite part of it. Use the Nonlinear tuner."));
    return true;
}

bool PaTuningOverlay::refuse_blocked_nozzle() {
    // The tower heats its extruder by name, which no printer-side M104 guard
    // sees, so the filament system's refusal is checked here.
    const std::string blocked = AmsState::instance().nozzle_heat_blocked_reason();
    if (blocked.empty()) {
        return false;
    }
    fail_start(blocked);
    return true;
}

void PaTuningOverlay::begin_upload() {
    if (!api_) {
        fail_start(lv_tr("No connection to the printer."));
        return;
    }
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        fail_start(lv_tr("A print is already running."));
        return;
    }
    if (refuse_blocked_nozzle()) {
        return;
    }
    const auto params = build_params();
    if (refuse_unmountable_head(params) || refuse_nonlinear_model(params)) {
        return;
    }
    const float size_needed = params.geometry.size_mm + 2.0f * kBedMarginMm;
    if (params.bed_x_max - params.bed_x_min < size_needed ||
        params.bed_y_max - params.bed_y_min < size_needed) {
        fail_start(lv_tr("The bed is too small for the test tower, or its size is unknown."));
        return;
    }

    extruder_ = params.heater;
    tuned_tool_ = params.tool;
    session_.start(params.geometry, ramp_, params.restore_k);
    saw_printing_ = false;
    picked_ = -1;
    lv_subject_set_string(&error_, "");
    set_stage(STARTING);
    refresh_running();

    const std::string gcode = helix::pa::generate_test_gcode(params);
    spdlog::info("[{}] Uploading {} ({} bytes) for {}, K {} -> {}", get_name(), TEST_FILENAME,
                 gcode.size(), extruder_, helix::pa::format_k(ramp_.start_k),
                 helix::pa::format_k(ramp_.end_k));
    api_->transfers().upload_file(
        "gcodes", TEST_FILENAME, gcode,
        object_lifetime_.bg_cb("PaTuningOverlay::uploaded",
                               [this]() {
                                   // Observe before starting, so the first
                                   // "printing" report cannot slip past.
                                   begin_observing();
                                   start_uploaded_print();
                               }),
        object_lifetime_.bg_cb("PaTuningOverlay::upload_failed", [this](const MoonrakerError& err) {
            session_.abandon();
            fail_start(err.message);
        }));
}

std::map<int, int> PaTuningOverlay::tower_routing(int tuned_tool) {
    // The tower's tool prints on its own head: the one heated and tuned. A
    // previous job's crossover must not carry over to it.
    const int tool = std::max(0, tuned_tool);
    return {{tool, tool}};
}

void PaTuningOverlay::start_uploaded_print() {
    // The controller's failure path already shows its own error, so the setup
    // screen only returns; the raw fallback has no other message and says one.
    auto on_failed = [this](const std::string& message) {
        stop_observing();
        session_.abandon();
        delete_tower_file();
        fail_start(message);
    };
    // The reprint path: a file already on the printer gets the same pre-start
    // send (a toolchanger's extruder map) as any other start, with the
    // tower's own routing rather than the last job's.
    auto* select_panel = get_print_select_panel(get_printer_state(), api_);
    if (auto* controller = select_panel ? select_panel->get_print_start_controller() : nullptr) {
        const int tool = std::max(0, tuned_tool_);
        auto tok = object_lifetime_.token();
        controller->initiate_reprint_with_routing(
            TEST_FILENAME, std::set<int>{tool}, tower_routing(tuned_tool_), []() {},
            [tok, on_failed]() {
                tok.defer("PaTuningOverlay::start_failed", [on_failed]() { on_failed({}); });
            });
        return;
    }
    api_->job().start_print(
        TEST_FILENAME, []() {},
        object_lifetime_.bg_cb("PaTuningOverlay::start_failed",
                               [on_failed](const MoonrakerError& err) { on_failed(err.message); }));
}

void PaTuningOverlay::delete_tower_file() {
    if (!api_) {
        return;
    }
    // A tower reprinted from history would restore the K this run started
    // from, long after it stopped being the original.
    api_->files().delete_file(
        std::string("gcodes/") + TEST_FILENAME, []() {},
        [](const MoonrakerError& err) {
            spdlog::warn("[PA Tuning] Could not delete {}: {}", TEST_FILENAME, err.message);
        });
}

// RUN

void PaTuningOverlay::begin_observing() {
    auto& state = get_printer_state();
    // Whatever layer the last job left behind is not this run's: the PRINTING
    // edge replays a layer only if it moved since here.
    layer_at_observe_ = lv_subject_get_int(state.print_state().get_print_layer_current_subject());
    const auto lifetime = state.get_subjects_lifetime();
    pa_observer_ = helix::ui::observe<int>(
        state.temperature_state().get_active_extruder_pressure_advance_subject(), this,
        [](PaTuningOverlay* self, int value) { self->on_pa_reported(value); }, lifetime);
    layer_observer_ = helix::ui::observe<int>(
        state.print_state().get_print_layer_current_subject(), this,
        [](PaTuningOverlay* self, int layer) { self->on_layer(layer); }, lifetime);
    // RAW_PRINT_STATE_OK: the run follows the printer's own job for the uploaded
    // file, from the edge Klipper accepts it to the edge it ends, error included.
    print_state_observer_ = helix::ui::observe_print_state(
        state.print_state().get_print_state_enum_subject(), this,
        [](PaTuningOverlay* self, PrintJobState s) { self->on_print_state(s); }, lifetime);
}

void PaTuningOverlay::stop_observing() {
    print_state_observer_.reset();
    layer_observer_.reset();
    pa_observer_.reset();
}

void PaTuningOverlay::on_print_state(PrintJobState state) {
    const std::string& file = get_printer_state().print_state().get_effective_print_filename();
    const bool ours = file.find(TEST_FILENAME) != std::string::npos;

    if (printer_has_job(state)) {
        if (!ours || saw_printing_) {
            return;
        }
        saw_printing_ = true;
        // The session starts ramping at the first layer, not here: until then the
        // start macro is still heating, and a K sent now would queue behind its
        // M190 and time out. A layer that arrived in the same status frame, ahead of
        // the state, is replayed here.
        set_stage(RUNNING);
        if (const int layer = lv_subject_get_int(
                get_printer_state().print_state().get_print_layer_current_subject());
            layer != layer_at_observe_) {
            on_layer(layer);
        }
        refresh_running();
        // Print Status opens itself on every print start; the tuner is what
        // this print is for, so it goes back on top once that push has run.
        if (raise_on_start_) {
            object_lifetime_.defer("PaTuningOverlay::raise", [this]() { raise(kRaiseAttempts); });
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
    delete_tower_file();
    if (session_.state() == helix::pa::TuningSession::State::Picking) {
        restore_original_k();
        picked_ = -1;
        refresh_bands();
        set_stage(PICK);
        leave_print_status();
        if (lv_obj_t* root = overlay_root_) {
            pa_tower_flourish(lv_obj_find_by_name(root, "pa_tune_pick_tower"));
        }
        spdlog::info("[{}] Test print ended; {} bands to pick from", get_name(),
                     session_.bands().size());
    } else {
        fail_start(lv_tr("The print ended before any layer was printed. Nothing was changed."));
    }
}

void PaTuningOverlay::restore_original_k() {
    // A test K stays live on a cancelled tower, which never reaches its own
    // restore. Until the user accepts a band, the machine keeps the K it had.
    const auto original = session_.original_k();
    if (!original || std::fabs(session_.current_k() - *original) < 0.00005f) {
        return;
    }
    send_k(*original);
}

void PaTuningOverlay::leave_print_status() {
    // The tower's Print Status page offers a Reprint that would run the tower
    // outside the tuner. It goes, so the way out of the tuner leads back to where
    // the tuner was opened from, with the tuner on top until then.
    lv_obj_t* page = print_status_page_source_ ? print_status_page_source_() : nullptr;
    if (!page && !print_status_page_source_) {
        if (auto* print_status = helix::lazy_global_if_exists<PrintStatusPanel>()) {
            page = print_status->get_panel();
        }
    }
    if (page && helix::nav::is_in_stack(page)) {
        helix::nav::close_overlay(page);
    }
    if (raise_on_start_) {
        object_lifetime_.defer("PaTuningOverlay::raise", [this]() { raise(kRaiseAttempts); });
    }
}

void PaTuningOverlay::raise(int attempts_left) {
    lv_obj_t* root = get_root();
    if (root && helix::nav::is_on_top(root)) {
        return;
    }
    if (root && helix::nav::is_in_stack(root)) {
        // Buried under Print Status: drop it from the stack, then push it
        // again once the navigation manager has let go of it.
        close();
        if (attempts_left > 0) {
            object_lifetime_.defer("PaTuningOverlay::raise",
                                   [this, attempts_left]() { raise(attempts_left - 1); });
        }
        return;
    }
    show(lv_screen_active());
}

void PaTuningOverlay::on_layer(int layer) {
    if (!saw_printing_) {
        return;
    }
    session_.on_layer(layer);
    refresh_running();
}

void PaTuningOverlay::on_pa_reported(int subject_value) {
    // The active extruder's report; during the run that is the tuned one, but a
    // per-extruder reading is the more direct witness when it exists.
    auto k = get_printer_state().temperature_state().extruder_pressure_advance(extruder_);
    if (!k) {
        k = helix::tune::pressure_advance_from_subject(subject_value);
    }
    if (!k) {
        return;
    }
    session_.on_k_reported(*k);
    refresh_running();
}

void PaTuningOverlay::nudge(int direction) {
    if (direction == 0) {
        return;
    }
    const float step = helix::pa::kStepSizes[std::clamp(step_idx_, 0, helix::pa::kStepCount - 1)];
    nudge_by(direction > 0 ? step : -step);
}

void PaTuningOverlay::end_test() {
    if (stage_ != RUNNING && stage_ != STARTING) {
        return;
    }
    modal_confirm(
        lv_tr("End the test print?"),
        lv_tr("The print is canceled and you pick the best band from what has printed so far."),
        ModalSeverity::Warning, lv_tr("End Test"),
        []() {
            auto& self = get_global_pa_tuning_overlay();
            if (!self.api_) {
                return;
            }
            self.api_->job().cancel_print([]() {},
                                          [](const MoonrakerError& err) {
                                              spdlog::warn("[PA Tuning] Cancel failed: {}",
                                                           err.message);
                                          });
        },
        owned_confirm());
}

void PaTuningOverlay::refresh_running() {
    if (!subjects_initialized_) {
        return;
    }
    const auto& g = session_.geometry();
    lv_subject_set_string(&k_big_, helix::pa::format_k(session_.current_k()).c_str());

    const int layer = session_.layer();
    const int total = helix::pa::layer_count(g, session_.ramp().bands);
    if (layer > 0) {
        lv_subject_set_string(&layer_text_,
                              fmt::format(fmt::runtime(lv_tr("Layer {} of {} · {:.2f} mm")), layer,
                                          total, helix::pa::layer_z(g, layer))
                                  .c_str());
    } else {
        lv_subject_set_string(&layer_text_, lv_tr("Heating and homing"));
    }

    const bool manual = session_.mode() == helix::pa::TuningSession::Mode::Manual;
    lv_subject_set_int(&manual_, manual ? 1 : 0);
    std::string mode;
    if (manual) {
        mode = lv_tr("Manual: the ramp has stopped at your value");
    } else {
        const int band = helix::pa::band_for_layer(g, session_.ramp().bands, std::max(1, layer));
        mode = band < 0 ? std::string(lv_tr("Ramp: base layers"))
                        : fmt::format(fmt::runtime(lv_tr("Ramp: band {} of {}")), band + 1,
                                      session_.ramp().bands);
    }
    lv_subject_set_string(&mode_text_, mode.c_str());
    if (manual) {
        lv_subject_set_string(&next_text_, lv_tr("Your value holds to the top"));
        lv_subject_set_string(&hint_, lv_tr("Each tap sets a new value from this layer up."));
    } else {
        // The next band's K, and how far up it starts.
        const int band = helix::pa::band_for_layer(g, session_.ramp().bands, std::max(1, layer));
        std::string next;
        for (int l = std::max(1, layer) + 1; l <= total; ++l) {
            if (helix::pa::band_for_layer(g, session_.ramp().bands, l) != band) {
                next = fmt::format(
                    fmt::runtime(lv_tr("Next {} in {:.1f} mm")),
                    helix::pa::format_k(helix::pa::ramp_k_for_layer(g, session_.ramp(), l)),
                    std::max(0.0f, helix::pa::layer_z(g, l - 1) -
                                       helix::pa::layer_z(g, std::max(1, layer))));
                break;
            }
        }
        lv_subject_set_string(&next_text_, next.c_str());
        lv_subject_set_string(&hint_, lv_tr("Tap - or + to hold your own value; the ramp stops."));
    }
    refresh_bands(/*newest_first=*/true);
    refresh_towers();
}

// PICK / RESULT

void PaTuningOverlay::refresh_bands(bool newest_first) {
    auto bands = session_.bands(kMaxBands);
    if (newest_first) {
        std::reverse(bands.begin(), bands.end());
    }
    const int n = std::min(static_cast<int>(bands.size()), kMaxBands);
    for (int i = 0; i < kMaxBands; ++i) {
        if (i < n) {
            const auto& b = bands[static_cast<size_t>(i)];
            lv_subject_set_string(&band_range_[i],
                                  fmt::format("{:.1f} - {:.1f} mm", b.z_low, b.z_high).c_str());
            lv_subject_set_string(&band_k_[i], helix::pa::format_k(b.k).c_str());
        }
        lv_subject_set_int(&band_selected_[i], i == picked_ ? 1 : 0);
    }
    lv_subject_set_int(&band_count_, n);
    lv_subject_set_int(&keep_selected_, picked_ == kMaxBands ? 1 : 0);
    lv_subject_set_string(&keep_text_, fmt::format(fmt::runtime(lv_tr("Keep {}")),
                                                   helix::pa::format_k(session_.ending_k()))
                                           .c_str());
    lv_subject_set_int(&has_pick_, picked_ >= 0 ? 1 : 0);
    refresh_pick_values();
    if (!newest_first) {
        refresh_towers();
    }
}

void PaTuningOverlay::select_band(int index) {
    if (stage_ != PICK) {
        return;
    }
    const int n = lv_subject_get_int(&band_count_);
    if (index != kMaxBands && (index < 0 || index >= n)) {
        return;
    }
    picked_ = index;
    for (int i = 0; i < kMaxBands; ++i) {
        lv_subject_set_int(&band_selected_[i], i == picked_ ? 1 : 0);
    }
    lv_subject_set_int(&keep_selected_, picked_ == kMaxBands ? 1 : 0);
    lv_subject_set_int(&has_pick_, 1);
    refresh_pick_values();
    refresh_towers();
}

void PaTuningOverlay::tower_tap(float height_mm) {
    if (stage_ != PICK) {
        return;
    }
    const auto bands = session_.bands(kMaxBands);
    for (size_t i = 0; i < bands.size(); ++i) {
        if (height_mm >= bands[i].z_low && height_mm <= bands[i].z_high) {
            select_band(static_cast<int>(i));
            return;
        }
    }
}

void PaTuningOverlay::refresh_pick_values() {
    const auto original = session_.original_k();
    lv_subject_set_string(&before_k_, original ? helix::pa::format_k(*original).c_str() : "--");
    const auto bands = session_.bands(kMaxBands);
    const bool picked = picked_ >= 0 && picked_ < static_cast<int>(bands.size());
    lv_subject_set_int(&band_picked_, picked ? 1 : 0);
    if (picked) {
        const auto& b = bands[static_cast<size_t>(picked_)];
        lv_subject_set_string(&pick_band_,
                              fmt::format(fmt::runtime(lv_tr("Band {}")), picked_ + 1).c_str());
        lv_subject_set_string(
            &pick_range_,
            fmt::format(fmt::runtime(lv_tr("{:.1f} to {:.1f} mm")), b.z_low, b.z_high).c_str());
        lv_subject_set_string(&pick_k_, helix::pa::format_k(b.k).c_str());
        lv_subject_set_string(
            &apply_text_,
            fmt::format(fmt::runtime(lv_tr("Use {}")), helix::pa::format_k(b.k)).c_str());
    } else {
        const std::string k = helix::pa::format_k(session_.ending_k());
        lv_subject_set_string(&pick_band_, lv_tr("Band"));
        lv_subject_set_string(&pick_range_, "");
        lv_subject_set_string(&pick_k_, k.c_str());
        lv_subject_set_string(&apply_text_, fmt::format(fmt::runtime(lv_tr("Use {}")), k).c_str());
    }
    lv_subject_set_string(
        &look_, lv_tr("The corners, from above and the side. Measure up from the plate."));
    lv_subject_set_string(&save_material_, fmt::format(fmt::runtime(lv_tr("Save for {}")),
                                                       helix::presets::name(selected_preset_))
                                               .c_str());
}

void PaTuningOverlay::apply_pick() {
    if (stage_ != PICK || picked_ < 0) {
        return;
    }
    if (!may_send()) {
        NOTIFY_WARNING(lv_tr("A print is running. Apply the result after it ends."));
        return;
    }
    if (picked_ == kMaxBands) {
        session_.keep_current();
    } else if (!session_.pick_band(picked_, kMaxBands)) {
        return;
    }
    show_result();
}

void PaTuningOverlay::show_result() {
    const auto k = session_.result();
    if (!k) {
        return;
    }
    const std::string text = helix::pa::format_k(*k);
    lv_subject_set_string(&result_k_, text.c_str());
    active_spool_.reset();
    lv_subject_set_int(&can_save_spool_, 0);
    lv_subject_set_int(&can_save_config_, 0);
    lv_subject_set_int(&can_save_material_, 0);

    // Under a nonlinear model the tower swept linear_advance. That is no
    // classic K: a spool or a slicer reading the published record would apply
    // it as one.
    if (get_printer_state().temperature_state().extruder_pa_model(extruder_).nonlinear()) {
        lv_subject_set_string(
            &result_note_,
            fmt::format(fmt::runtime(lv_tr("{} runs a nonlinear model, so this value was not "
                                           "applied: a classic K would replace only part of it. "
                                           "To use {} as linear_advance, enter it in the "
                                           "extruder's config section.")),
                        extruder_label(), text)
                .c_str());
        lv_subject_set_string(&spoolman_text_, "");
        set_stage(RESULT);
        return;
    }

    lv_subject_set_string(
        &result_note_,
        fmt::format(
            fmt::runtime(lv_tr("Applied to {}. Klipper forgets it on restart: save {} to the "
                               "config, or enter it as Pressure advance in your "
                               "slicer's filament profile, or save it to the spool.")),
            extruder_label(), text)
            .c_str());
    lv_subject_set_string(&spoolman_text_, lv_tr("Looking for the active spool..."));
    lv_subject_set_int(&can_save_config_, api_ ? 1 : 0);
    lv_subject_set_int(&can_save_material_, 1);
    set_stage(RESULT);

    if (!api_) {
        publish_to_moonraker(*k);
        return;
    }
    // The tuned tool's own spool when the printer assigns spools per tool;
    // Spoolman's single active spool otherwise.
    if (const auto lane = helix::AmsState::instance().lane_feeding_tool(tuned_tool_);
        lane && lane->info.spoolman_id > 0) {
        fetch_result_spool(lane->info.spoolman_id);
        return;
    }
    api_->spoolman().get_spoolman_status(
        object_lifetime_.bg_cb("PaTuningOverlay::spoolman_status",
                               [this](bool connected, int spool_id) {
                                   if (!connected || spool_id <= 0) {
                                       lv_subject_set_string(&spoolman_text_,
                                                             lv_tr("No active Spoolman spool."));
                                       publish_to_moonraker(session_.result().value_or(0.0f));
                                       return;
                                   }
                                   fetch_result_spool(spool_id);
                               }),
        object_lifetime_.bg_cb(
            "PaTuningOverlay::spoolman_status_failed", [this](const MoonrakerError&) {
                lv_subject_set_string(&spoolman_text_, lv_tr("Spoolman is not available."));
                publish_to_moonraker(session_.result().value_or(0.0f));
            }));
}

void PaTuningOverlay::fetch_result_spool(int spool_id) {
    api_->spoolman().get_spoolman_spool(
        spool_id,
        object_lifetime_.bg_cb(
            "PaTuningOverlay::result_spool",
            [this](const std::optional<SpoolInfo>& spool) {
                active_spool_ = spool;
                if (spool && spool->filament_id > 0) {
                    lv_subject_set_string(
                        &spoolman_text_,
                        fmt::format(fmt::runtime(lv_tr("Active spool: {}")), spool->display_name())
                            .c_str());
                    lv_subject_set_int(&can_save_spool_, 1);
                } else {
                    lv_subject_set_string(&spoolman_text_, lv_tr("No active Spoolman spool."));
                }
                publish_to_moonraker(session_.result().value_or(0.0f));
            }),
        object_lifetime_.bg_cb(
            "PaTuningOverlay::result_spool_failed", [this](const MoonrakerError&) {
                lv_subject_set_string(&spoolman_text_, lv_tr("No active Spoolman spool."));
                publish_to_moonraker(session_.result().value_or(0.0f));
            }));
}

std::string PaTuningOverlay::extruder_label() const {
    const std::string label = helix::ToolState::instance().display_label_for_extruder(extruder_);
    return label.empty() ? std::string(lv_tr("the extruder")) : label;
}

void PaTuningOverlay::save_to_spool() {
    const auto k = session_.result();
    if (stage_ != RESULT || !k || !api_ || !active_spool_ || active_spool_->filament_id <= 0) {
        return;
    }
    lv_subject_set_int(&can_save_spool_, 0);
    const int filament_id = active_spool_->filament_id;
    const std::string name = active_spool_->display_name();
    api_->spoolman().set_spoolman_filament_extra_number(
        filament_id, kSpoolmanPaExtraKey, lv_tr("Pressure advance"), *k,
        object_lifetime_.bg_cb(
            "PaTuningOverlay::spool_saved",
            [this, name]() {
                lv_subject_set_string(
                    &spoolman_text_,
                    fmt::format(fmt::runtime(lv_tr("Saved to {}. It applies whenever this "
                                                   "filament becomes active.")),
                                name)
                        .c_str());
            }),
        object_lifetime_.bg_cb(
            "PaTuningOverlay::spool_save_failed", [this](const MoonrakerError& err) {
                lv_subject_set_int(&can_save_spool_, 1);
                helix::notify_error_tr(TR_NOOP("Failed to save to Spoolman: {}"), err);
            }));
}

void PaTuningOverlay::save_to_config() {
    const auto k = session_.result();
    if (stage_ != RESULT || !k || !api_ || lv_subject_get_int(&can_save_config_) != 1) {
        return;
    }
    const std::string value = helix::pa::format_k(*k);
    confirm_config_rewrite(
        lv_tr("Save to the printer config?"),
        fmt::format(fmt::runtime(lv_tr("Pressure advance {} is written to the {} section.")), value,
                    extruder_)
            .c_str(),
        lv_tr("Save"), []() { get_global_pa_tuning_overlay().write_config(); }, owned_confirm());
}

void PaTuningOverlay::save_for_material() {
    const auto k = session_.result();
    if (stage_ != RESULT || !k || lv_subject_get_int(&can_save_material_) != 1) {
        return;
    }
    const std::string material = helix::presets::name(selected_preset_);
    const auto entry = helix::material_pa::linear_entry(*k);
    helix::material_zoffset::MaterialZOffsetState::instance().save_pa(
        api_, material, entry, [](bool ok, const std::string& message) {
            ToastManager::instance().show(ok ? ToastSeverity::SUCCESS : ToastSeverity::ERROR,
                                          message.c_str(), ok ? 3000 : 5000);
        });
}

PaTuningOverlay::ConfigWrite PaTuningOverlay::config_write_for(const std::string& extruder,
                                                               float k) {
    const std::string value = helix::pa::format_k(k);
    return {{{helix::system::ConfigEdit::Type::ADD_KEY, "pressure_advance", value}},
            {{extruder, "pressure_advance", value}}};
}

void PaTuningOverlay::write_config() {
    const auto k = session_.result();
    if (stage_ != RESULT || !k || !api_) {
        return;
    }
    const ConfigWrite write = config_write_for(extruder_, *k);
    lv_subject_set_int(&can_save_config_, 0);
    lv_subject_set_string(&spoolman_text_, lv_tr("Writing printer.cfg and restarting Klipper"));
    auto token = object_lifetime_.token();
    config_editor_.safe_multi_edit(
        *api_, extruder_, write.edits,
        [token, this]() {
            token.defer("PaTuningOverlay::config_saved", [this]() {
                lv_subject_set_string(&spoolman_text_,
                                      lv_tr("Saved to the printer config. It survives a restart."));
            });
        },
        [token, this](const std::string& err) {
            token.defer("PaTuningOverlay::config_save_failed", [this, err]() {
                lv_subject_set_int(&can_save_config_, 1);
                lv_subject_set_string(&spoolman_text_, err.c_str());
            });
        },
        15000, write.expected);
}

void PaTuningOverlay::publish_to_moonraker(float k) {
    if (!api_) {
        return;
    }
    helix::pa::SavedK saved;
    saved.k = k;
    saved.extruder = extruder_;
    saved.material = helix::presets::name(selected_preset_);
    saved.nozzle_temp = nozzle_temp_;
    saved.updated = utc_now_iso();
    if (active_spool_) {
        saved.spool_id = active_spool_->id;
        saved.filament_id = active_spool_->filament_id;
        saved.filament_name = active_spool_->display_name();
    }
    // Read-modify-write so results for other filaments and extruders survive.
    auto post = [api = api_, saved](const nlohmann::json& existing) {
        api->database_post_item(
            helix::pa::kMoonrakerNamespace, helix::pa::kMoonrakerKey,
            helix::pa::merge_moonraker_record(existing, saved),
            []() { spdlog::debug("[PA Tuning] Result published to Moonraker"); },
            [](const MoonrakerError& err) {
                spdlog::warn("[PA Tuning] Could not publish to Moonraker: {}", err.message);
            });
    };
    api_->database_get_item(helix::pa::kMoonrakerNamespace, helix::pa::kMoonrakerKey, post,
                            [post](const MoonrakerError&) { post(nullptr); });
}

void PaTuningOverlay::close_session() {
    stop_observing();
    picked_ = -1;
    set_stage(SETUP);
    close();
}

} // namespace helix::ui
