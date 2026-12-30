// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_filament.h"

#include "ui_ams_edit_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_external_spool_menu.h"
#include "ui_guided_load_modal.h"
#include "ui_icon.h"
#include "ui_manual_pull_prompt.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_overlay_temp_graph.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_preset_button_fit.h"
#include "ui_settings_material_temps.h"
#include "ui_spool_canvas.h"
#include "ui_temperature_utils.h"
#include "ui_unload_lane_choice.h"
#include "ui_utils.h"

#include "ams_state.h"
#include "ams_tool_park.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/temp_unit_subject.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_database.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "filament_op_router.h"
#include "filament_op_slot_resolver.h"
#include "filament_sensor_manager.h"
#include "gcode_unknown_command.h"
#include "helix/ui/text_metrics.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "material_settings_manager.h"
#include "observe_language.h"
#include "post_op_cooldown_manager.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "quick_action_buttons.h"
#include "recovery_fault_overlay.h"
#include "safety_settings_manager.h"
#include "settings_manager.h"
#include "spool_remaining_format.h"
#include "standard_macros.h"
#include "system/subject_registry.h"
#include "system/usage_actions.h"
#include "temperature_controller.h"
#include "temperature_service.h"
#include "theme_manager.h"
#include "tool_change_request.h"
#include "tool_state.h"
#include "toolhead_homing.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <utility>

using namespace helix;

// Preset slot count (0=PLA-position, 1=PETG-position, 2=ABS-position, 3=TPU-position).
// The material each slot represents is runtime-reassignable; slot identity comes
// from helix::presets (backed by MaterialSettingsManager), never a local copy.
static constexpr int kPresetCount = 4;

namespace helix::filament_presets {
bool validate_reassignment(int slot, const std::string& material) {
    if (slot < 0 || slot >= 4 || material.empty()) {
        return false;
    }
    return filament::find_material(material).has_value();
}

bool reassign_preset_if_valid(int slot, const std::string& material) {
    if (!validate_reassignment(slot, material)) {
        return false;
    }
    helix::MaterialSettingsManager::instance().set_preset_material(slot, material);
    return true;
}

void reset_to_defaults() {
    helix::MaterialSettingsManager::instance().reset_preset_materials();
}
} // namespace helix::filament_presets

using helix::temperature_rules::deci_to_degrees;
using helix::ui::observe;
using helix::ui::temperature::format_target_or_off;
using helix::ui::temperature::format_temperature_pair;

// The shared MacroParamOverlay and the tier-3 gcode fallbacks now live in
// filament_op_router.h so AmsOperationSidebar and FilamentRunoutHandler reach
// the same instance and the same sequences.
using helix::ui::filament_load_fallback_gcode;
using helix::ui::filament_purge_fallback_gcode;
using helix::ui::filament_unload_fallback_gcode;

/// The four fixed preset buttons, by slot.
static constexpr const char* kPresetButtonNames[] = {"preset_pla", "preset_petg", "preset_abs",
                                                     "preset_tpu"};
static_assert(std::size(kPresetButtonNames) == kPresetCount);

/// Measure one preset button, @p button, against its own slot's subjects: the
/// mark's place and the temperature line that fits (helix::ui::fit_preset_button).
static void preset_fit(lv_obj_t* button) {
    if (!button) {
        return;
    }
    const char* button_name = lv_obj_get_name(button);
    if (!button_name) {
        return;
    }
    lv_subject_t* has_macro = nullptr;
    lv_subject_t* beside_subject = nullptr;
    for (int slot = 0; slot < kPresetCount; ++slot) {
        if (std::strcmp(button_name, kPresetButtonNames[slot]) == 0) {
            has_macro = helix::presets::has_macro_subject(slot);
            beside_subject = helix::presets::mark_beside_name_subject(slot);
        }
    }
    if (std::strcmp(button_name, "preset_spool") == 0) {
        has_macro = lv_xml_get_subject(nullptr, "filament_spool_preset_has_macro");
        beside_subject = lv_xml_get_subject(nullptr, "filament_spool_preset_mark_beside_name");
    }
    helix::ui::fit_preset_button(button, has_macro, beside_subject);
}

/// A preset button, or its name, its mark or a temperature line in it, resized.
static void preset_fit_temps(lv_event_t* e) {
    auto* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    preset_fit(helix::ui::preset_button_of(target));
}

/// A hold on preset @p slot opens its material picker. The hold is still the active
/// press, so it ends here: its release would otherwise be a tap on the preset, or
/// land on whatever the picker put under the finger.
static void preset_hold(lv_event_t* e, int slot) {
    if (get_global_filament_panel().handle_preset_longpress(slot)) {
        helix::ui::end_press(e);
    }
}

/// A hold on length button @p index opens the keypad for its length; the hold
/// ends its press so the release is not also a tap on the button.
static void length_hold(lv_event_t* e, int index) {
    if (get_global_filament_panel().handle_extrude_length_longpress(index)) {
        helix::ui::end_press(e);
    }
}

// CONSTRUCTOR

FilamentPanel::FilamentPanel(PrinterState& printer_state, IMoonrakerAPI* api)
    : PanelBase(printer_state, api) {
    format_temperature_pair(nozzle_current_, nozzle_target_, temp_display_buf_,
                            sizeof(temp_display_buf_));
    std::snprintf(status_buf_, sizeof(status_buf_), "%s", lv_tr("Select material to begin"));
    std::snprintf(warning_temps_buf_, sizeof(warning_temps_buf_), lv_tr("Current: %s | Target: %s"),
                  helix::units::format_display_temp(nozzle_current_).c_str(),
                  helix::units::format_display_temp(nozzle_target_).c_str());
    update_safety_warning_text();
    format_target_or_off(0, material_nozzle_buf_, sizeof(material_nozzle_buf_));
    format_target_or_off(0, material_bed_buf_, sizeof(material_bed_buf_));

    register_xml_callbacks({
        {"filament_manage_slots_cb",
         [](lv_event_t*) {
             spdlog::debug("[FilamentPanel] Opening AMS panel overlay");
             navigate_to_ams_panel();
         }},
        {"on_filament_load",
         [](lv_event_t*) {
             get_global_filament_panel().run_for_host(StandardMacroSlot::LoadFilament, nullptr, {});
         }},
        {"on_filament_unload",
         [](lv_event_t*) {
             get_global_filament_panel().run_for_host(StandardMacroSlot::UnloadFilament, nullptr,
                                                      {});
         }},
        {"on_filament_extrude",
         [](lv_event_t*) { get_global_filament_panel().handle_extrude_button(); }},
        {"on_filament_purge",
         [](lv_event_t*) {
             get_global_filament_panel().run_for_host(StandardMacroSlot::Purge, nullptr, {});
         }},
        {"on_filament_clean_nozzle",
         [](lv_event_t*) { get_global_filament_panel().handle_clean_nozzle_button(); }},
        {"on_filament_retract",
         [](lv_event_t*) { get_global_filament_panel().handle_retract_button(); }},
        // Material preset buttons
        {"on_filament_preset_pla",
         [](lv_event_t*) { get_global_filament_panel().handle_preset_button(0); }},
        {"on_filament_preset_petg",
         [](lv_event_t*) { get_global_filament_panel().handle_preset_button(1); }},
        {"on_filament_preset_abs",
         [](lv_event_t*) { get_global_filament_panel().handle_preset_button(2); }},
        {"on_filament_preset_tpu",
         [](lv_event_t*) { get_global_filament_panel().handle_preset_button(3); }},
        {"on_filament_preset_spool",
         [](lv_event_t*) { get_global_filament_panel().handle_spool_preset_button(); }},
        // Material preset long-press (opens material picker)
        {"filament_preset_fit_temps", [](lv_event_t* e) { preset_fit_temps(e); }},
        {"on_filament_preset_pla_hold", [](lv_event_t* e) { preset_hold(e, 0); }},
        {"on_filament_preset_petg_hold", [](lv_event_t* e) { preset_hold(e, 1); }},
        {"on_filament_preset_abs_hold", [](lv_event_t* e) { preset_hold(e, 2); }},
        {"on_filament_preset_tpu_hold", [](lv_event_t* e) { preset_hold(e, 3); }},
        // Extrude length buttons
        {"on_filament_extrude_length_0",
         [](lv_event_t*) { get_global_filament_panel().handle_extrude_length_select(0); }},
        {"on_filament_extrude_length_1",
         [](lv_event_t*) { get_global_filament_panel().handle_extrude_length_select(1); }},
        {"on_filament_extrude_length_2",
         [](lv_event_t*) { get_global_filament_panel().handle_extrude_length_select(2); }},
        {"on_filament_extrude_length_0_hold", [](lv_event_t* e) { length_hold(e, 0); }},
        {"on_filament_extrude_length_1_hold", [](lv_event_t* e) { length_hold(e, 1); }},
        {"on_filament_extrude_length_2_hold", [](lv_event_t* e) { length_hold(e, 2); }},
        {"on_filament_extrude_speed_changed",
         [](lv_event_t* e) {
             auto* dd = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             helix::SettingsManager::instance().set_extrude_speed_preset(
                 lv_dropdown_get_selected(dd));
         }},
        // Cooldown button
        {"on_filament_cooldown",
         [](lv_event_t*) { get_global_filament_panel().handle_cooldown(); }},
        {"on_filament_target_tool_action",
         [](lv_event_t*) { get_global_filament_panel().handle_target_tool_action(); }},
        // External spool edit
        {"on_external_spool_edit",
         [](lv_event_t*) { get_global_filament_panel().show_external_spool_edit_modal(); }},
        // Strip graph button (portrait, when the graph card is a spacer)
        {"filament_temp_graph_cb",
         [](lv_event_t*) { get_global_filament_panel().open_temp_graph_overlay(); }},
    });

    // Subscribe to PrinterState temperatures using bundle pattern. Each handler caches its value
    // inline and defers the UI update, which must not land in the render phase [L029].
    // The bundle carries the bed. The nozzle follows the panel's target tool
    // through repoint_nozzle_observers(), so its half here is inert.
    temp_observers_.setup_sync(
        this, printer_state_, [](FilamentPanel*, int) {}, [](FilamentPanel*, int) {},
        [](FilamentPanel* self, int raw) {
            self->bed_current_ = deci_to_degrees(raw);
            self->defer_temps_update();
        },
        [](FilamentPanel* self, int raw) {
            self->bed_target_ = deci_to_degrees(raw);
            self->defer_temps_update();
        },
        helix::ui::Dispatch::Immediate);

    // Subscribe to chamber temperature (optional - only if printer has chamber)
    // Note: We check are_subjects_initialized() because observers may fire immediately
    // upon registration, but subjects aren't initialized until init_subjects() is called.
    chamber_temp_observer_ = observe<int>(
        printer_state_.temperature_state().get_chamber_temp_subject(), this,
        [](FilamentPanel* self, int raw) {
            self->chamber_current_ = deci_to_degrees(raw);
            if (self->are_subjects_initialized()) {
                self->update_status();
            }
        },
        printer_state_.get_subjects_lifetime());
    chamber_target_observer_ = observe<int>(
        printer_state_.temperature_state().get_chamber_target_subject(), this,
        [](FilamentPanel* self, int raw) {
            self->chamber_target_ = raw; // Store decidegrees (matches PrinterState format)
        },
        printer_state_.get_subjects_lifetime());

    // Subscribe to active tool changes for dynamic nozzle label + dropdown sync.
    // TemperatureService binds the mini graph to one extruder, so rebind it
    // when the active tool changes, or the graph plots an idle extruder while
    // the active one heats (#9).
    active_tool_observer_ = observe<int>(
        helix::ToolState::instance().get_active_tool_subject(), this,
        [](FilamentPanel* self, int /*tool_idx*/) {
            // Pick up / Park follows the carriage as well as the target.
            self->sync_target_tool_ui();
            if (self->temp_control_panel_) {
                const auto* tool = helix::ToolState::instance().active_tool();
                if (tool && tool->extruder_name) {
                    self->temp_control_panel_->switch_active_extruder(*tool->extruder_name);
                }
            }
        },
        helix::ToolState::instance().get_subjects_lifetime());
    // A pickup's waiting step never outlives Klipper leaving READY.
    klippy_observer_ = observe<int>(
        printer_state_.network_state().get_klippy_state_subject(), this,
        [](FilamentPanel* self, int state) {
            if (state != static_cast<int>(helix::KlippyState::READY)) {
                self->drop_pending_pickup("Klipper not ready");
            }
        },
        printer_state_.get_subjects_lifetime());
    // The panel aims at the shared target tool, wherever it was picked, and
    // reads its nozzle through the target's own mirror.
    auto& target = helix::ui::TargetTool::instance();
    target.attach(printer_state_);
    target_tool_observer_ = observe<int>(
        target.subject(), this, [](FilamentPanel* self, int) { self->sync_target_tool_ui(); },
        target.get_subjects_lifetime());
    if (lv_subject_t* temp = lv_xml_get_subject(nullptr, "target_nozzle_temp")) {
        target_nozzle_temp_observer_ = observe<int>(
            temp, this,
            [](FilamentPanel* self, int raw) {
                self->nozzle_current_ = deci_to_degrees(raw);
                self->defer_temps_update();
            },
            target.get_subjects_lifetime());
    }
    if (lv_subject_t* tgt = lv_xml_get_subject(nullptr, "target_nozzle_target")) {
        target_nozzle_target_observer_ = observe<int>(
            tgt, this,
            [](FilamentPanel* self, int raw) {
                self->nozzle_target_ = deci_to_degrees(raw);
                self->defer_temps_update();
            },
            target.get_subjects_lifetime());
    }

    // The status line and warnings are formatted here with lv_tr(); a new
    // language formats them again.
    language_observer_ = helix::ui::observe_language_change(this, [](FilamentPanel* self) {
        self->last_status_branch_ = StatusBranch::None;
        self->update_status();
        self->update_warning_text();
        self->update_safety_warning_text();
    });

    // Every temperature string here is formatted from cached Celsius values;
    // a °C/°F switch formats them again without touching the heater subjects.
    temp_unit_observer_ = helix::ui::observe_temp_unit_change(this, [](FilamentPanel* self) {
        self->update_temp_display();
        self->update_material_temp_display();
        self->publish_spool_preset_temps();
        self->last_status_branch_ = StatusBranch::None;
        self->update_status();
        self->update_warning_text();
        self->update_safety_warning_text();
    });

    // Re-evaluate Load/Unload/Purge gating whenever live AMS load state changes:
    // the aggregate filament_loaded flag, the active-slot index, and a slot's
    // presence or material, which a spool pushed in or pulled out changes alone.
    // All are static AmsState subjects — no SubjectLifetime token needed.
    ams_loaded_observer_ = observe<int>(
        AmsState::instance().get_filament_loaded_subject(), this,
        [](FilamentPanel* self, int) { self->update_filament_op_buttons(); },
        AmsState::instance().get_subjects_lifetime());
    ams_current_slot_observer_ = observe<int>(
        AmsState::instance().get_current_slot_subject(), this,
        [](FilamentPanel* self, int) { self->update_filament_op_buttons(); },
        AmsState::instance().get_subjects_lifetime());
    ams_slots_observer_ = observe<int>(
        AmsState::instance().get_slots_version_subject(), this,
        [](FilamentPanel* self, int) { self->update_filament_op_buttons(); },
        AmsState::instance().get_subjects_lifetime());

    // The same gating depends on print state: a runout pause arrives while the
    // panel is already open, so without this the buttons keep the pre-pause
    // enablement until some unrelated AMS signal happens to fire.
    //
    // print_lifecycle, not print_active and no longer print_state_enum. It has to
    // distinguish PRINTING -> PAUSED (a pause UNGATES the buttons on every backend
    // but AD5X, and print_active is 1 across both so it never fires there) AND see
    // Idle -> Preparing, which the raw enum does not move on at all — the gate now
    // refuses during a host-side pre-print block. The lifetime token is mandatory —
    // PrinterState is a separate singleton whose subjects tests tear down while
    // this guard is alive (#705).
    print_active_observer_ = observe<int>(
        printer_state_.print_state().get_print_lifecycle_subject(), this,
        [](FilamentPanel* self, int) { self->update_filament_op_buttons(); },
        printer_state_.print_state().get_static_subjects_lifetime());

    // Machine Limits edits the same setting while this panel lives.
    extrude_speed_observer_ = observe<int>(
        helix::SettingsManager::instance().subject_extrude_speed(), this,
        [](FilamentPanel* self, int) { self->sync_extrude_speed_dropdown(); },
        helix::SettingsManager::instance().get_subjects_lifetime());
}

FilamentPanel::~FilamentPanel() {
    // The column can outlive this panel; its layout hook must not.
    if (lv_obj_t* column = portrait_column_wired_.get()) {
        lv_obj_remove_event_cb_with_user_data(column, on_portrait_column_layout, this);
    }
    // Also cancels op_revert_timer_ — see deinit_subjects(), which does it first
    // so the timer can't write the subjects it targets after they are gone.
    deinit_subjects();

    // Clean up warning dialogs if open (prevents memory leak and use-after-free)
    if (lv_is_initialized()) {
        if (load_warning_dialog_) {
            helix::ui::modal_hide(load_warning_dialog_);
            load_warning_dialog_ = nullptr;
        }
        if (unload_warning_dialog_) {
            helix::ui::modal_hide(unload_warning_dialog_);
            unload_warning_dialog_ = nullptr;
        }
    }
}

// PANELBASE IMPLEMENTATION

void FilamentPanel::init_subjects() {
    init_subjects_guarded([this]() {
        side_band_.init_subjects();
        UI_MANAGED_SUBJECT_STRING(temp_display_subject_, temp_display_buf_, temp_display_buf_,
                                  "filament_temp_display", subjects_);
        UI_MANAGED_SUBJECT_STRING(status_subject_, status_buf_, status_buf_, "filament_status",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(material_selected_subject_, -1, "filament_material_selected",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(extrusion_allowed_subject_, 0, "filament_extrusion_allowed",
                               subjects_); // false (cold at start)
        UI_MANAGED_SUBJECT_INT(safety_warning_visible_subject_, 1,
                               "filament_safety_warning_visible",
                               subjects_); // true (cold at start)
        UI_MANAGED_SUBJECT_STRING(warning_temps_subject_, warning_temps_buf_, warning_temps_buf_,
                                  "filament_warning_temps", subjects_);
        UI_MANAGED_SUBJECT_STRING(manual_heat_text_subject_, manual_heat_text_buf_,
                                  manual_heat_text_buf_, "filament_manual_heat_text", subjects_);
        UI_MANAGED_SUBJECT_INT(change_needs_heat_subject_, 1, "filament_change_needs_heat",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(safety_warning_text_subject_, safety_warning_text_buf_,
                                  safety_warning_text_buf_, "filament_safety_warning_text",
                                  subjects_);

        // Material temperature display subjects (for right side preset displays)
        UI_MANAGED_SUBJECT_STRING(material_nozzle_temp_subject_, material_nozzle_buf_,
                                  material_nozzle_buf_, "filament_material_nozzle_temp", subjects_);
        UI_MANAGED_SUBJECT_STRING(material_bed_temp_subject_, material_bed_buf_, material_bed_buf_,
                                  "filament_material_bed_temp", subjects_);

        // Which of Pick up / Park the Operations header shows: a TargetToolAction.
        UI_MANAGED_SUBJECT_INT(target_tool_action_subject_, 0, "filament_target_tool_action",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(clean_nozzle_shown_subject_, 0, "filament_clean_nozzle_shown",
                               subjects_);

        // Operation in progress subject (for disabling buttons during filament ops)
        operation_guard_.init_subject("filament_operation_in_progress", subjects_);

        // LIVE load-state gating subjects. Default: Load enabled, Unload
        // disabled (cold start = nothing loaded). Recomputed by
        // update_filament_op_buttons() from the selected tool's live load state.
        UI_MANAGED_SUBJECT_INT(load_disabled_subject_, 0, "filament_load_disabled", subjects_);
        UI_MANAGED_SUBJECT_INT(unload_disabled_subject_, 1, "filament_unload_disabled", subjects_);

        // Cooldown button visibility (1 when nozzle or bed target > 0)
        UI_MANAGED_SUBJECT_INT(nozzle_heating_subject_, 0, "filament_nozzle_heating", subjects_);

        // Portrait graph spacer state; 1 = the graph card draws nothing and the
        // strip button replaces it. The XML bindings consume this.
        UI_MANAGED_SUBJECT_INT(graph_spacer_subject_, 0, "filament_graph_spacer", subjects_);
        UI_MANAGED_SUBJECT_INT(on_page_subject_, 0, "filament_on_page", subjects_);

        // Extrude length button active states (boolean: 0=inactive, 1=active)
        // Using separate subjects because bind_style doesn't work well with multiple ref_values
        UI_MANAGED_SUBJECT_INT(extrude_length_index_subject_, extrude_length_index_,
                               "filament_extrude_length_index", subjects_);

        // Per-op button feedback state (0=idle, 1=busy spinner, 2=done check).
        // Bound to each op button's bind_op_state in filament_panel.xml.
        UI_MANAGED_SUBJECT_INT(op_load_state_subject_, 0, "filament_op_load_state", subjects_);
        UI_MANAGED_SUBJECT_INT(op_unload_state_subject_, 0, "filament_op_unload_state", subjects_);
        UI_MANAGED_SUBJECT_INT(op_purge_state_subject_, 0, "filament_op_purge_state", subjects_);
        UI_MANAGED_SUBJECT_INT(op_extrude_state_subject_, 0, "filament_op_extrude_state",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(op_retract_state_subject_, 0, "filament_op_retract_state",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(manual_motion_subject_, 0, helix::kFilamentMotionSubjectName,
                               subjects_);

        // Spool card mode and the external spool row's text
        UI_MANAGED_SUBJECT_INT(external_spool_mode_subject_, 0, "filament_external_spool_mode",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(external_spool_assigned_subject_, 0,
                               "filament_external_spool_assigned", subjects_);
        UI_MANAGED_SUBJECT_STRING(external_spool_material_subject_, external_spool_material_buf_,
                                  "", "filament_external_spool_material", subjects_);
        UI_MANAGED_SUBJECT_STRING(external_spool_detail_subject_, external_spool_detail_buf_, "",
                                  "filament_external_spool_detail", subjects_);

        // Spool preset button
        UI_MANAGED_SUBJECT_INT(spool_preset_shown_subject_, 0, "filament_spool_preset_shown",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(spool_preset_name_subject_, spool_preset_name_buf_, "",
                                  "filament_spool_preset_name", subjects_);
        UI_MANAGED_SUBJECT_STRING(spool_preset_temps_subject_, spool_preset_temps_buf_, "",
                                  "filament_spool_preset_temps", subjects_);
        UI_MANAGED_SUBJECT_STRING(spool_preset_nozzle_temp_subject_, spool_preset_nozzle_temp_buf_,
                                  "", "filament_spool_preset_nozzle_temp", subjects_);
        UI_MANAGED_SUBJECT_INT(spool_preset_has_macro_subject_, 0,
                               "filament_spool_preset_has_macro", subjects_);
        UI_MANAGED_SUBJECT_INT(spool_preset_mark_beside_name_subject_, 1,
                               "filament_spool_preset_mark_beside_name", subjects_);

        // Card title subject (dynamic: "Multi-Filament" or "External Spool")
        std::strncpy(card_title_buf_, lv_tr("Multi-Filament"), sizeof(card_title_buf_) - 1);
        UI_MANAGED_SUBJECT_STRING(card_title_subject_, card_title_buf_, card_title_buf_,
                                  "filament_card_title", subjects_);

        spdlog::debug("[{}] temp={}/{}°C, material={}", get_name(), nozzle_current_, nozzle_target_,
                      selected_material_);
    });
}

void FilamentPanel::deinit_subjects() {
    // Cancel the op-state timer before the subjects it writes go away. The
    // operation guard owns a timer of its own whose handler writes the same
    // subjects, so it has to stop here too — deinit_subjects() runs from
    // StaticPanelRegistry::destroy_all(), well before lv_deinit().
    cancel_op_revert_timer();
    motion_timer_.reset();
    motion_rpc_pending_ = false;
    operation_guard_.end();
    backend_op_active_ = false;
    op_in_flight_.reset();
    op_showing_busy_.reset();

    external_spool_observer_.reset();
    orientation_observer_.reset();
    breakpoint_observer_.reset();
    speed_dropdown_rewire_observer_.reset();
    for (auto& preset : preset_fit_observers_) {
        for (ObserverGuard& guard : preset) {
            guard.reset();
        }
    }
    for (ObserverGuard& guard : spool_fit_observers_) {
        guard.reset();
    }
    ams_loaded_observer_.reset();
    ams_current_slot_observer_.reset();
    ams_slots_observer_.reset();
    // Watches PrinterState's print_state_enum, a subject tests deinit between
    // cases — must be released alongside the AmsState guards above.
    print_active_observer_.reset();
    extrude_speed_observer_.reset();
    macros_version_observer_.reset(); // writes clean_nozzle_shown_subject_
    temp_observers_.clear();
    side_band_.deinit_subjects();
    deinit_subjects_base(subjects_);
}

void FilamentPanel::setup(lv_obj_t* panel, lv_obj_t* parent_screen) {
    // Call base class to store panel_ and parent_screen_
    PanelBase::setup(panel, parent_screen);

    if (!panel_) {
        spdlog::error("[{}] NULL panel", get_name());
        return;
    }

    // Filament macros now resolved via StandardMacros singleton (auto-detected or user-configured)
    spdlog::debug("[{}] Setting up (events handled declaratively via XML)", get_name());

    // A fresh tree arrives with unknown addresses; drop the rebind guards so
    // bind_widgets() recreates the canvas and the chart even if the allocator
    // hands a new widget a freed one's address.
    external_spool_container_wired_ = nullptr;
    temp_graph_container_wired_ = nullptr;
    portrait_column_wired_ = nullptr;

    // Klipper restarts and config changes re-run discovery, which re-resolves
    // the CleanNozzle slot.
    macros_version_observer_ = observe<int>(
        StandardMacros::instance().get_macros_version_subject(), this,
        [](FilamentPanel* self, int) { self->sync_clean_nozzle_shown(); },
        StandardMacros::instance().get_subjects_lifetime());

    // A new tool list can change how many heads there are.
    tools_version_observer_ = observe<int>(
        helix::ToolState::instance().get_tools_version_subject(), this,
        [](FilamentPanel* self, int) {
            self->sync_target_tool_ui();
            self->update_multi_filament_card_visibility();
        },
        helix::ToolState::instance().get_subjects_lifetime());

    // Subscribe to AMS type to update card row visibility. Graph vs spool
    // sizing is owned by apply_left_column_sizing() (called from
    // update_multi_filament_card_visibility). At MICRO/TINY with no AMS the
    // spool card has almost no content, so the graph becomes the flex filler.
    ams_type_observer_ = observe<int>(
        AmsState::instance().get_ams_type_subject(), this,
        [](FilamentPanel* self, int /*ams_type*/) {
            self->update_multi_filament_card_visibility();
        },
        AmsState::instance().get_subjects_lifetime());

    // End the operation guard when the AMS action reaches a terminal state. IDLE
    // means the backend finished; ERROR means it gave up — AFC's stuck-action
    // backstop resolves to ERROR and nothing else, so accepting only IDLE left the
    // guard armed and the button spinning until the guard's timeout (#1183).
    ams_action_observer_ = observe<int>(
        AmsState::instance().get_ams_action_subject(), this,
        [](FilamentPanel* self, int action) {
            const bool idle = (action == static_cast<int>(AmsAction::IDLE));
            const bool failed = (action == static_cast<int>(AmsAction::ERROR));
            // AmsSystemInfo::is_busy() is exactly "action is neither IDLE nor
            // ERROR", so every edge of this subject changes the button gating —
            // including ops this panel did not start. Re-gate before the guard
            // bookkeeping below, which only cares about the terminal edges.
            self->update_filament_op_buttons();
            if (failed) {
                self->drop_pending_pickup("filament system error");
            }
            if ((!idle && !failed) || !self->operation_guard_.is_active()) {
                return;
            }
            spdlog::debug("[{}] AMS action reached {}, ending operation guard", self->get_name(),
                          idle ? "IDLE" : "ERROR");
            self->operation_guard_.end();
            // Complete on-button feedback for fire-and-forget AMS-backend ops.
            // Gated on backend_op_active_ so gcode/macro ops (which drive
            // op_succeeded from their own execute_gcode callback) are never
            // double-completed here.
            if (self->backend_op_active_ && self->op_in_flight_) {
                FilamentOp op = *self->op_in_flight_;
                self->backend_op_active_ = false;
                self->op_in_flight_.reset();
                if (failed) {
                    // Spinner off, no checkmark, no toast. The ERROR edge already
                    // owns a surface, but which one depends on the backend:
                    // AmsErrorBridge only presents when current_error() returns an
                    // event, which AD5X IFS and QIDI override and AFC does not.
                    // AFC's own error dialog is AmsPanel::show_loading_error_modal()
                    // (Retry/Close) off the same subject, plus the Resume/Unload/
                    // Recover modal GcodeErrorRouter builds when it classifies the
                    // `!!` line. A toast here would stack on whichever fired.
                    //
                    // The heater is deliberately left alone — ERROR can mean "we
                    // stopped waiting", not "the backend stopped", and cutting heat
                    // under a live AFC move would jam the toolhead (recovery from
                    // the dialog needs it hot anyway). This matches every other
                    // op_failed() path, none of which restore the heater.
                    self->op_failed(op);
                    return;
                }
                self->op_succeeded(op);
            }
        },
        AmsState::instance().get_subjects_lifetime());

    // Load persisted preset-material assignments (default PLA/PETG/ABS/TPU if unset)
    helix::MaterialSettingsManager::instance().init(); // idempotent

    // Populate preset button temperature + name labels from filament database
    helix::presets::refresh_subjects();

    // Bind to this tree — widget pointers, canvas, chart, imperative state —
    // and keep the binding alive across the orientation <if>'s in-place
    // rebuilds (SDL dev-window rotations; real hardware picks one orientation
    // at startup).
    bind_widgets();
    setup_orientation_rewire_observer();
    side_band_.bind(panel_);

    // AMS mini status widget is now created declaratively via XML <ams_mini_status/>

    spdlog::debug("[{}] Setup complete!", get_name());
}

void FilamentPanel::on_lent_to_page(bool on_page) {
    if (subjects_initialized_) {
        lv_subject_set_int(&on_page_subject_, on_page ? 1 : 0);
    }
}

void FilamentPanel::bind_widgets() {
    if (!panel_)
        return;

    // Action buttons (btn_load, btn_unload, btn_purge) - disabled state managed by XML bindings

    safety_warning_ = helix::ui::find_required(panel_, "safety_warning", get_name());

    // Find status icon for dynamic updates
    status_icon_ = lv_obj_find_by_name(panel_, "status_icon");

    // These are fresh widgets with no status on them, and this panel instance
    // outlives its widget tree (hot reload, panel rebuild, orientation flip).
    // Forget which arm update_status() last rendered so the constant-text arms
    // repaint instead of early-returning against the tree that is already gone.
    last_status_branch_ = StatusBranch::None;

    // Find temp graph for dynamic sizing when bottom card changes
    temp_graph_card_ = lv_obj_find_by_name(panel_, "temp_graph_card");
    // Fresh tree: the graph starts shown, so the spacer bookkeeping does too.
    portrait_graph_spacer_ = false;
    lv_subject_set_int(&graph_spacer_subject_, 0);
    btn_temp_graph_ = helix::ui::find_required(panel_, "btn_temp_graph", get_name());

    // Find spool card widgets (serves both Multi-Filament and External Spool modes)
    spool_card_ = helix::ui::find_required(panel_, "spool_card", get_name());
    extrude_speed_dropdown_ =
        helix::ui::find_required(panel_, "extrude_speed_dropdown", get_name());

    external_spool_container_ =
        helix::ui::find_required(panel_, "external_spool_container", get_name());

    // Setup external spool display (creates canvas, wires observer)
    setup_external_spool_display();

    // Setup spool preset button (show if active material doesn't match standard presets)
    update_spool_preset();

    sync_target_tool_ui();
    update_multi_filament_card_visibility();

    // Seed Load/Unload/Purge gating from current live load state.
    update_filament_op_buttons();

    update_preset_buttons_visual();
    update_temp_display();
    update_material_temp_display();
    update_status();
    update_status_icon_for_state();
    update_warning_text();
    update_safety_state();

    // Trigger initial extrude length selection (notifies bind_style observers)
    handle_extrude_length_select(extrude_length_index_);
    sync_extrude_speed_dropdown();
    observe_speed_dropdown_moves();
    observe_preset_data();

    setup_temp_graph();
    setup_portrait_graph_fit();
}

void FilamentPanel::setup_portrait_graph_fit() {
    lv_obj_t* column = lv_obj_find_by_name(panel_, "portrait_column");
    if (!column || column == portrait_column_wired_)
        return;
    portrait_column_wired_ = column;
    lv_obj_add_event_cb(column, on_portrait_column_layout, LV_EVENT_LAYOUT_CHANGED, this);
}

void FilamentPanel::on_portrait_column_layout(lv_event_t* e) {
    auto* self = static_cast<FilamentPanel*>(lv_event_get_user_data(e));
    self->fit_portrait_graph(static_cast<lv_obj_t*>(lv_event_get_current_target(e)));
}

void FilamentPanel::fit_portrait_graph(lv_obj_t* column) {
    if (!temp_graph_card_ || lv_obj_get_parent(temp_graph_card_) != column)
        return;

    const int32_t gap = lv_obj_get_style_pad_row(column, LV_PART_MAIN);
    int32_t used = 0;
    const uint32_t count = lv_obj_get_child_count(column);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* child = lv_obj_get_child(column, static_cast<int32_t>(i));
        if (child == temp_graph_card_ || lv_obj_is_hidden(child))
            continue;
        // Each visible sibling brings its own height plus one gap to the graph's side.
        used += lv_obj_get_height(child) + gap;
    }
    const int32_t remainder = lv_obj_get_content_height(column) - used;
    const bool fits = remainder >= kPortraitGraphMinHeight;
    // Toggle only on change: the spacer state touches nothing outside the
    // card, so applying it cannot re-fire this callback in a loop.
    if (fits != portrait_graph_spacer_)
        return;
    set_portrait_graph_spacer(!fits);
    spdlog::debug("[{}] Portrait graph {} (remainder {}px)", get_name(),
                  fits ? "shown" : "replaced by spacer", remainder);
}

void FilamentPanel::set_portrait_graph_spacer(bool spacer) {
    portrait_graph_spacer_ = spacer;
    // The card keeps its flex_grow slot either way — the XML bindings on the
    // card, its container and the strip button swap only what it draws and
    // accepts, so the column's other rows never move.
    lv_subject_set_int(&graph_spacer_subject_, spacer ? 1 : 0);
}

void FilamentPanel::setup_temp_graph() {
    // Setup combined temperature graph if TemperatureService is available.
    // Guarded on the container so an orientation flip rebinds once per tree,
    // never twice into the same one.
    lv_obj_t* graph_container = lv_obj_find_by_name(panel_, "temp_graph_container");
    if (!graph_container || graph_container == temp_graph_container_wired_)
        return;
    temp_graph_container_wired_ = graph_container;

    if (temp_control_panel_) {
        temp_control_panel_->setup_mini_combined_graph(graph_container);
        spdlog::debug("[{}] Temperature graph initialized", get_name());
    }
}

void FilamentPanel::open_temp_graph_overlay() {
    get_global_temp_graph_overlay().open(TempGraphOverlay::Mode::GraphOnly, parent_screen_);
}

void FilamentPanel::setup_orientation_rewire_observer() {
    lv_subject_t* portrait_subject = lv_xml_get_subject(nullptr, "ui_is_portrait");
    if (!portrait_subject) {
        spdlog::warn("[{}] ui_is_portrait subject not found; an orientation flip would leave "
                     "widget pointers on the condemned branch",
                     get_name());
        return;
    }

    // Dispatch::Immediate, deliberately not the usual deferred default:
    // filament_panel.xml's <if cond="ui_is_portrait eq 1"> is ALSO bound to
    // this subject and its rebuild (xml_frag_rebuild) runs synchronously
    // inside lv_subject_set_int(). LVGL notifies a subject's observers in
    // registration order, and the <if>'s observer was added when the panel's
    // XML tree was created — strictly before setup() registered this one — so
    // the rebuild always finishes before this callback re-finds the fresh
    // widgets. A deferred observer would run a tick later, after updates
    // queued against the panel had already dereferenced the condemned branch.
    // The immediate registration fire is harmless: bind_widgets() is
    // idempotent (creation steps compare their container), so re-running it
    // against the tree setup() just bound creates nothing twice.
    //
    // The flip builds the cards' own <if>s afresh, and their observers join
    // this subject's list during this same notification, behind this one: LVGL
    // calls them before the notification ends, and each rebuilds its branch
    // once more. So the panel binds again once the notification is over, and
    // registers the breakpoint observer again behind the new <if>s.
    orientation_observer_ = helix::ui::observe<int>(
        portrait_subject, this,
        [](FilamentPanel* self, int /*is_portrait*/) {
            self->bind_widgets();
            self->observe_breakpoint_rebuilds();
            self->object_lifetime_.defer("FilamentPanel::orientation_rebind",
                                         [self]() { self->bind_widgets(); });
        },
        subject_never_freed(), helix::ui::Dispatch::Immediate);
}

void FilamentPanel::observe_breakpoint_rebuilds() {
    // filament_material_group.xml and filament_operations_group.xml rebuild
    // the presets, the spool preset and Purge in <if>s on ui_breakpoint: the
    // new branch is built inside lv_subject_set_int(), and the old one is
    // detached then and freed on the next timer pass. The panel finds those
    // widgets live, but their checked state is applied here, so it binds
    // again once they are built. Same contract as the orientation observer:
    // Immediate, and registered after those <if>s, which an orientation flip
    // re-creates; so the orientation observer registers this one again after
    // each flip. Only a change rebinds, so the registration fire is a no-op.
    lv_subject_t* breakpoint = theme_manager_get_breakpoint_subject();
    if (!helix::subject_is_live(breakpoint)) {
        return;
    }
    breakpoint_observer_ = helix::ui::observe<int>(
        breakpoint, this,
        [bound = lv_subject_get_int(breakpoint)](FilamentPanel* self, int value) mutable {
            if (value == bound) {
                return;
            }
            bound = value;
            self->bind_widgets();
        },
        subject_never_freed(), helix::ui::Dispatch::Immediate);
}

void FilamentPanel::observe_speed_dropdown_moves() {
    // The extrude speed dropdown sits in the Operations heading or, where
    // landscape hides the heading for several heads, beside the lengths (in
    // the head strip on the narrowest screens): <if>s on target_tool_multi_head build
    // exactly one. A head-count change rebuilds them synchronously, and LVGL
    // notifies observers in registration order, so this one must register
    // after theirs: every orientation flip builds fresh ones, hence the re-registration from
    // bind_widgets() each time. The registration fire re-finds the dropdown,
    // which is harmless.
    lv_subject_t* multi_head_subject = lv_xml_get_subject(nullptr, "target_tool_multi_head");
    if (!multi_head_subject) {
        return;
    }
    speed_dropdown_rewire_observer_ = helix::ui::observe<int>(
        multi_head_subject, this,
        [](FilamentPanel* self, int /*multi_head*/) { self->bind_extrude_speed_dropdown(); },
        helix::ui::TargetTool::instance().get_subjects_lifetime(), helix::ui::Dispatch::Immediate);
}

void FilamentPanel::observe_preset_data() {
    // The subjects exist once the panel's own do. The registration fires at
    // once, which measures each preset before its first layout: harmless,
    // because the layout's own SIZE_CHANGED measures it again.
    if (!subjects_initialized_) {
        return;
    }
    const SubjectLifetime presets_live = helix::presets::get_subjects_lifetime();
    const SubjectLifetime own_live = subjects_.get_subjects_lifetime();
    constexpr auto now = helix::ui::Dispatch::Immediate;
    for (int slot = 0; slot < kPresetCount; ++slot) {
        const auto changed = [slot](FilamentPanel* self, auto) {
            preset_fit(self->preset_button(slot));
        };
        ObserverGuard* guards = preset_fit_observers_[slot];
        if (lv_subject_t* subject = helix::presets::has_macro_subject(slot)) {
            guards[0] = observe<int>(subject, this, changed, presets_live, now);
        }
        if (lv_subject_t* subject = helix::presets::name_subject(slot)) {
            guards[1] = observe<const char*>(subject, this, changed, presets_live, now);
        }
        if (lv_subject_t* subject = helix::presets::temps_subject(slot)) {
            guards[2] = observe<const char*>(subject, this, changed, presets_live, now);
        }
        if (lv_subject_t* subject = helix::presets::nozzle_temp_subject(slot)) {
            guards[3] = observe<const char*>(subject, this, changed, presets_live, now);
        }
    }
    const auto spool_changed = [](FilamentPanel* self, auto) {
        preset_fit(self->spool_preset_button());
    };
    spool_fit_observers_[0] =
        observe<int>(&spool_preset_has_macro_subject_, this, spool_changed, own_live, now);
    spool_fit_observers_[1] =
        observe<const char*>(&spool_preset_name_subject_, this, spool_changed, own_live, now);
    spool_fit_observers_[2] =
        observe<const char*>(&spool_preset_temps_subject_, this, spool_changed, own_live, now);
    spool_fit_observers_[3] = observe<const char*>(&spool_preset_nozzle_temp_subject_, this,
                                                   spool_changed, own_live, now);
}

void FilamentPanel::bind_extrude_speed_dropdown() {
    if (!panel_) {
        return;
    }
    extrude_speed_dropdown_ =
        helix::ui::find_required(panel_, "extrude_speed_dropdown", get_name());
    sync_extrude_speed_dropdown();
}

// PRIVATE HELPERS

void FilamentPanel::update_temp_display() {
    char tmp[sizeof(temp_display_buf_)];
    format_temperature_pair(nozzle_current_, nozzle_target_, tmp, sizeof(tmp));
    lv_subject_set_string(&temp_display_subject_, tmp);
}

void FilamentPanel::update_status_icon(const char* icon_name, const char* variant) {
    if (!status_icon_)
        return;

    helix::ui::icon::set_source(status_icon_, icon_name);
    helix::ui::icon::set_variant(status_icon_, variant);
}

void FilamentPanel::update_status() {
    const char* status_msg;

    // First check if nozzle is ready for extrusion (highest priority for filament operations)
    if (helix::ui::temperature::is_extrusion_safe(nozzle_current_, min_extrude_temp_)) {
        // Constant text: once rendered, re-rendering it cannot change anything
        // on screen, and this runs on every chamber temperature tick. See
        // StatusBranch. A printer whose min_extrude_temp is set low enough to
        // allow cold extrusion sits in this arm permanently, so without the
        // early-out it is the steady state, not a transient.
        if (last_status_branch_ == StatusBranch::Ready) {
            return;
        }
        last_status_branch_ = StatusBranch::Ready;
        // Hot enough for any extruder move — load, unload and purge all sit on
        // this panel, so the wording names the state rather than one of them.
        status_msg = lv_tr("Ready for filament operations");
        update_status_icon("check", "success");
    } else if (nozzle_target_ >= min_extrude_temp_) {
        // Nozzle heating in progress — show current AND target so the user can
        // see ramp progress: a target alone reads as a static "Heating to
        // 230°C..." for minutes with no sign of life from the firmware (#8).
        char tmp[sizeof(status_buf_)];
        std::snprintf(tmp, sizeof(tmp), lv_tr("Heating: %d / %s"),
                      helix::units::to_display_temp_whole(nozzle_current_),
                      helix::units::format_display_temp(nozzle_target_).c_str());
        lv_subject_set_string(&status_subject_, tmp);
        last_status_branch_ = StatusBranch::NozzleHeating;
        update_status_icon("flash", "warning");
        return; // Already updated, exit early
    } else if (chamber_target_ > 0 && chamber_current_ < deci_to_degrees(chamber_target_) - 5) {
        // Chamber is heating (show only if nozzle is cold)
        char tmp[sizeof(status_buf_)];
        std::snprintf(tmp, sizeof(tmp), lv_tr("Chamber heating to %s..."),
                      helix::units::format_display_temp(deci_to_degrees(chamber_target_)).c_str());
        lv_subject_set_string(&status_subject_, tmp);
        last_status_branch_ = StatusBranch::ChamberHeating;
        update_status_icon("fire", "warning");
        return;
    } else if (chamber_target_ > 0 && chamber_current_ >= deci_to_degrees(chamber_target_) - 5 &&
               chamber_current_ <= deci_to_degrees(chamber_target_) + 2) {
        // Chamber at target (show only if nozzle is cold)
        char tmp[sizeof(status_buf_)];
        std::snprintf(tmp, sizeof(tmp), lv_tr("Chamber at %s"),
                      helix::units::format_display_temp(deci_to_degrees(chamber_target_)).c_str());
        lv_subject_set_string(&status_subject_, tmp);
        last_status_branch_ = StatusBranch::ChamberAtTarget;
        update_status_icon("check", "success");
        return;
    } else {
        // Cold - needs material selection. Constant text, same early-out as the
        // Ready arm above: this is the steady state of an idle printer.
        if (last_status_branch_ == StatusBranch::Cold) {
            return;
        }
        last_status_branch_ = StatusBranch::Cold;
        status_msg = lv_tr("Select material to begin");
        update_status_icon("cooldown", "secondary");
    }

    lv_subject_set_string(&status_subject_, status_msg);
}

void FilamentPanel::update_warning_text() {
    char tmp[sizeof(warning_temps_buf_)];
    std::snprintf(tmp, sizeof(tmp), lv_tr("Current: %s | Target: %s"),
                  helix::units::format_display_temp(nozzle_current_).c_str(),
                  helix::units::format_display_temp(nozzle_target_).c_str());
    lv_subject_set_string(&warning_temps_subject_, tmp);
}

void FilamentPanel::update_safety_warning_text() {
    std::snprintf(safety_warning_text_buf_, sizeof(safety_warning_text_buf_),
                  lv_tr("Heat to at least %s for filament operations"),
                  helix::units::format_display_temp(min_extrude_temp_).c_str());
    char manual[sizeof(manual_heat_text_buf_)] = {};
    std::snprintf(manual, sizeof(manual), lv_tr("Heat to %s to purge or extrude"),
                  helix::units::format_display_temp(min_extrude_temp_).c_str());
    if (subjects_initialized_) {
        lv_subject_set_string(&safety_warning_text_subject_, safety_warning_text_buf_);
        lv_subject_set_string(&manual_heat_text_subject_, manual);
    } else {
        std::memcpy(manual_heat_text_buf_, manual, sizeof(manual));
    }
}

void FilamentPanel::update_safety_state() {
    // Route through is_extrusion_allowed() so the cold-extrude override (#978)
    // both enables the buttons and hides the "heat first" warning.
    bool allowed = is_extrusion_allowed();

    // Hide the safety warning (and enable buttons) when the slot the op acts on
    // names a material, since the handlers preheat for it.
    bool has_known_spool = has_known_op_material();
    bool show_warning = !allowed && !has_known_spool;

    lv_subject_set_int(&extrusion_allowed_subject_, allowed ? 1 : 0);
    lv_subject_set_int(&safety_warning_visible_subject_, show_warning ? 1 : 0);
    lv_subject_set_int(&change_needs_heat_subject_,
                       show_warning && !filament_change_heats_itself() ? 1 : 0);

    spdlog::trace("[{}] Safety state updated: allowed={}, known_spool={} (temp={}°C)", get_name(),
                  allowed, has_known_spool, nozzle_current_);
}

lv_obj_t* FilamentPanel::preset_button(int slot) const {
    if (!panel_ || slot < 0 || slot >= kPresetCount) {
        return nullptr;
    }
    return lv_obj_find_by_name(panel_, kPresetButtonNames[slot]);
}

lv_obj_t* FilamentPanel::spool_preset_button() const {
    return panel_ ? lv_obj_find_by_name(panel_, "preset_spool") : nullptr;
}

void FilamentPanel::update_preset_buttons_visual() {
    for (int i = 0; i < kPresetCount; i++) {
        lv_obj_t* button = preset_button(i);
        if (!button)
            continue;

        if (i == selected_material_) {
            lv_obj_add_state(button, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(button, LV_STATE_CHECKED);
        }
    }
    // A standard preset chosen deselects the spool preset.
    if (selected_material_ >= 0) {
        spool_preset_chosen_.clear();
    }
    apply_spool_preset_checked();
}

void FilamentPanel::apply_spool_preset_checked() {
    lv_obj_t* spool = spool_preset_button();
    if (!spool) {
        return;
    }
    const bool chosen = !spool_preset_chosen_.empty() && cached_active_material_.has_value() &&
                        cached_active_material_->material_name == spool_preset_chosen_;
    if (chosen) {
        lv_obj_add_state(spool, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(spool, LV_STATE_CHECKED);
    }
}

void FilamentPanel::check_and_auto_select_preset() {
    // Check if both nozzle and bed targets match any preset, by the temps the
    // preset sends: a branded slot's are its product's, so its CHECKED highlight
    // survives the live temperature observer round-tripping the target.
    int matching_preset = -1;
    for (int i = 0; i < kPresetCount; i++) {
        const auto temps = helix::presets::slot_temps(i);
        if (temps && nozzle_target_ == temps->nozzle && bed_target_ == temps->bed) {
            matching_preset = i;
            break;
        }
    }

    // Only update if selection changed
    if (matching_preset != selected_material_) {
        selected_material_ = matching_preset;
        lv_subject_set_int(&material_selected_subject_, selected_material_);
        update_preset_buttons_visual();

        if (matching_preset >= 0) {
            spdlog::debug("[{}] Auto-selected preset: {} (nozzle={}°C, bed={}°C)", get_name(),
                          helix::presets::name(matching_preset), nozzle_target_, bed_target_);
        } else {
            spdlog::debug("[{}] No matching preset for nozzle={}°C, bed={}°C", get_name(),
                          nozzle_target_, bed_target_);
        }
    }
}

int FilamentPanel::target_tool() const {
    return helix::ui::TargetTool::instance().tool();
}

std::string FilamentPanel::target_extruder_name() const {
    return helix::ui::TargetTool::instance().extruder_name();
}

void FilamentPanel::sync_target_tool_ui() {
    // The mini graph charts the tool the card shows; the mounted tool keeps
    // the service's own active-extruder binding.
    if (temp_control_panel_) {
        temp_control_panel_->set_mini_graph_extruder(target_is_mounted() ? std::string()
                                                                         : target_extruder_name());
    }
    update_target_tool_action();
    update_filament_op_buttons();
    // More heads than the strip holds drag sideways; the aimed one stays in view.
    const std::string tab =
        fmt::format("tool_target_cell_{}", helix::ui::TargetTool::instance().head());
    if (lv_obj_t* cell = panel_ ? lv_obj_find_by_name(panel_, tab.c_str()) : nullptr) {
        lv_obj_scroll_to_view(cell, LV_ANIM_OFF);
    }
}

bool FilamentPanel::target_is_mounted() const {
    return helix::ui::TargetTool::instance().mounted();
}

bool FilamentPanel::target_needs_pickup() const {
    return helix::ToolState::instance().has_multiple_toolheads() && !target_is_mounted();
}

bool FilamentPanel::op_needs_pickup(const helix::ui::FilamentOpPlan& plan) const {
    return target_needs_pickup() && helix::ui::plan_runs_on_mounted_head(plan);
}

bool FilamentPanel::withdraw_pickup_step() {
    if (tool_arrival_.armed()) {
        tool_arrival_.cancel();
        return true;
    }
    // The change is still being sent: when it is accepted, nothing follows it.
    return std::exchange(pickup_step_pending_, false);
}

void FilamentPanel::drop_pending_pickup(const char* why) {
    if (!withdraw_pickup_step()) {
        return;
    }
    spdlog::info("[{}] Pending pick-up step dropped: {}", get_name(), why);
    NOTIFY_WARNING(lv_tr("Pick-up step cancelled; nothing was sent"));
}

void FilamentPanel::on_activate() {
    PanelBase::on_activate();
    side_band_.on_host_activate();
    if (subjects_initialized_) {
        // A material's macro may have been set or cleared on another screen:
        // the mark follows it back here.
        helix::presets::refresh_subjects();
        publish_spool_preset_has_macro();
    }
}

void FilamentPanel::on_deactivating(DeactivateReason reason) {
    side_band_.on_host_deactivate(reason);
    // A step waiting on a pickup must not run on a screen the user has left, nor
    // behind a panel that covers this one, a printer fault above all. A blanked
    // screen alone keeps it.
    if (reason != DeactivateReason::Suspended || helix::nav::main_panel_covered()) {
        drop_pending_pickup("panel left or covered");
    }
    PanelBase::on_deactivating(reason);
}

void FilamentPanel::on_fault_raised() {
    drop_pending_pickup("a printer fault opened over it");
}

void FilamentPanel::update_target_tool_action() {
    if (!subjects_initialized_) {
        return;
    }
    const auto& ts = helix::ToolState::instance();
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto action = helix::ui::decide_target_tool_action(
        target_tool(), ts.active_tool_index(), ts.has_multiple_toolheads(),
        usable_tool_park(backend) != nullptr, backend && backend->heads_are_fixed());
    lv_subject_set_int(&target_tool_action_subject_, static_cast<int>(action));
}

void FilamentPanel::handle_target_tool_action() {
    const auto action =
        static_cast<helix::ui::TargetToolAction>(lv_subject_get_int(&target_tool_action_subject_));
    if (action == helix::ui::TargetToolAction::Park) {
        helix::ui::request_tool_park(printer_state_);
    } else if (action == helix::ui::TargetToolAction::PickUp) {
        with_target_mounted(nullptr);
    }
}

void FilamentPanel::forget_pickup_request() {
    pickup_requested_ = false;
    pickup_step_pending_ = false;
}

void FilamentPanel::with_target_mounted(std::function<void()> then) {
    if (!target_needs_pickup()) {
        if (then) {
            then();
        }
        return;
    }
    // A second request would send the tool change again.
    if (pickup_requested_ || tool_arrival_.armed()) {
        spdlog::info("[{}] Pickup already on its way; tap ignored", get_name());
        NOTIFY_WARNING(lv_tr("Operation already in progress"));
        return;
    }
    const int target = target_tool();
    spdlog::info("[{}] Picking up T{} before the next step", get_name(), target);
    pickup_requested_ = true;
    pickup_step_pending_ = static_cast<bool>(then);
    helix::ui::ToolChangeHooks hooks;
    // Accepted is not mounted: a hot-end changer confirms the swap from its
    // dock sensors later, and a move sent before then reaches the old nozzle.
    hooks.on_success = object_lifetime_.bg_cb(
        "FilamentPanel::pickup_accepted", [this, target, then = std::move(then)]() {
            pickup_requested_ = false;
            if (!std::exchange(pickup_step_pending_, false)) {
                return;
            }
            tool_arrival_.start(target, helix::ui::kToolArrivalTimeoutMs, then, [target]() {
                // The head that was asked for, not the lane that stands for it.
                NOTIFY_WARNING(lv_tr("{} did not arrive; nothing was sent"),
                               helix::ui::active_head_name_label_for_tool(target));
            });
        });
    hooks.on_failed = object_lifetime_.bg_cb("FilamentPanel::pickup_failed",
                                             [this]() { forget_pickup_request(); });
    hooks.on_declined = [this]() { forget_pickup_request(); };
    hooks.owner_token = object_lifetime_.token();
    hooks.resolve_api = [this]() { return api_; };
    helix::ui::offer_tool_change(printer_state_, target, std::move(hooks));
}

void FilamentPanel::defer_temps_update() {
    object_lifetime_.defer("FilamentPanel::temps", [this]() { update_all_temps(); });
}

void FilamentPanel::update_all_temps() {
    // Unified update handler for temperature observer bundle.
    // Called on UI thread after any temperature value changes.
    if (!panel_)
        return;

    // Always update current-temp-dependent displays
    update_temp_display();
    update_warning_text();
    update_safety_state();
    update_status();

    // Only update target-dependent displays when targets actually changed.
    // Current temps change frequently during heating (~1Hz × 4 subjects),
    // but preset matching and material display only depend on targets.
    bool targets_changed =
        (nozzle_target_ != prev_nozzle_target_ || bed_target_ != prev_bed_target_);
    if (targets_changed) {
        prev_nozzle_target_ = nozzle_target_;
        prev_bed_target_ = bed_target_;
        update_material_temp_display();
        check_and_auto_select_preset();
        lv_subject_set_int(&nozzle_heating_subject_,
                           (nozzle_target_ > 0 || bed_target_ > 0) ? 1 : 0);

        // Cancel pending cooldown if user manually changed heater target
        if (nozzle_target_ != 0) {
            PostOpCooldownManager::instance().cancel();
        }
    }
}

// INSTANCE HANDLERS

void FilamentPanel::handle_preset_button(int material_id) {
    const auto& hw = printer_state_.get_discovery();
    // An explicit preheat applies the selected material, not a filament-swap
    // temperature floor. A configured heating macro owns all heater commands,
    // but it heats the mounted tool: aimed at another, the panel sends the
    // targets itself and plans no macro.
    const bool macro_planned = target_is_mounted();
    const auto plan =
        macro_planned ? plan_material_preheat(
                            helix::MaterialSettingsManager::instance().find_override_for_material(
                                helix::presets::macro_material(material_id)),
                            hw, printer_state_.print_state().get_print_lifecycle())
                      : MaterialPreheatPlan{MaterialPreheatMode::TEMPERATURES, ""};
    // A preset the rule refuses, because its macro is not on this printer or
    // the printer has not reported its macros yet, refuses the tap before the
    // selection moves, so the panel keeps showing the material it had.
    if (plan.refused()) {
        execute_material_preheat(api_, plan, [] {}, "[FilamentPanel]", hw);
        return;
    }

    // Delegate state update and display refresh to the public API
    set_material(material_id);

    if (selected_material_ != material_id) {
        return;
    }
    if (macro_planned) {
        execute_material_preheat(
            api_, plan, [this]() { send_preset_targets(); }, "[FilamentPanel]", hw);
    } else {
        send_preset_targets();
    }
}

void FilamentPanel::send_preset_targets() {
    send_nozzle_target();
    auto* c = get_temperature_controller();
    if (!c) {
        return;
    }
    // With "Material presets heat the bed and chamber" off, a preset heats the
    // nozzle alone.
    const auto targets =
        helix::presets::heater_targets(bed_target_, deci_to_degrees(chamber_target_));
    if (targets.bed) {
        c->set_target(helix::HeaterType::Bed, static_cast<double>(*targets.bed),
                      {.toast = true, .on_success = [target = *targets.bed]() {
                           NOTIFY_SUCCESS(lv_tr("Bed target set to {}"),
                                          helix::units::format_display_temp(target));
                       }});
    }
    if (targets.chamber) {
        c->set_target(helix::HeaterType::Chamber, static_cast<double>(*targets.chamber),
                      {.toast = true, .on_success = [target = *targets.chamber]() {
                           NOTIFY_SUCCESS(lv_tr("Chamber target set to {}"),
                                          helix::units::format_display_temp(target));
                       }});
    }
}

void FilamentPanel::reassign_preset(int slot, const std::string& material) {
    if (!helix::filament_presets::reassign_preset_if_valid(slot, material)) {
        spdlog::warn("[{}] reassign_preset rejected: slot={}, material='{}'", get_name(), slot,
                     material);
        return;
    }
    helix::presets::refresh_subjects();
    check_and_auto_select_preset(); // refresh CHECKED highlight vs current targets
    update_spool_preset();          // refresh 5th (dynamic spool) button visibility
    spdlog::info("[{}] Preset slot {} reassigned to {}", get_name(), slot, material);
}

void FilamentPanel::reset_presets_to_defaults() {
    helix::filament_presets::reset_to_defaults();
    helix::presets::refresh_subjects();
    check_and_auto_select_preset();
    update_spool_preset(); // refresh 5th (dynamic spool) button visibility
    spdlog::info("[{}] Presets reset to defaults", get_name());
}

bool FilamentPanel::handle_preset_longpress(int slot) {
    lv_obj_t* button = preset_button(slot);
    if (!button) {
        return false;
    }
    lv_obj_t* screen = lv_obj_get_screen(button);
    // Reset-to-defaults affordance is preset-editing-only — gated purely on whether
    // this callback is set before show() (matches the retired MaterialPickerMenu's
    // reset_callback_ gate). The AMS slot-assignment picker never calls this, so its
    // instance keeps the row hidden.
    catalog_picker_.set_reset_callback(
        []() { get_global_filament_panel().reset_presets_to_defaults(); });
    // The row shows what a tap on the preset runs, the way the planner reads it.
    // With no macro stored the field opens with its switch on, so the row
    // reads Macro then too.
    const auto* macro = helix::MaterialSettingsManager::instance().find_override_for_material(
        helix::presets::macro_material(slot));
    catalog_picker_.set_macro_callback(
        [slot](lv_obj_t* screen) { get_global_filament_panel().open_preset_macro(screen, slot); },
        macro && macro->names_a_macro() ? *macro->preheat_macro : std::string{},
        !macro || macro->macro_heats());
    // Fires synchronously on the main thread from a product row tap —
    // so call straight through get_global_filament_panel() (singleton, lives for
    // process lifetime) with no defer/lifetime-token needed.
    catalog_picker_.open(screen, std::optional<std::string>(helix::presets::name(slot)),
                         [slot](const helix::printer::EffectiveFilament& ef) {
                             get_global_filament_panel().apply_preset_pick(slot, ef);
                         });
    return true;
}

void FilamentPanel::open_preset_macro(lv_obj_t* screen, int slot) {
    helix::settings::get_material_temps_overlay().show_material(
        screen, helix::presets::macro_material(slot));
}

void FilamentPanel::apply_preset_pick(int slot, const helix::printer::EffectiveFilament& ef) {
    // reassign_preset() persists the plain type via set_preset_material(), which
    // ALSO clears any stale branding on the slot (MaterialSettingsManager treats a
    // plain type-swap as reverting to generic). So the branded attach below MUST
    // come after reassign_preset(), not before, or set_preset_material() would wipe
    // out the branding we're trying to set.
    reassign_preset(slot, ef.type);
    helix::MaterialSettingsManager::instance().set_preset_filament(slot, ef);
    // reassign_preset() already refreshed labels/temps/highlight for the generic
    // type; refresh again now that the branded product is attached so the button
    // shows the branded name/temps instead.
    helix::presets::refresh_subjects();
    check_and_auto_select_preset();
    spdlog::info("[{}] Preset slot {} attached to branded filament '{}' ({}/{}°C)", get_name(),
                 slot, ef.id, ef.nozzle_recommended, ef.bed_temp);
}

void FilamentPanel::send_nozzle_target() {
    auto* c = get_temperature_controller();
    if (!c) {
        return;
    }
    // nozzle_target_ already shows the request. A refused or failed send must
    // not leave it there: the panel would claim a target the printer never got.
    // The mounted tool goes by HeaterType so the controller's nozzle guards
    // apply as everywhere else; any other target is named by its extruder.
    const std::string extruder = target_extruder_name();
    const bool mounted = target_is_mounted();
    const helix::SendOptions opts{.toast = true,
                                  .on_success =
                                      [target = nozzle_target_]() {
                                          NOTIFY_SUCCESS(lv_tr("Nozzle target set to {}"),
                                                         helix::units::format_display_temp(target));
                                      },
                                  .on_error =
                                      [this](const MoonrakerError&) {
                                          object_lifetime_.defer(
                                              "FilamentPanel::nozzle_target_refused",
                                              [this]() { show_printer_nozzle_target(); });
                                      }};
    if (mounted) {
        c->set_target(helix::HeaterType::Nozzle, static_cast<double>(nozzle_target_), opts);
    } else {
        c->set_target(extruder, static_cast<double>(nozzle_target_), opts);
    }
}

void FilamentPanel::show_printer_nozzle_target() {
    lv_subject_t* target =
        printer_state_.temperature_state().get_extruder_target_subject(target_extruder_name());
    if (!target) {
        target = printer_state_.temperature_state().get_active_extruder_target_subject();
    }
    nozzle_target_ = helix::temperature_rules::deci_to_degrees(lv_subject_get_int(target));
    update_temp_display();
    update_material_temp_display();
    update_status();
    check_and_auto_select_preset();
}

void FilamentPanel::update_material_temp_display() {
    // Use centralized formatting with em dash for heater-off state
    format_target_or_off(nozzle_target_, material_nozzle_buf_, sizeof(material_nozzle_buf_));
    format_target_or_off(bed_target_, material_bed_buf_, sizeof(material_bed_buf_));
    lv_subject_set_string(&material_nozzle_temp_subject_, material_nozzle_buf_);
    lv_subject_set_string(&material_bed_temp_subject_, material_bed_buf_);
}

void FilamentPanel::update_status_icon_for_state() {
    // Determine icon and color based on current state
    if (nozzle_target_ == 0 && bed_target_ == 0) {
        // Idle - no target set
        update_status_icon("info", "secondary");
    } else if (nozzle_current_ < nozzle_target_ - 5 || bed_current_ < bed_target_ - 5) {
        // Heating
        update_status_icon("fire", "warning");
    } else if (nozzle_current_ > nozzle_target_ + 5 && nozzle_target_ > 0) {
        // Cooling down
        update_status_icon("cooldown", "info");
    } else {
        // At temperature
        update_status_icon("check", "success");
    }
}

void FilamentPanel::handle_extrude_length_select(int index) {
    if (index < 0 || index >= helix::SettingsManager::kExtrudeLengthPresetCount) {
        return;
    }
    extrude_length_index_ = index;
    lv_subject_set_int(&extrude_length_index_subject_, index);
    spdlog::debug("[{}] Extrude length set to {}mm", get_name(), extrude_length_mm());
}

int FilamentPanel::extrude_length_mm() const {
    return helix::SettingsManager::instance().get_extrude_length_preset(extrude_length_index_);
}

bool FilamentPanel::handle_extrude_length_longpress(int index) {
    auto& settings = helix::SettingsManager::instance();
    if (index < 0 || index >= helix::SettingsManager::kExtrudeLengthPresetCount) {
        return false;
    }
    ui_keypad_config_t config{};
    config.initial_value = static_cast<float>(settings.get_extrude_length_preset(index));
    config.min_value = static_cast<float>(helix::SettingsManager::kExtrudeLengthMinMm);
    config.max_value = static_cast<float>(helix::SettingsManager::kExtrudeLengthMaxMm);
    config.default_value = static_cast<float>(settings.get_extrude_length_default(index));
    config.title_label = lv_tr("Extrude Length");
    config.unit_label = "mm";
    // The keypad edits the button it was opened from, which also becomes the
    // length Extrude and Retract use.
    config.on_confirm = [this, index](float mm) {
        helix::SettingsManager::instance().set_extrude_length_preset(index, static_cast<int>(mm));
        handle_extrude_length_select(index);
    };
    return ui_keypad_show(&config);
}

void FilamentPanel::sync_extrude_speed_dropdown() {
    if (!extrude_speed_dropdown_) {
        return;
    }
    const auto& presets = helix::SettingsManager::kExtrudeSpeedPresets;
    const int speed = helix::SettingsManager::instance().get_extrude_speed();

    std::string options;
    uint32_t selected = LV_DROPDOWN_POS_LAST;
    for (size_t i = 0; i < std::size(presets); ++i) {
        if (!options.empty()) {
            options += '\n';
        }
        options += fmt::format("{} mm/s", presets[i]);
        if (presets[i] == speed) {
            selected = static_cast<uint32_t>(i);
        }
    }
    if (lv_dropdown_get_option_count(extrude_speed_dropdown_) != std::size(presets)) {
        lv_dropdown_set_options(extrude_speed_dropdown_, options.c_str());
    }
    if (selected != LV_DROPDOWN_POS_LAST) {
        lv_dropdown_set_selected(extrude_speed_dropdown_, selected);
    }

    // A speed set in Machine Limits need not be a preset: the closed dropdown
    // always names the speed Extrude and Retract will use.
    lv_dropdown_set_text(extrude_speed_dropdown_, fmt::format("{} mm/s", speed).c_str());
    helix::ui::fit_dropdown_to_text(extrude_speed_dropdown_);
}

// ON-BUTTON OPERATION FEEDBACK
//
// Each op button shows its own progress (animated spinner → checkmark) via an
// int subject bound to ui_button bind_op_state, with no start/complete
// toasts. Errors/timeouts raise a toast. All setters below run
// on the main thread (op_started from the click handler; op_succeeded/op_failed
// inside the object_lifetime_.bg_cb bodies that marshal off the WebSocket
// background thread).

constexpr uint32_t kOpDoneRevertMs = 1500;     ///< how long the "done" checkmark shows
constexpr uint32_t kMinSpinnerVisibleMs = 500; ///< floor so instant ops still flash a spinner

lv_subject_t* FilamentPanel::op_state_subject(FilamentOp op) {
    switch (op) {
    case FilamentOp::Load:
        return &op_load_state_subject_;
    case FilamentOp::Unload:
        return &op_unload_state_subject_;
    case FilamentOp::Purge:
        return &op_purge_state_subject_;
    case FilamentOp::Extrude:
        return &op_extrude_state_subject_;
    case FilamentOp::Retract:
        return &op_retract_state_subject_;
    }
    return &op_load_state_subject_;
}

void FilamentPanel::set_op_state(FilamentOp op, int state) {
    lv_subject_set_int(op_state_subject(op), state);
}

void FilamentPanel::cancel_op_revert_timer() {
    // Single handle covers both phases (min-spinner delay AND done→idle revert),
    // so this cancels whichever is pending.
    if (op_revert_timer_) {
        lv_timer_delete(op_revert_timer_);
        op_revert_timer_ = nullptr;
    }
}

// Schedule the single shared op timer. `this` is a singleton so the raw user_data
// capture is safe; the timer is cancelled on a new op / teardown via
// cancel_op_revert_timer(). repeat_count==1 → LVGL auto-deletes after firing, so
// the callbacks must NOT delete it (double-free); they just null the handle.
void FilamentPanel::schedule_op_timer(uint32_t delay_ms, lv_timer_cb_t cb) {
    cancel_op_revert_timer();
    op_revert_timer_ = lv_timer_create(cb, delay_ms, this);
    lv_timer_set_repeat_count(op_revert_timer_, 1);
}

// Enter the "done" checkmark state and arm the timer that reverts it to idle.
// Shared by both op_succeeded branches (immediate vs after the min-spinner floor).
void FilamentPanel::enter_op_done_state(FilamentOp op) {
    set_op_state(op, 2); // done → checkmark
    op_revert_target_ = op;
    schedule_op_timer(kOpDoneRevertMs, [](lv_timer_t* t) {
        auto* self = static_cast<FilamentPanel*>(lv_timer_get_user_data(t));
        self->op_revert_timer_ = nullptr;
        self->set_op_state(self->op_revert_target_, 0);
    });
}

void FilamentPanel::op_started(FilamentOp op) {
    // A new op cancels any pending timer (min-delay or revert) and resets all op
    // buttons to idle so only the active one shows the spinner.
    cancel_op_revert_timer();
    for (FilamentOp o : {FilamentOp::Load, FilamentOp::Unload, FilamentOp::Purge,
                         FilamentOp::Extrude, FilamentOp::Retract}) {
        if (o != op) {
            lv_subject_set_int(op_state_subject(o), 0);
        }
    }
    op_aborted_.reset(); // a fresh op is never pre-aborted
    op_busy_started_tick_ = lv_tick_get();
    op_showing_busy_ = op;
    set_op_state(op, 1); // busy → spinner
}

void FilamentPanel::op_succeeded(FilamentOp op) {
    if (op == FilamentOp::Extrude || op == FilamentOp::Retract) {
        manual_motion_answered();
    }
    // This op was already torn down out-of-band (see fail_op_on_unknown_command)
    // and the RPC's `ok` is only now catching up. Swallow it once, or the
    // checkmark lands on top of the error toast.
    if (op_aborted_ && *op_aborted_ == op) {
        op_aborted_.reset();
        if (op == FilamentOp::Unload) {
            helix::ui::disarm_manual_pull_prompt();
        }
        return;
    }
    if (op == FilamentOp::Unload) {
        // No-op unless execute_unload armed it, and unless the toolhead sensor
        // stayed silent — a printer with one has already prompted, at the earlier
        // and truer moment the filament actually cleared the gears.
        helix::ui::manual_pull_unload_finished();
    }
    op_showing_busy_.reset();
    // Instant-completing ops (mock gcode fires success synchronously; fast real
    // ops too) would flip spinner→check within a frame. Hold the spinner for a
    // minimum visible duration before showing the checkmark.
    uint32_t elapsed = lv_tick_elaps(op_busy_started_tick_);
    if (elapsed >= kMinSpinnerVisibleMs) {
        enter_op_done_state(op);
        return;
    }
    op_revert_target_ = op; // reused by the deferred-done timer to know the op
    schedule_op_timer(kMinSpinnerVisibleMs - elapsed, [](lv_timer_t* t) {
        auto* self = static_cast<FilamentPanel*>(lv_timer_get_user_data(t));
        self->op_revert_timer_ = nullptr;
        self->enter_op_done_state(self->op_revert_target_);
    });
}

void FilamentPanel::op_failed(FilamentOp op) {
    if (op == FilamentOp::Extrude || op == FilamentOp::Retract) {
        end_manual_motion();
    }
    if (op == FilamentOp::Unload) {
        // A refused or timed-out unload must not leave the prompt armed to fire
        // on some later unrelated sensor edge.
        helix::ui::disarm_manual_pull_prompt();
    }
    op_showing_busy_.reset();
    cancel_op_revert_timer(); // also clears any pending min-spinner delay
    set_op_state(op, 0);      // back to idle; the error/timeout toast still fires
}

// A manual move shows as running for its own duration, or until its G1
// answers if that comes later; a failure ends it at once.
void FilamentPanel::begin_manual_motion(helix::FilamentMotion motion, int speed_mm_s) {
    motion_timer_.reset();
    motion_rpc_pending_ = true;
    lv_subject_set_int(&manual_motion_subject_, static_cast<int>(motion));
    const uint32_t ms = helix::manual_motion_duration_ms(extrude_length_mm(), speed_mm_s);
    // `this` is an immortal singleton, and motion_timer_ neuters the timer on
    // reset and destruction.
    lv_timer_t* t = lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<FilamentPanel*>(lv_timer_get_user_data(timer));
            self->motion_timer_.release(); // repeat_count 1: LVGL frees it after this call
            if (!self->motion_rpc_pending_) {
                self->end_manual_motion();
            }
        },
        ms, this);
    lv_timer_set_repeat_count(t, 1);
    motion_timer_.reset(t);
}

void FilamentPanel::manual_motion_answered() {
    motion_rpc_pending_ = false;
    if (!motion_timer_) {
        end_manual_motion();
    }
}

void FilamentPanel::end_manual_motion() {
    motion_timer_.reset();
    motion_rpc_pending_ = false;
    lv_subject_set_int(&manual_motion_subject_, static_cast<int>(helix::FilamentMotion::Idle));
}

// Every filament operation arms the guard through here, so every path shares
// one timeout handler and none can skip clearing the op state.
void FilamentPanel::begin_operation_guard(uint32_t timeout_ms) {
    // Capturing `this` is safe: operation_guard_ is a member and ~OperationTimeoutGuard
    // cancels the timer, so the callback cannot outlive the panel.
    operation_guard_.begin(timeout_ms, [this] { handle_operation_timeout(); });
}

// Runs on the main thread from the guard's one-shot timer. OperationTimeoutGuard
// clears only its own filament_operation_in_progress subject; this ends the op on
// screen and clears the in-flight bookkeeping, which otherwise keeps its button
// spinning and blocks the next op from completing (#1183).
void FilamentPanel::handle_operation_timeout() {
    NOTIFY_WARNING(lv_tr("Filament operation timed out"));
    backend_op_active_ = false;
    op_in_flight_.reset();
    if (op_showing_busy_) {
        op_failed(*op_showing_busy_);
    }
}

// Klipper aborts a macro body at an unknown command and reports it through
// respond_info (a `//` line, not `!!`), while Moonraker still answers `ok` for
// the script — so every success callback below fires for a macro that did
// nothing. The only correlation available is "an operation is visibly running":
// Klipper does not tie a response line to the RPC that provoked it, so an
// unknown-command line raised by some other client while a filament op happens to
// be spinning will fail that op. Failing a live op on a stale line is the lesser
// harm — a green checkmark for a macro that never ran is what sends users
// hunting the wrong problem.
void FilamentPanel::fail_op_on_unknown_command(const std::string& command) {
    if (!op_showing_busy_) {
        return; // nothing on screen to invalidate
    }
    if (helix::is_template_residue(command)) {
        // Klipper ran the rest of the macro, so the op stands; the macro's own
        // template is what the user has to fix.
        NOTIFY_WARNING(lv_tr("A macro printed stray template text '{}': check its Jinja tags"),
                       command);
        return;
    }
    const FilamentOp op = *op_showing_busy_;

    op_aborted_ = op; // swallow the `ok` that is still coming
    operation_guard_.end();
    backend_op_active_ = false;
    op_in_flight_.reset();
    op_failed(op);

    // The command name IS the actionable part — it names the macro the user has
    // to define (or remove) in their config. A bare "operation failed" leaves
    // them with nothing to act on.
    NOTIFY_ERROR(lv_tr("Macro stopped: printer has no '{}' command"), command);
}

void FilamentPanel::handle_load_button() {
    if (operation_guard_.is_active()) {
        NOTIFY_WARNING(lv_tr("Operation already in progress"));
        return;
    }

    if (cancel_pending_preheat()) {
        return;
    }

    // A load macro or the raw fallback feeds the mounted extruder.
    const helix::ui::FilamentOpPlan plan = current_load_plan();
    if (op_needs_pickup(plan)) {
        with_target_mounted([this]() { handle_load_button(); });
        return;
    }

    // A backend load homes inside its own ensure_homed_then(). On the macro tier
    // we send the G28 only for a macro profile that needs one, right before the
    // macro and after any preheat; an unrecognized macro runs as it is.
    home_before_load_macro_ =
        plan.tier == helix::ui::FilamentTier::Macro &&
        helix::ui::needs_prerequisite_home(plan, StandardMacroSlot::LoadFilament,
                                           AmsState::instance().get_backend(),
                                           helix::toolhead_is_homed(printer_state_));

    continue_load_after_checks();
}

void FilamentPanel::continue_load_after_checks() {
    // Check if toolhead sensor shows filament already present
    auto& sensor_mgr = helix::FilamentSensorManager::instance();
    if (sensor_mgr.is_master_enabled() &&
        sensor_mgr.is_sensor_available(helix::FilamentSensorRole::TOOLHEAD) &&
        sensor_mgr.is_filament_detected(helix::FilamentSensorRole::TOOLHEAD)) {
        // Filament appears to already be loaded - show warning
        spdlog::info("[{}] Toolhead sensor shows filament present - showing load warning",
                     get_name());
        show_load_warning();
        return;
    }

    // No sensor or no filament detected - proceed directly
    execute_load();
}

void FilamentPanel::handle_unload_button(std::optional<int> chosen_lane) {
    chosen_unload_lane_ = chosen_lane;
    if (operation_guard_.is_active()) {
        NOTIFY_WARNING(lv_tr("Operation already in progress"));
        return;
    }

    if (cancel_pending_preheat()) {
        return;
    }

    // An unload macro or the raw fallback empties the mounted extruder.
    if (op_needs_pickup(current_unload_plan())) {
        with_target_mounted([this, chosen_lane]() { handle_unload_button(chosen_lane); });
        return;
    }

    // Before any preheat: a machine with no automatic unload must not warm up
    // for an operation that will not happen.
    if (helix::ui::notify_if_filament_op_unavailable(AmsState::instance().get_backend(),
                                                     selected_op_slot(), /*load=*/false)) {
        return;
    }

    // A backend that cannot name the lane in the toolhead asks for it before
    // anything heats; the answer comes back through this handler.
    if (!chosen_unload_lane_ && selected_op_slot() < 0) {
        auto token = lifetime_.token();
        if (helix::ui::choose_unload_lane(AmsState::instance().get_backend(),
                                          lv_obj_find_by_name(panel_, "btn_unload"),
                                          [this, token](int slot) {
                                              if (token.expired()) {
                                                  return;
                                              }
                                              handle_unload_button(slot);
                                          })) {
            return;
        }
    }

    // Check if toolhead sensor shows no filament (nothing to unload)
    auto& sensor_mgr = helix::FilamentSensorManager::instance();
    if (sensor_mgr.is_master_enabled() &&
        sensor_mgr.is_sensor_available(helix::FilamentSensorRole::TOOLHEAD) &&
        !sensor_mgr.is_filament_detected(helix::FilamentSensorRole::TOOLHEAD)) {
        // No filament detected - show warning
        spdlog::info("[{}] Toolhead sensor shows no filament - showing unload warning", get_name());
        show_unload_warning();
        return;
    }

    // Sensor not available or filament detected - proceed directly
    execute_unload();
}

void FilamentPanel::handle_extrude_button() {
    if (operation_guard_.is_active()) {
        NOTIFY_WARNING(lv_tr("Operation already in progress"));
        return;
    }

    if (cancel_pending_preheat()) {
        return;
    }

    // The move goes to the mounted nozzle: bring the target there first.
    if (target_needs_pickup()) {
        with_target_mounted([this]() { handle_extrude_button(); });
        return;
    }

    run_after_preheat(helix::ui::FilamentHeatOp::Extrude, &FilamentPanel::execute_extrude);
}

void FilamentPanel::execute_extrude() {
    spdlog::info("[{}] Extruding {}mm", get_name(), extrude_length_mm());

    if (!api_) {
        return;
    }

    // Inline G-code: M83 = relative extrusion, G1 E{amount} F{speed}
    begin_operation_guard();
    int speed_mm_min = helix::SettingsManager::instance().get_extrude_speed() * 60;
    spdlog::info("[{}] Extruding {}mm at F{}", get_name(), extrude_length_mm(), speed_mm_min);
    std::string gcode = helix::ui::extrude_gcode(extrude_length_mm(), speed_mm_min);
    op_started(FilamentOp::Extrude); // on-button spinner replaces the start toast
    begin_manual_motion(helix::FilamentMotion::Extrude, speed_mm_min / 60);

    api_->execute_gcode(
        gcode,
        object_lifetime_.bg_cb("FilamentPanel::extrude_ok",
                               [this]() {
                                   operation_guard_.end();
                                   heat_op_succeeded();
                                   op_succeeded(FilamentOp::Extrude); // checkmark, then auto-revert
                               }),
        object_lifetime_.bg_cb("FilamentPanel::extrude_err",
                               [this](const MoonrakerError& error) {
                                   operation_guard_.end();
                                   heat_op_failed();
                                   op_failed(FilamentOp::Extrude);
                                   if (error.type == MoonrakerErrorType::TIMEOUT) {
                                       NOTIFY_WARNING(lv_tr(
                                           "Extrude may still be running — response timed out"));
                                   } else {
                                       helix::notify_error_tr(TR_NOOP("Extrude failed: {}"), error);
                                   }
                               }),
        IMoonrakerAPI::kExtrusionTimeoutMs);
}

void FilamentPanel::sync_clean_nozzle_shown() {
    const auto& info = StandardMacros::instance().get(StandardMacroSlot::CleanNozzle);
    lv_subject_set_int(&clean_nozzle_shown_subject_,
                       helix::macro_button_state(info) == helix::MacroButtonState::Ready ? 1 : 0);
}

void FilamentPanel::handle_clean_nozzle_button() {
    helix::run_macro_button(StandardMacroSlot::CleanNozzle, api_, object_lifetime_.token(),
                            clean_nozzle_confirmation_);
}

void FilamentPanel::handle_purge_button() {
    if (operation_guard_.is_active()) {
        NOTIFY_WARNING(lv_tr("Operation already in progress"));
        return;
    }

    if (cancel_pending_preheat()) {
        return;
    }

    // The move goes to the mounted nozzle: bring the target there first.
    if (target_needs_pickup()) {
        with_target_mounted([this]() { handle_purge_button(); });
        return;
    }

    // A macro that would be refused for want of a tool heats nothing first.
    const auto& macro = StandardMacros::instance().get(StandardMacroSlot::Purge);
    if (!macro.is_empty() &&
        helix::ui::refuse_macro_without_tool(macro.get_macro(), helix::ui::ParamPolicy::Prompt,
                                             target_tool())) {
        return;
    }

    run_after_preheat(helix::ui::FilamentHeatOp::Purge, &FilamentPanel::execute_purge);
}

namespace {

MoonrakerError no_longer_paused() {
    MoonrakerError error;
    error.message = lv_tr("Not run: the print is no longer paused");
    return error;
}

} // namespace

void FilamentPanel::execute_purge() {
    spdlog::info("[{}] Purging", get_name());

    if (!api_) {
        return;
    }
    helix::usage::count(helix::usage::Action::FilamentPurge);

    // The purge preamble (home, then travel to the bin) answers within the homing
    // budget, which outlasts kOperationTimeoutMs. The guard covers the preamble's
    // whole budget, so its own timeout reports a stalled preamble rather than this
    // guard firing while the toolhead is still travelling. The purge that follows
    // re-arms the guard with the panel's normal budget.
    constexpr uint32_t kPurgePreambleTimeoutMs =
        IMoonrakerAPI::kHomingTimeoutMs + kOperationTimeoutMs;

    // Try StandardMacros Purge slot first (PURGE, PURGE_LINE, PRIME_LINE, etc.)
    const auto& info = StandardMacros::instance().get(StandardMacroSlot::Purge);
    if (!info.is_empty()) {
        std::string macro_name = info.get_macro();
        // FilamentPanel is an immortal singleton, so [this] outlives the param
        // panel's callback [L012] and the purge preamble's.
        helix::ui::dispatch_filament_macro(
            macro_name, helix::ui::ParamPolicy::Prompt, target_tool(),
            [this, macro_name, allowed = op_still_allowed_](const MacroParamResult& result) {
                // The button spins and the guard holds through the preamble too;
                // run_filament_macro() re-arms it for the purge itself.
                begin_operation_guard(kPurgePreambleTimeoutMs);
                op_started(FilamentOp::Purge);
                helix::ui::run_after_purge_preamble(
                    api_, "[FilamentPanel]",
                    [this, macro_name, result, allowed]() {
                        if (!purge_still_running()) {
                            return;
                        }
                        if (allowed && !allowed()) {
                            purge_failed(no_longer_paused());
                            return;
                        }
                        run_filament_macro(macro_name, "Purg", result);
                    },
                    [this](const MoonrakerError& error) { purge_failed(error); });
            },
            macro_temp_prefill(helix::ui::FilamentMacroOp::Purge));
        return;
    }

    // Fallback: the shared built-in extrude sequence (filament_op_router.h).
    begin_operation_guard(kPurgePreambleTimeoutMs);
    spdlog::info("[{}] Purge fallback: using built-in extrude sequence", get_name());
    op_started(FilamentOp::Purge); // on-button spinner replaces the start toast

    helix::ui::run_after_purge_preamble(
        api_, "[FilamentPanel]",
        [this]() {
            if (!purge_still_running()) {
                return;
            }
            begin_operation_guard();
            api_->execute_gcode(filament_purge_fallback_gcode(AmsState::instance().get_backend()),
                                object_lifetime_.bg_cb("FilamentPanel::purge_ok",
                                                       [this]() {
                                                           operation_guard_.end();
                                                           heat_op_succeeded();
                                                           op_succeeded(FilamentOp::Purge);
                                                       }),
                                object_lifetime_.bg_cb(
                                    "FilamentPanel::purge_err",
                                    [this](const MoonrakerError& error) { purge_failed(error); }),
                                IMoonrakerAPI::kExtrusionTimeoutMs);
        },
        [this](const MoonrakerError& error) { purge_failed(error); });
}

// A purge that failed while its preamble ran (an unknown command, the guard's
// timeout) has already told the user so; the preamble's late answer must not
// purge after that.
bool FilamentPanel::purge_still_running() const {
    if (op_showing_busy_ == FilamentOp::Purge) {
        return true;
    }
    spdlog::info("[{}] Purge preamble answered after the purge ended; not purging", get_name());
    return false;
}

void FilamentPanel::purge_failed(const MoonrakerError& error) {
    operation_guard_.end();
    heat_op_failed();
    op_failed(FilamentOp::Purge);
    if (error.type == MoonrakerErrorType::TIMEOUT) {
        NOTIFY_WARNING(lv_tr("Purge may still be running — response timed out"));
    } else {
        helix::notify_error_tr(TR_NOOP("Purge failed: {}"), error);
    }
}

void FilamentPanel::handle_retract_button() {
    if (operation_guard_.is_active()) {
        NOTIFY_WARNING(lv_tr("Operation already in progress"));
        return;
    }

    if (cancel_pending_preheat()) {
        return;
    }

    // The move goes to the mounted nozzle: bring the target there first.
    if (target_needs_pickup()) {
        with_target_mounted([this]() { handle_retract_button(); });
        return;
    }

    run_after_preheat(helix::ui::FilamentHeatOp::Retract, &FilamentPanel::execute_retract);
}

void FilamentPanel::execute_retract() {
    spdlog::info("[{}] Retracting {}mm", get_name(), extrude_length_mm());

    if (!api_) {
        return;
    }

    // Inline G-code: M83 = relative extrusion, negative E = retract
    begin_operation_guard();
    int speed_mm_min = helix::SettingsManager::instance().get_extrude_speed() * 60;
    spdlog::info("[{}] Retracting {}mm at F{}", get_name(), extrude_length_mm(), speed_mm_min);
    std::string gcode = helix::ui::extrude_gcode(-extrude_length_mm(), speed_mm_min);
    op_started(FilamentOp::Retract); // on-button spinner replaces the start toast
    begin_manual_motion(helix::FilamentMotion::Retract, speed_mm_min / 60);

    api_->execute_gcode(
        gcode,
        object_lifetime_.bg_cb("FilamentPanel::retract_ok",
                               [this]() {
                                   operation_guard_.end();
                                   heat_op_succeeded();
                                   op_succeeded(FilamentOp::Retract);
                               }),
        object_lifetime_.bg_cb("FilamentPanel::retract_err",
                               [this](const MoonrakerError& error) {
                                   operation_guard_.end();
                                   heat_op_failed();
                                   op_failed(FilamentOp::Retract);
                                   if (error.type == MoonrakerErrorType::TIMEOUT) {
                                       NOTIFY_WARNING(lv_tr(
                                           "Retract may still be running — response timed out"));
                                   } else {
                                       helix::notify_error_tr(TR_NOOP("Retract failed: {}"), error);
                                   }
                               }),
        IMoonrakerAPI::kExtrusionTimeoutMs);
}

// EXTRUDER DROPDOWN

// Left-column sizing: graph always grows to fill, spool card hugs its
// content. Works for every breakpoint and every AMS mode — previous
// "graph fixed per-breakpoint, spool fills" arrangement truncated the
// AMS card at MEDIUM/SMALL when the fixed graph height ate too much.
void FilamentPanel::apply_left_column_sizing(bool /*external_spool_mode*/) {
    if (!temp_graph_card_ || !spool_card_)
        return;

    lv_obj_set_height(temp_graph_card_, 0);
    lv_obj_set_flex_grow(temp_graph_card_, 1);
    lv_obj_set_height(spool_card_, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(spool_card_, 0);
}

void FilamentPanel::update_multi_filament_card_visibility() {
    if (!spool_card_)
        return;

    bool has_ams = (lv_subject_get_int(AmsState::instance().get_ams_type_subject()) != 0);
    // Several toolheads, not several tools: lanes a hub feeds into one head
    // are a filament system, not a tool choice.
    bool multi_tool = helix::ToolState::instance().has_multiple_toolheads();

    // The card swaps its AMS row for the external spool row, centers it and
    // drops its header in this mode (filament_spool_card.xml).
    bool external_spool_mode = !has_ams && !multi_tool;
    lv_subject_set_int(&external_spool_mode_subject_, external_spool_mode ? 1 : 0);

    // Swap which card is the flex filler. Without AMS at MICRO/TINY the spool
    // card has almost no content, so hand the freed space to the temp graph.
    apply_left_column_sizing(external_spool_mode);

    // Update card title dynamically (for AMS/multi-tool modes)
    const char* title = external_spool_mode ? lv_tr("External Spool") : lv_tr("Multi-Filament");
    std::strncpy(card_title_buf_, title, sizeof(card_title_buf_) - 1);
    card_title_buf_[sizeof(card_title_buf_) - 1] = '\0';
    lv_subject_set_string(&card_title_subject_, card_title_buf_);

    spdlog::debug("[{}] Multi-filament card: ams={}, multi_tool={}, title={}", get_name(), has_ams,
                  multi_tool, title);
}

void FilamentPanel::setup_external_spool_display() {
    if (!external_spool_container_)
        return;

    // bind_widgets() also runs after an orientation flip's in-place rebuild;
    // only (re)create the canvas and its observer for a container that is not
    // the one already wired (setup() clears the guard for each fresh tree).
    if (external_spool_container_ == external_spool_container_wired_)
        return;

    // Create 48x48 spool canvas inside the container
    external_spool_canvas_ = ui_spool_canvas_create(external_spool_container_, 48);
    if (!external_spool_canvas_) {
        spdlog::warn("[{}] Failed to create external spool canvas", get_name());
        return;
    }
    external_spool_container_wired_ = external_spool_container_;
    // L071: Canvas absorbs clicks — pass through to parent row's event_cb
    lv_obj_set_clickable(external_spool_canvas_, false);
    lv_obj_set_event_bubble(external_spool_canvas_, true);

    update_external_spool_from_state();

    // Observe external spool color changes to reactively update display
    external_spool_observer_ = observe<int>(
        AmsState::instance().get_external_spool_color_subject(), this,
        [](FilamentPanel* self, int /*color_int*/) {
            self->update_external_spool_from_state();
            self->update_spool_preset();
        },
        AmsState::instance().get_subjects_lifetime());

    spdlog::debug("[{}] External spool display initialized", get_name());
}

void FilamentPanel::update_external_spool_from_state() {
    if (!external_spool_canvas_)
        return;

    auto ext = AmsState::instance().get_external_spool_info();
    if (ext.has_value()) {
        helix::ui::spool_canvas_set_filament(external_spool_canvas_, *ext);
        ui_spool_canvas_set_fill_level(external_spool_canvas_,
                                       ext->display_fill_level().value_or(1.0f));

        // Material line
        std::string mat_text;
        if (!ext->brand.empty() && !ext->material.empty()) {
            mat_text = ext->brand + " " + ext->material;
        } else if (!ext->material.empty()) {
            mat_text = ext->material;
        } else {
            mat_text = lv_tr("Unknown");
        }
        // Append Spoolman spool ID when linked (e.g., "Prusament PLA #129")
        if (ext->spoolman_id > 0) {
            char id_buf[16];
            snprintf(id_buf, sizeof(id_buf), " #%d", ext->spoolman_id);
            mat_text += id_buf; // i18n: do not translate — Spoolman ID
        }
        lv_subject_set_string(&external_spool_material_subject_, mat_text.c_str());

        // Second line: color name + what is left on the spool
        std::string detail;
        if (!ext->color_name.empty()) {
            detail = ext->color_name;
        }
        if (ext->remaining_weight_g > 0) {
            if (!detail.empty()) {
                detail += " · ";
            }
            detail += helix::format_spool_remaining(ext->remaining_weight_g, ext->total_weight_g);
        }
        lv_subject_set_string(&external_spool_detail_subject_, detail.c_str());
        lv_subject_set_int(&external_spool_assigned_subject_, 1);
    } else {
        // No spool assigned - show muted empty spool; the row's own
        // placeholder lines take over from the bound text.
        ui_spool_canvas_set_color(external_spool_canvas_, lv_color_hex(0x505050));
        ui_spool_canvas_set_fill_level(external_spool_canvas_, 0.0f);
        lv_subject_set_int(&external_spool_assigned_subject_, 0);
    }
    ui_spool_canvas_redraw(external_spool_canvas_);
}

void FilamentPanel::show_external_spool_edit_modal() {
    if (!parent_screen_) {
        spdlog::warn("[{}] Cannot show slot editor - no parent screen", get_name());
        return;
    }

    helix::ui::open_external_spool_editor(parent_screen_);
}

int FilamentPanel::selected_op_slot() const {
    // Map the tool the panel aims at to a global slot.
    // resolve_op_button_slot() prefers an explicit tool→slot map, then falls
    // back by topology: tool index == slot index on a multi-tool toolchanger,
    // but current_slot on a single-extruder multi-lane AMS (AD5X IFS), where
    // the loaded lane is NOT the tool index (prestonbrown/helixscreen#1065).
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return -1;
    }
    AmsSystemInfo sys = backend->get_system_info();
    // Several heads: the target tool. One head: the mounted tool, whose slot
    // the backend resolves from its current lane.
    const auto& ts = helix::ToolState::instance();
    const int selected_tool = ts.has_multiple_toolheads() ? target_tool() : ts.active_tool_index();
    return helix::ui::resolve_op_button_slot(
        sys, selected_tool, helix::ToolState::instance().tool_count(),
        backend->toolhead_filament_unaccounted().value_or(false));
}

void FilamentPanel::update_filament_op_buttons() {
    // The observer handlers that queue this run from panel construction on,
    // but the gating subjects only exist once init_subjects() has — writing
    // them before that walks indeterminate memory (the 0xbe-filled
    // load_disabled_subject_ in the #1393 shard crashes; the chamber display
    // 20 lines up already carries this guard). No-op until the panel is live.
    if (!are_subjects_initialized()) {
        return;
    }

    // The "heat first" warning follows the selected slot's material too.
    update_safety_state();

    // Recompute Load/Unload/Purge gating from the SELECTED tool's LIVE load
    // state. Without an AMS backend (single-extruder / external-spool
    // mode) we have no per-slot load signal, so leave both enabled — the only
    // disablers there are the safety-warning / operation-in-progress XML binds.
    //
    // The no-backend path below keeps its "leave both enabled" behavior even
    // mid-print: those printers drive load/unload through plain macros rather
    // than the AMS precondition guard, so a manual mid-pause feed is legitimate
    // there and nothing would refuse it.
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        lv_subject_set_int(&load_disabled_subject_, 0);
        lv_subject_set_int(&unload_disabled_subject_, 0);
        return;
    }

    // Single source of truth for the acted-on slot — the same resolution the
    // Load/Unload executors use, so gating can never diverge from the op.
    int slot = selected_op_slot();

    // Whether a print blocks the op is print_blocks_filament_op(), the mirror of
    // AmsSubscriptionBackend::refuse_if_printing(). PRINTING always blocks;
    // PAUSED blocks only on a backend whose filament macro homes itself or mounts
    // a head (paused_refuses_filament_ops()). Reading the raw print_active subject here would grey
    // the buttons through every runout pause on every other backend — i.e. exactly when the user
    // needs them.
    const auto lifecycle = printer_state_.print_state().get_print_lifecycle();
    const bool print_blocks_op =
        helix::ui::print_blocks_filament_op(lifecycle, backend->paused_refuses_filament_ops());

    // The backend refuses on a busy AMS before it looks at the print, and an op can be started
    // from the AMS panel or by the printer itself. AmsSystemInfo::is_busy() is the predicate its
    // ready_for_locked() uses.
    const AmsSystemInfo sys = backend->get_system_info();

    helix::ui::OpButtonState state;
    state.print_blocks_op = print_blocks_op;
    state.print_blocks_load = helix::ui::print_blocks_load_now(backend, printer_state_);
    state.system_busy = sys.is_busy();
    state.load_feeds_filament =
        helix::ui::load_feeds_filament_for(slot, backend->load_feeds_filament());
    // unload_target_is_loaded() with is_current_slot=false keeps the narrow
    // per-slot rule this gating has always used for lanes (the recovery arm
    // belongs to the runout dialog, not to a resting panel) while routing the
    // bypass sentinel to the toolhead-wide flag — the only signal that can
    // answer for a spool with no lane behind it.
    state.slot_is_loaded = helix::ui::unload_target_is_loaded(
        slot, backend->slot_is_actively_loaded(slot), backend->slot_has_filament_at_toolhead(slot),
        /*is_current_slot=*/false, sys.filament_loaded);
    if (slot >= 0) {
        // Bypass deliberately skipped: there is no lane whose presence sensor
        // could answer, and slot_presence()'s nullopt ("unanswerable") is what
        // keeps Load reachable so the user can feed the next external spool.
        state.slot_has_filament = helix::ui::slot_presence(backend->get_slot_info(slot));
    }
    // Unload/Purge act on whatever is at the toolhead for this slot, loaded or
    // parked short of the nozzle, and the panel's Unload is always the heated
    // toolhead unload. The cold lane ops (Eject / Recover) live on the AMS
    // context menu, not here.
    //
    // The active-head sentinel adds the one target the narrow lane rule above
    // cannot answer: filament at the toolhead that no lane claims, where the
    // backend's unaccounted answer is the only evidence. It enables Unload
    // only - Load keeps its slot-picker redirect for an unresolved slot.
    state.unload_available = state.slot_is_loaded ||
                             backend->slot_filament_parked_in_toolhead(slot) ||
                             (slot == helix::ui::kActiveHeadSlot &&
                              backend->toolhead_filament_unaccounted().value_or(false));
    state.unload_is_cold_lane_op = false;

    const auto gating = helix::ui::compute_op_button_gating(state);
    lv_subject_set_int(&load_disabled_subject_, gating.load_disabled ? 1 : 0);
    lv_subject_set_int(&unload_disabled_subject_, gating.unload_disabled ? 1 : 0);
    spdlog::debug("[FilamentPanel] Op buttons: slot={} loaded={} has_filament={} busy={} "
                  "print_blocks={} (lifecycle={}, self_homes={}) "
                  "(load_disabled={}, unload_disabled={})",
                  slot, state.slot_is_loaded,
                  state.slot_has_filament ? (*state.slot_has_filament ? "yes" : "no") : "unknown",
                  state.system_busy, print_blocks_op, static_cast<int>(lifecycle),
                  backend->paused_refuses_filament_ops(), gating.load_disabled,
                  gating.unload_disabled);
}

void FilamentPanel::handle_spool_preset_button() {
    if (!cached_active_material_.has_value())
        return;

    const auto& hw = printer_state_.get_discovery();
    const auto plan =
        plan_material_preheat(helix::MaterialSettingsManager::instance().find_override_for_material(
                                  cached_active_material_->material_name),
                              hw, printer_state_.print_state().get_print_lifecycle());
    // A preset the rule refuses, because its macro is not on this printer or
    // the printer has not reported its macros yet, refuses the tap before the
    // selection moves, so the panel keeps showing the material it had.
    if (plan.refused()) {
        execute_material_preheat(api_, plan, [] {}, "[FilamentPanel]", hw);
        return;
    }

    const auto& mat = cached_active_material_->material_info;
    nozzle_target_ = mat.nozzle_recommended();
    bed_target_ = mat.bed_temp;
    chamber_target_ = helix::temperature_rules::degrees_to_deci(
        helix::presets::chamber_request(mat.chamber_temp_c, printer_state_.temperature_state()));

    // Deselect all fixed presets
    selected_material_ = -1;
    lv_subject_set_int(&material_selected_subject_, -1);
    update_preset_buttons_visual();

    // Highlight spool preset
    spool_preset_chosen_ = cached_active_material_->material_name;
    apply_spool_preset_checked();

    update_temp_display();
    update_material_temp_display();
    update_status();

    execute_material_preheat(
        api_, plan,
        [this]() {
            send_preset_targets();
            spdlog::info("[{}] Spool preset applied: {} (nozzle={}°C, bed={}°C)", get_name(),
                         cached_active_material_->display_name, nozzle_target_, bed_target_);
        },
        "[FilamentPanel]", hw);
}

void FilamentPanel::publish_spool_preset_temps() {
    if (!cached_active_material_.has_value()) {
        return;
    }
    const auto& info = cached_active_material_->material_info;
    auto text =
        fmt::format("{} / {}", helix::units::to_display_temp_whole(info.nozzle_recommended()),
                    helix::units::format_display_temp(info.bed_temp));
    lv_subject_set_string(&spool_preset_temps_subject_, text.c_str());
    lv_subject_set_string(&spool_preset_nozzle_temp_subject_,
                          helix::units::format_display_temp(info.nozzle_recommended()).c_str());
}

void FilamentPanel::publish_spool_preset_has_macro() {
    // The same lookup a tap on the spool preset makes for its macro.
    const auto* override =
        cached_active_material_
            ? helix::MaterialSettingsManager::instance().find_override_for_material(
                  cached_active_material_->material_name)
            : nullptr;
    lv_subject_set_int(&spool_preset_has_macro_subject_,
                       override && override->names_a_macro() ? 1 : 0);
}

void FilamentPanel::update_spool_preset() {
    cached_active_material_ = helix::get_active_material();

    if (!cached_active_material_.has_value()) {
        spool_preset_chosen_.clear();
        lv_subject_set_int(&spool_preset_shown_subject_, 0);
        return;
    }

    const auto& active = *cached_active_material_;

    // Check if material matches an existing preset — if so, don't show spool button
    for (int i = 0; i < kPresetCount; i++) {
        std::string preset_lower(helix::presets::name(i));
        std::string mat_lower(active.material_name);
        preset_lower = helix::text_io::to_lower(preset_lower);
        mat_lower = helix::text_io::to_lower(mat_lower);
        if (preset_lower == mat_lower) {
            spool_preset_chosen_.clear();
            lv_subject_set_int(&spool_preset_shown_subject_, 0);
            return;
        }
    }

    // Novel material — show spool preset button.
    lv_subject_set_string(&spool_preset_name_subject_, active.material_name.c_str());
    publish_spool_preset_temps();
    publish_spool_preset_has_macro();
    lv_subject_set_int(&spool_preset_shown_subject_, 1);

    // A new material is not chosen until tapped; the same one stays chosen
    // through a rebuild.
    if (spool_preset_chosen_ != active.material_name) {
        spool_preset_chosen_.clear();
    }
    apply_spool_preset_checked();

    spdlog::debug("[{}] Spool preset shown: {} ({}°C / {}°C)", get_name(), active.display_name,
                  active.material_info.nozzle_recommended(), active.material_info.bed_temp);
}

// Temperature tap callbacks (XML event_cb - use global singleton)
void FilamentPanel::handle_cooldown() {
    spdlog::info("[{}] Cooldown requested - turning off heaters", get_name());

    if (api_) {
        api_->execute_gcode(
            helix::ui::temperature::resolve_cooldown_gcode(printer_state_.temperature_state()),
            []() { helix::notify_tr(ToastSeverity::SUCCESS, TR_NOOP("Heaters off")); },
            [](const MoonrakerError& error) {
                helix::notify_error_tr(TR_NOOP("Failed to turn off heaters: {}"), error);
            });
    }

    // Clear material selection since we're cooling down
    selected_material_ = -1;
    lv_subject_set_int(&material_selected_subject_, selected_material_);
    update_preset_buttons_visual();
}

// PUBLIC API

void FilamentPanel::set_temp(int current, int target) {
    // Validate temperature ranges
    helix::ui::temperature::validate_and_clamp_pair(
        current, target, helix::temperature_rules::degrees_to_deci(nozzle_min_temp_),
        helix::temperature_rules::degrees_to_deci(nozzle_max_temp_), "Filament");

    nozzle_current_ = current;
    nozzle_target_ = target;

    update_temp_display();
    update_status();
    update_warning_text();
    update_safety_state();
}

void FilamentPanel::get_temp(int* current, int* target) const {
    if (current)
        *current = nozzle_current_;
    if (target)
        *target = nozzle_target_;
}

void FilamentPanel::set_material(int material_id) {
    if (material_id < 0 || material_id >= kPresetCount) {
        spdlog::error("[{}] Invalid material ID {} (valid: 0-{})", get_name(), material_id,
                      kPresetCount - 1);
        return;
    }

    // What the slot prints at: its branded product, otherwise its material.
    const auto temps = helix::presets::slot_temps(material_id);
    if (!temps) {
        spdlog::error("[{}] Material '{}' not found in database", get_name(),
                      helix::presets::name(material_id));
        return;
    }

    selected_material_ = material_id;
    nozzle_target_ = temps->nozzle;
    bed_target_ = temps->bed;

    // The material's chamber temperature, 0 when it needs none or the printer
    // has no chamber heater.
    chamber_target_ = helix::temperature_rules::degrees_to_deci(
        helix::presets::chamber_request(temps->chamber, printer_state_.temperature_state()));

    lv_subject_set_int(&material_selected_subject_, selected_material_);
    update_preset_buttons_visual();
    update_temp_display();
    update_material_temp_display();
    update_status();

    spdlog::info("[{}] Material set: {} (nozzle={}°C, bed={}°C, chamber={}°C)", get_name(),
                 helix::presets::name(material_id), nozzle_target_, bed_target_, temps->chamber);
}

bool FilamentPanel::is_extrusion_allowed() const {
    // Opt-in override (#978): users whose load/unload macros heat the nozzle
    // themselves — or perform a deliberate cold pull — can bypass the
    // min_extrude_temp gate so the buttons stay active on a cold hotend.
    if (helix::SafetySettingsManager::instance().get_allow_cold_extrude()) {
        return true;
    }
    return helix::ui::temperature::is_extrusion_safe(nozzle_current_, min_extrude_temp_);
}

bool FilamentPanel::filament_change_heats_itself() const {
    AmsBackend* backend = AmsState::instance().get_backend();
    // A refused op sends nothing, so it waits for no heat either.
    const auto self_heats = [backend](const helix::ui::FilamentOpPlan& plan,
                                      StandardMacroSlot slot) {
        return plan.tier == helix::ui::FilamentTier::Refused ||
               helix::ui::preheat_skip_reason(plan, slot, backend) != helix::ui::PreheatSkip::None;
    };
    return self_heats(current_load_plan(), StandardMacroSlot::LoadFilament) &&
           self_heats(current_unload_plan(), StandardMacroSlot::UnloadFilament);
}

bool FilamentPanel::has_known_op_material() const {
    // Load/Unload heat for the selected lane, Purge/Extrude/Retract for the
    // loaded one, and all of them share the warning.
    const int selected = selected_op_slot();
    const int loaded = preheat_slot_for_op(helix::ui::FilamentHeatOp::Purge);
    return helix::ui::preheat_material_for_slot(selected).has_value() &&
           (loaded < 0 || loaded == selected ||
            helix::ui::preheat_material_for_slot(loaded).has_value());
}

int FilamentPanel::preheat_slot_for_op(helix::ui::FilamentHeatOp op) const {
    switch (op) {
    case helix::ui::FilamentHeatOp::Load:
    case helix::ui::FilamentHeatOp::Unload:
        // The slot the operation acts on — the same resolution execute_load() /
        // execute_unload() use, so the temperature can never belong to a
        // different lane than the op.
        return selected_op_slot();
    case helix::ui::FilamentHeatOp::Extrude:
    case helix::ui::FilamentHeatOp::Retract:
    case helix::ui::FilamentHeatOp::Purge: {
        // Not slot-scoped: these push whatever is already in the melt zone, so
        // the loaded lane is the authority, not the dropdown selection.
        AmsBackend* backend = AmsState::instance().get_backend();
        return backend ? backend->get_current_slot() : -1;
    }
    }
    return -1;
}

std::optional<helix::ui::PreheatTarget> FilamentPanel::preset_preheat_material() const {
    // The panel's own tail: only reached when neither the target lane nor an
    // external spool names a material.
    if (selected_material_ < 0 || selected_material_ >= kPresetCount) {
        return std::nullopt;
    }
    // A load heats to what the preset button shows (load_preheat_temp()'s rule).
    const auto temps = helix::presets::slot_temps(selected_material_);
    if (!temps) {
        return std::nullopt;
    }
    return helix::ui::PreheatTarget{temps->nozzle, helix::presets::name(selected_material_)};
}

std::map<std::string, std::string>
FilamentPanel::macro_temp_prefill(helix::ui::FilamentMacroOp op) const {
    const helix::ui::FilamentHeatOp heat_op = helix::ui::heat_op_for(op);
    const int slot = preheat_slot_for_op(heat_op);
    const auto material =
        helix::ui::preheat_material_for_op(heat_op, slot, preset_preheat_material());
    const helix::ui::OpNozzle nozzle = helix::ui::resolve_op_nozzle(
        AmsState::instance().get_backend(), slot, printer_state_, limits_);
    return helix::ui::nozzle_temp_prefill(
        op, nozzle.target_c, material ? std::optional<int>(material->temp_c) : std::nullopt,
        nozzle.floor_c, nozzle.ceiling_c);
}

bool FilamentPanel::cancel_pending_preheat() {
    // A tap while a pickup is on its way withdraws the step waiting on it.
    if (withdraw_pickup_step()) {
        return true;
    }
    auto* heater = helix::ui::get_filament_op_heater();
    return heater && heater->cancel_owned(this);
}

void FilamentPanel::run_after_preheat(helix::ui::FilamentHeatOp op,
                                      void (FilamentPanel::*execute)()) {
    auto* heater = helix::ui::get_filament_op_heater();
    if (!heater) {
        (this->*execute)();
        return;
    }
    helix::ui::PreheatRequest req;
    req.op = op;
    req.log_tag = "[FilamentPanel]";
    req.owner = this;
    req.skip = helix::ui::preheat_skip_reason_unplanned();
    req.slot = preheat_slot_for_op(op);
    req.fallback_material = preset_preheat_material();
    // FilamentPanel is an immortal singleton [L012], so the op may capture it.
    req.run = [this, execute](helix::ui::FilamentOpTicket ticket) {
        op_heat_ticket_ = ticket;
        (this->*execute)();
    };
    heater->run_after_preheat(std::move(req));
}

void FilamentPanel::heat_op_failed() {
    const helix::ui::FilamentOpTicket ticket = op_heat_ticket_;
    op_heat_ticket_ = 0;
    if (auto* heater = helix::ui::get_filament_op_heater()) {
        heater->op_failed(ticket);
    }
}

void FilamentPanel::heat_op_succeeded() {
    const helix::ui::FilamentOpTicket ticket = op_heat_ticket_;
    op_heat_ticket_ = 0;
    if (auto* heater = helix::ui::get_filament_op_heater()) {
        heater->op_succeeded(ticket);
    }
}

void FilamentPanel::set_limits(const SafetyLimits& limits) {
    limits_ = limits;
    const int min_temp = static_cast<int>(limits.min_temperature_celsius);
    const int max_temp = helix::ui::temperature::nozzle_max_temp_c(limits);
    const int min_extrude_temp = helix::ui::temperature::extrusion_floor_c(limits);

    nozzle_min_temp_ = min_temp;
    nozzle_max_temp_ = max_temp;

    // Update min_extrude_temp and safety warning text if changed
    if (min_extrude_temp_ != min_extrude_temp) {
        min_extrude_temp_ = min_extrude_temp;
        update_safety_warning_text();
        spdlog::info("[{}] Min extrusion temp updated: {}°C", get_name(), min_extrude_temp_);
    }

    spdlog::debug("[{}] Nozzle temperature limits updated: {}-{}°C", get_name(), min_temp,
                  max_temp);
}

// POST-PLAN OUTCOME — what execute_load()/execute_unload() do with a plan

namespace helix::ui {

FilamentPanelOutcome panel_load_outcome(const FilamentOpPlan& plan) {
    FilamentPanelOutcome out;
    out.tier = plan.tier;

    switch (plan.tier) {
    case FilamentTier::AmsBackend:
        // Backend load is fire-and-forget: completion is signaled by
        // ams_action_observer_ when AmsAction reaches IDLE or ERROR, and
        // backend_op_active_ gates that observer so it only completes backend
        // ops (never gcode/macro ops).
        out.guard_armed = true;
        out.call = plan.ams_call;
        out.arg = plan.ams_arg;
        break;

    case FilamentTier::Refused:
        switch (plan.refusal) {
        case FilamentRefusal::BypassLoaded:
            // The bypass spool is still across the toolhead switch. That switch
            // sits above the cutter and reads the upstream piece, so no unload
            // gcode can clear it -- only the user's hand. Feeding a
            // lane into it would jam the hotend, so say what to do instead.
            out.toast = lv_tr("Remove the bypass spool from the toolhead first");
            break;
        case FilamentRefusal::BackendRefused:
            out.backend_refusal = plan.backend_refusal;
            break;
        case FilamentRefusal::SelectSlot:
        default:
            out.toast = lv_tr("Select a filament slot to load");
            out.navigate_to_ams = true;
            break;
        }
        break;

    case FilamentTier::Macro:
    case FilamentTier::RawGcode:
        // Tier 2 arms its guard inside run_filament_macro(); tier 3 arms
        // operation_guard_ at the fallback itself. Neither raises a toast here.
        break;
    }
    return out;
}

FilamentPanelOutcome panel_unload_outcome(const FilamentOpPlan& plan, bool backend_present,
                                          int target_slot) {
    FilamentPanelOutcome out;
    out.tier = plan.tier;

    // Nothing reels a bypass spool (or a backend-less printer's spool) back down
    // a lane, so the user has to finish the job by hand. Decided between the plan
    // and the tier switch so it covers every dispatching tier at once and no
    // refusal -- a refused op never completes, so an arm here would sit waiting
    // for the next unrelated toolhead-sensor edge.
    out.arm_manual_pull = plan.tier != FilamentTier::Refused &&
                          unload_needs_manual_pull(backend_present, target_slot);

    switch (plan.tier) {
    case FilamentTier::AmsBackend:
        out.guard_armed = true;
        out.call = plan.ams_call;
        out.arg = plan.ams_arg;
        break;

    case FilamentTier::Refused:
        // NothingLoaded is plan_unload's only refusal, and it never redirects:
        // the panel already knows the slot.
        out.toast = lv_tr("No filament loaded to unload");
        break;

    case FilamentTier::Macro:
    case FilamentTier::RawGcode:
        break;
    }
    return out;
}

} // namespace helix::ui

// FILAMENT SENSOR WARNING HELPERS

helix::ui::FilamentOpPlan FilamentPanel::current_load_plan() const {
    // The three-tier routing (AMS backend → configured macro → raw gcode) lives
    // in plan_load(), the shared answer for every dispatch surface — it also
    // carries the already-mounted guard and the load-vs-swap rule that only
    // AmsOperationSidebar used to apply. Everything the planner needs is read off
    // the backend here; the panel only owns what to *do* with the answer.
    AmsBackend* backend = AmsState::instance().get_backend();
    // Single source of truth: act on the dropdown-selected tool's slot, the same
    // one the button gating uses — never a divergent current_slot read. Resolved
    // before the caps because needs_unload_before_load() is answered per lane.
    const int target_slot = selected_op_slot();

    AmsSystemInfo sys;
    const helix::ui::BackendCaps caps = helix::ui::read_backend_caps(backend, sys, target_slot);
    return helix::ui::plan_live_load(sys, caps, target_slot);
}

void FilamentPanel::run_for_host(StandardMacroSlot slot, lv_obj_t* host,
                                 std::function<bool()> still_allowed) {
    op_host_ = host;
    op_still_allowed_ = std::move(still_allowed);
    if (slot == StandardMacroSlot::LoadFilament) {
        handle_load_button();
    } else if (slot == StandardMacroSlot::UnloadFilament) {
        handle_unload_button();
    } else if (slot == StandardMacroSlot::Purge) {
        handle_purge_button();
    }
}

helix::ui::FilamentOpSurface FilamentPanel::op_surface(FilamentOp op) {
    helix::ui::FilamentOpSurface surface;
    surface.log_tag = "[FilamentPanel]";
    // The user pressed a button on this panel and is looking at it, so a
    // parameter panel belongs on top rather than being suppressed.
    surface.param_policy = helix::ui::ParamPolicy::Prompt;

    surface.on_begin = [this, op](const helix::ui::FilamentOpPlan& plan) {
        // One backend op can home, change tools, heat, feed and wipe, so it gets
        // as long as the backend gives its own G-code.
        begin_operation_guard(plan.tier == helix::ui::FilamentTier::AmsBackend
                                  ? IMoonrakerAPI::kAmsOperationTimeoutMs
                                  : kOperationTimeoutMs);
        // backend_op_active_ gates ams_action_observer_ so it completes ONLY
        // backend ops; a macro or fallback finishes on its own reply instead,
        // and letting the observer claim those would end the guard on an
        // unrelated AmsAction edge.
        backend_op_active_ = plan.tier == helix::ui::FilamentTier::AmsBackend;
        op_in_flight_ = op;
        op_started(op); // on-button spinner replaces the start toast
    };

    surface.on_failed = [this, op](const helix::ui::FilamentOpPlan&, const AmsError&,
                                   bool& /*reported*/) {
        operation_guard_.end();
        backend_op_active_ = false;
        op_in_flight_.reset();
        op_failed(op);
        // reported stays false: the executor raises the AMS-error toast, which
        // is the same one this panel used to raise itself.
    };

    surface.on_async_failed = [this, op](const helix::ui::FilamentOpPlan&) {
        operation_guard_.end();
        op_in_flight_.reset();
        op_failed(op);
    };

    surface.on_async_success = [this, op]() {
        operation_guard_.end();
        op_in_flight_.reset();
        op_succeeded(op);
    };

    surface.macro_prefill = [this](helix::ui::FilamentMacroOp macro_op) {
        return macro_temp_prefill(macro_op);
    };

    surface.preheat_fallback_material = [this]() { return preset_preheat_material(); };
    surface.owner = this;
    // The panel outlives every dispatch, but the user may have left it: a
    // parameter prompt for a load that waited on the nozzle belongs only on the
    // screen it was asked from.
    // A fault dialog covers the panel without joining the navigation stack.
    surface.alive = [this, host = op_host_]() {
        lv_obj_t* screen = host ? host : panel_;
        return screen && helix::nav::is_on_top(screen) &&
               !ModalStack::instance().dialog_for_component("recovery_fault_modal");
    };

    if (op_still_allowed_) {
        surface.before_macro =
            [allowed = op_still_allowed_](helix::SharedCallback<void()> send,
                                          helix::SharedCallback<void(const MoonrakerError&)> fail) {
                if (allowed()) {
                    send();
                } else {
                    fail(no_longer_paused());
                }
            };
    }

    // No guard: FilamentPanel is an immortal singleton [L012], so a macro
    // parameter panel answered arbitrarily later still finds a live panel.
    return surface;
}

void FilamentPanel::execute_load() {
    AmsBackend* backend = AmsState::instance().get_backend();
    const int target_slot = selected_op_slot();

    if (helix::ui::load_is_by_hand(backend, target_slot, printer_state_)) {
        spdlog::info("[{}] No filament system and no load macro: opening the manual load",
                     get_name());
        helix::ui::GuidedLoadModal::show_manual(target_slot);
        return;
    }

    helix::ui::FilamentOpSurface surface = op_surface(FilamentOp::Load);
    // The refusal copy and the slot-picker redirect are this panel's, and only
    // this panel's: the surfaces layered under a live dialog must not navigate
    // out from under it. panel_load_outcome() still owns which is which.
    surface.on_refused = [this](const helix::ui::FilamentOpPlan& refused) {
        const helix::ui::FilamentPanelOutcome outcome = helix::ui::panel_load_outcome(refused);
        spdlog::info("[{}] Load refused ({})", get_name(), static_cast<int>(refused.refusal));
        if (!outcome.backend_refusal.success()) {
            helix::ui::notify_ams_warning(outcome.backend_refusal);
        } else {
            NOTIFY_INFO(fmt::runtime(outcome.toast.c_str()));
        }
        if (outcome.navigate_to_ams) {
            navigate_to_ams_panel();
        }
    };

    if (home_before_load_macro_) {
        home_before_load_macro_ = false;
        // Homing waits until now so it follows any preheat; object-scoped so the
        // macro still goes out if the user leaves the panel during the G28.
        // The host's check runs before the G28, and again before the macro it precedes.
        surface.before_macro = [this, check = surface.before_macro](
                                   helix::SharedCallback<void()> send,
                                   helix::SharedCallback<void(const MoonrakerError&)> fail) {
            if (!check) {
                helix::ensure_homed_then(api_, object_lifetime_, std::move(send), std::move(fail));
                return;
            }
            check(
                [this, check, send, fail]() {
                    helix::ensure_homed_then(
                        api_, object_lifetime_, [check, send, fail]() { check(send, fail); }, fail);
                },
                fail);
        };
    }

    helix::ui::execute_filament_load(backend, target_slot, surface);
}

FilamentPanel::UnloadContext FilamentPanel::current_unload_context() const {
    // When an AMS backend is active, route unload through it so the backend's
    // tool change sequence runs (retract, cut, purge) instead of raw extrusion.
    // plan_unload() gates tier 1 on the backend merely existing — deliberately
    // asymmetric with plan_load(), because bypass unload stays on the backend:
    // AFC calls the user's unload_filament macro itself when bypass is enabled.
    AmsBackend* backend = AmsState::instance().get_backend();
    // Single source of truth: act on the dropdown-selected tool's slot, the same
    // one the button gating uses — never a divergent current_slot read.
    const int slot = selected_op_slot();

    AmsSystemInfo sys;
    if (backend) {
        sys = backend->get_system_info();
    }
    // Only `present` and the unaccounted flag matter to plan_unload; the
    // remaining caps answer the load-vs-swap question, which unload does not
    // ask.
    helix::ui::BackendCaps caps;
    caps.present = backend != nullptr;
    caps.toolhead_unaccounted = backend && backend->toolhead_filament_unaccounted().value_or(false);

    const bool loaded = helix::ui::read_unload_target_loaded(backend, sys, slot);
    return {helix::ui::plan_live_unload(caps, slot, loaded), loaded};
}

helix::ui::FilamentOpPlan FilamentPanel::current_unload_plan() const {
    return current_unload_context().plan;
}

void FilamentPanel::execute_unload() {
    AmsBackend* backend = AmsState::instance().get_backend();
    const int slot = chosen_unload_lane_.value_or(selected_op_slot());
    chosen_unload_lane_.reset();
    // One system-info read for the whole dispatch: the plan, the loaded answer
    // and the manual-pull question are all about the same instant.
    const UnloadContext ctx = current_unload_context();
    const helix::ui::FilamentPanelOutcome outcome =
        helix::ui::panel_unload_outcome(ctx.plan, backend != nullptr, slot);

    // Armed before dispatch so the toolhead sensor's clear edge is already being
    // watched when the retract starts; the op hooks close it out for every tier.
    if (outcome.arm_manual_pull) {
        helix::ui::arm_manual_pull_prompt();
    }

    helix::ui::FilamentOpSurface surface = op_surface(FilamentOp::Unload);
    // An unload the heater ends unrun (refused, withdrawn, replaced) completes
    // nothing that would disarm the prompt armed for it above.
    surface.on_preheat_ended = []() { helix::ui::disarm_manual_pull_prompt(); };
    surface.on_refused = [this](const helix::ui::FilamentOpPlan& refused) {
        const helix::ui::FilamentPanelOutcome refusal =
            helix::ui::panel_unload_outcome(refused, false, -1);
        spdlog::info("[{}] Unload refused — nothing loaded", get_name());
        NOTIFY_WARNING(fmt::runtime(refusal.toast.c_str()));
    };

    helix::ui::execute_filament_unload(backend, slot, ctx.target_loaded, surface);
}

void FilamentPanel::run_filament_macro(const std::string& macro_name, const std::string& op_label,
                                       const MacroParamResult& params) {
    if (!api_) {
        return;
    }

    begin_operation_guard();
    spdlog::info("[{}] Running '{}' ({})", get_name(), macro_name, op_label);

    // Map the op label ("Load"/"Unload"/"Purg") to the triggering button so the
    // on-button spinner/checkmark drives that button. Unknown labels (none today)
    // get no on-button feedback but still run. Only one filament op runs at a time
    // (operation_guard_), so a single in-flight op member is sufficient; the
    // main-thread success/error bodies read it back.
    std::optional<FilamentOp> op;
    if (op_label == "Load") {
        op = FilamentOp::Load;
    } else if (op_label == "Unload") {
        op = FilamentOp::Unload;
    } else if (op_label == "Purg") {
        op = FilamentOp::Purge;
    }
    op_in_flight_ = op;
    if (op) {
        op_started(*op); // on-button spinner replaces the start toast
    }

    std::string gcode = helix::build_macro_gcode(macro_name, params);
    api_->execute_gcode(
        gcode,
        object_lifetime_.bg_cb("FilamentPanel::macro_ok",
                               [this]() {
                                   operation_guard_.end();
                                   heat_op_succeeded();
                                   if (op_in_flight_) {
                                       op_succeeded(*op_in_flight_);
                                   }
                               }),
        object_lifetime_.bg_cb("FilamentPanel::macro_err",
                               [this](const MoonrakerError& error) {
                                   operation_guard_.end();
                                   heat_op_failed();
                                   if (op_in_flight_) {
                                       op_failed(*op_in_flight_);
                                   }
                                   if (error.type == MoonrakerErrorType::TIMEOUT) {
                                       NOTIFY_WARNING(lv_tr(
                                           "Macro may still be running — response timed out"));
                                   } else {
                                       helix::notify_error_tr(TR_NOOP("Macro failed: {}"), error);
                                   }
                               }),
        IMoonrakerAPI::kExtrusionTimeoutMs);
}

void FilamentPanel::show_load_warning() {
    // Close any existing dialog first
    if (load_warning_dialog_) {
        helix::ui::modal_hide(load_warning_dialog_);
        load_warning_dialog_ = nullptr;
    }

    // Every close path drops the stored handle; only the buttons act past that.
    auto drop_handle = [this] { load_warning_dialog_ = nullptr; };
    helix::ui::ConfirmOptions opts;
    opts.on_cancel = [drop_handle] {
        drop_handle();
        spdlog::debug("[FilamentPanel] Load cancelled by user");
    };
    opts.on_dismiss = drop_handle;
    opts.owner_token = object_lifetime_.token();
    load_warning_dialog_ = helix::ui::modal_confirm(
        lv_tr("Filament Detected"),
        lv_tr("The toolhead sensor indicates filament is already loaded. "
              "Proceed with load anyway?"),
        ModalSeverity::Warning, lv_tr("Proceed"),
        [this, drop_handle] {
            drop_handle(); // the dialog closes itself
            execute_load();
        },
        opts);

    if (!load_warning_dialog_) {
        spdlog::error("[{}] Failed to create load warning dialog", get_name());
        return;
    }

    spdlog::debug("[{}] Load warning dialog shown", get_name());
}

void FilamentPanel::show_unload_warning() {
    // Close any existing dialog first
    if (unload_warning_dialog_) {
        helix::ui::modal_hide(unload_warning_dialog_);
        unload_warning_dialog_ = nullptr;
    }

    auto drop_unload_handle = [this] { unload_warning_dialog_ = nullptr; };
    helix::ui::ConfirmOptions opts;
    opts.on_cancel = [drop_unload_handle] {
        drop_unload_handle();
        spdlog::debug("[FilamentPanel] Unload cancelled by user");
    };
    opts.on_dismiss = drop_unload_handle;
    opts.owner_token = object_lifetime_.token();
    unload_warning_dialog_ = helix::ui::modal_confirm(
        lv_tr("No Filament Detected"),
        lv_tr("The toolhead sensor indicates no filament is present. "
              "Proceed with unload anyway?"),
        ModalSeverity::Warning, lv_tr("Proceed"),
        [this, drop_unload_handle] {
            drop_unload_handle(); // the dialog closes itself
            execute_unload();
        },
        opts);

    if (!unload_warning_dialog_) {
        spdlog::error("[{}] Failed to create unload warning dialog", get_name());
        return;
    }

    spdlog::debug("[{}] Unload warning dialog shown", get_name());
}

// GLOBAL INSTANCE (needed by main.cpp)

FilamentPanel& get_global_filament_panel() {
    return helix::lazy_global<FilamentPanel>("FilamentPanel", get_printer_state(), nullptr);
}

void filament_panel_report_unknown_command(const std::string& command) {
    // Does not go through get_global_filament_panel(): the caller is GcodeNarrationRouter on a
    // gcode-response line, and a console message must not be what causes a panel
    // to be constructed.
    if (auto* panel = helix::lazy_global_if_exists<FilamentPanel>()) {
        panel->fail_op_on_unknown_command(command);
    }
}
