// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_printing.cpp
 * @brief Implementation of PrintingSettingsOverlay
 */

#include "ui_settings_printing.h"

#include "ui_ams_device_operations_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_config_restart_offer.h"
#include "ui_emergency_stop.h"
#include "ui_modal.h"
#include "ui_overlay_retraction_settings.h"
#include "ui_overlay_timelapse_settings.h"
#include "ui_settings_machine_limits.h"
#include "ui_settings_macro_buttons.h"
#include "ui_settings_material_temps.h"
#include "ui_settings_material_z_offset.h"
#include "ui_settings_motion.h"
#include "ui_settings_print_cost.h"
#include "ui_settings_toolhead.h"
#include "ui_spoolman_overlay.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "plr_backend.h"
#include "plr_plugin_rpc.h"
#include "post_op_cooldown_manager.h"
#include "printer_detector.h"
#include "printer_plugin_status_state.h"
#include "printer_profile_state.h"
#include "safety_settings_manager.h"
#include "settings_manager.h"
#include "standard_macros.h"
#include "tuning_test_print.h"

#include <spdlog/spdlog.h>

namespace helix::settings {

using helix::ui::event_checked;
using helix::ui::event_selected;

namespace {

/// Ask the plugin whether printer.cfg carries the mesh include, and publish
/// the answer into the row's subject. Asked each time the overlay opens, so
/// a hand edit of printer.cfg is picked up; a failed ask keeps the last
/// answer and the next open asks again.
void query_plr_mesh_include() {
    IMoonrakerAPI* api = get_moonraker_api();
    if (api == nullptr) {
        return;
    }
    if (get_printer_state().plugin_status_state().plugin_feature(
            kPlrFeatureName, kPlrFeatureMinVersion) == PluginFeatureState::Absent) {
        return;
    }
    plr_rpc::request_mesh_include_status(
        *api,
        [](bool present) {
            helix::ui::queue_update(
                "PrintingSettingsOverlay::plr_mesh_include_status", [present]() {
                    get_printer_state().plugin_status_state().set_plr_mesh_include(present);
                });
        },
        [](const MoonrakerError&) {});
}

/// Send the mesh-include action the user confirmed. The reply republishes
/// the row's state and offers the restart; both touch LVGL, and the client
/// delivers on its own thread, so they hop to the main thread.
void apply_plr_mesh_include(bool add) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (api == nullptr) {
        return;
    }
    plr_rpc::mesh_include_action(
        *api, add,
        [](const plr_rpc::MeshIncludeReply& reply) {
            helix::ui::queue_update("PrintingSettingsOverlay::plr_mesh_include_applied", [reply]() {
                get_printer_state().plugin_status_state().set_plr_mesh_include(reply.present);
                // A no-op action (the include appeared between the ask and
                // the confirm) changed nothing, so no restart is owed.
                helix::ui::announce_config_edit(reply.message, reply.restart_required,
                                                reply.changed);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[Settings] Changing the plr mesh include failed: {}", err.message);
            helix::ui::queue_update("PrintingSettingsOverlay::plr_mesh_include_failed", []() {
                ToastManager::instance().show(ToastSeverity::ERROR,
                                              lv_tr("Could not change printer.cfg"), 5000);
            });
        });
}

} // namespace

void apply_filament_auto_cooldown(bool enabled) {
    SettingsManager::instance().set_filament_auto_cooldown(enabled);
    // Turning it off mid-countdown takes effect now, not when the countdown ends.
    if (!enabled) {
        PostOpCooldownManager::instance().cancel();
    }
}

void apply_test_print_confirm_default() {
    const auto entry =
        PrinterDetector::get_test_print(get_printer_state().profile_state().printer_type());
    SafetySettingsManager::instance().default_test_print_require_confirmation(
        entry.confirm.value_or(true));
}

void PrintingSettingsOverlay::register_callbacks() {
    // The Toolhead row's description binds this overlay's summary subject, which has
    // to exist before the page's XML does.
    get_toolhead_settings_overlay().ensure_subjects();
    register_xml_callbacks({
        {"on_toolhead_settings_clicked",
         [](lv_event_t*) {
             get_toolhead_settings_overlay().show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_enclosure_style_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_enclosure_style(
                 static_cast<helix::bed_drying::EnclosureStyle>(event_selected(e)));
         }},
        {"on_build_plate_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_build_plate(
                 static_cast<helix::build_plate::Plate>(event_selected(e)));
         }},
        {"on_warn_other_printer_files_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_warn_other_printer_files(event_checked(e));
         }},
        {"on_machine_limits_clicked",
         [](lv_event_t*) {
             auto& overlay = get_machine_limits_overlay();
             overlay.set_api(get_moonraker_api());
             overlay.show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_motion_settings_clicked", [](lv_event_t*) { show_motion_settings_overlay(); }},
        {"on_ams_settings_clicked",
         [](lv_event_t*) {
             helix::ui::get_ams_device_operations_overlay().show(
                 get_printing_settings_overlay().parent_screen_);
         }},
        {"on_spoolman_settings_clicked",
         [](lv_event_t*) {
             helix::ui::open_spoolman_settings(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_material_temps_clicked",
         [](lv_event_t*) {
             get_material_temps_overlay().show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_print_cost_clicked",
         [](lv_event_t*) {
             get_print_cost_overlay().show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_material_z_offset_clicked",
         [](lv_event_t*) {
             get_material_z_offset_overlay().show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_allow_cold_extrude_changed",
         [](lv_event_t* e) {
             SafetySettingsManager::instance().set_allow_cold_extrude(event_checked(e));
         }},
        {"on_filament_auto_cooldown_changed",
         [](lv_event_t* e) { apply_filament_auto_cooldown(event_checked(e)); }},
        {"on_material_presets_heat_bed_and_chamber_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_material_presets_heat_bed_and_chamber(
                 event_checked(e));
         }},
        {"on_tool_change_confirm_changed",
         [](lv_event_t* e) {
             SafetySettingsManager::instance().set_tool_change_require_confirmation(
                 event_checked(e));
         }},
        {"on_test_print_confirm_changed",
         [](lv_event_t* e) {
             SafetySettingsManager::instance().set_test_print_require_confirmation(
                 event_checked(e));
         }},
        {"on_nozzle_offset_cal_changed",
         [](lv_event_t* e) {
             apply_standard_macro_pick(StandardMacroSlot::NozzleOffsetCal, event_selected(e));
         }},
        {"on_filament_auto_open_editor_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_filament_auto_open_editor(event_checked(e));
         }},
        {"on_number_lanes_from_zero_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_number_lanes_from_zero(event_checked(e));
         }},
        {"on_retraction_row_clicked",
         [](lv_event_t*) {
             get_global_retraction_settings().show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_timelapse_settings_clicked", [](lv_event_t*) { open_timelapse_settings(); }},
        {"on_power_loss_recovery_changed",
         [](lv_event_t* e) {
             IMoonrakerAPI* api = get_moonraker_api();
             if (!api) {
                 return;
             }
             // The plugin's own verdict comes back through the features map,
             // which is also what puts the switch right again after a failure.
             plr_rpc::write_user(
                 *api, event_checked(e), [api]() { plr_rpc::refresh_features(*api); },
                 [api](const MoonrakerError& err) {
                     spdlog::warn("[Settings] Writing plr_user failed: {}", err.message);
                     plr_rpc::refresh_features(*api);
                 });
         }},
        {"on_macro_buttons_clicked",
         [](lv_event_t*) {
             get_macro_buttons_overlay().show(get_printing_settings_overlay().parent_screen_);
         }},
        {"on_plr_mesh_include_add_clicked",
         [](lv_event_t*) {
             helix::ui::modal_confirm(
                 lv_tr("Reload the saved bed mesh?"),
                 lv_tr("HelixScreen adds [include helix-plr/*.cfg] to printer.cfg, so a resume "
                       "reloads the mesh the print started with. A backup is kept beside "
                       "printer.cfg, and Klipper must restart for it to take effect."),
                 ModalSeverity::Warning, lv_tr("Add"), [] { apply_plr_mesh_include(true); });
         }},
        {"on_plr_mesh_include_remove_clicked",
         [](lv_event_t*) {
             helix::ui::modal_confirm(
                 lv_tr("Stop reloading the saved bed mesh?"),
                 lv_tr("HelixScreen removes its [include helix-plr/*.cfg] lines from "
                       "printer.cfg. A backup is kept beside printer.cfg, and Klipper must "
                       "restart for it to take effect. A resume then uses the printer's "
                       "default mesh profile."),
                 ModalSeverity::Warning, lv_tr("Remove"), [] { apply_plr_mesh_include(false); });
         }},
    });

    auto& plugin = get_printer_state().plugin_status_state();
    plr_feature_observer_ = helix::ui::observe<int>(
        plugin.get_plr_feature_state_subject(), this,
        [](PrintingSettingsOverlay*, int state) {
            if (state != static_cast<int>(PluginFeatureState::Absent)) {
                query_plr_mesh_include();
            }
        },
        get_printer_state().get_subjects_lifetime());
}

void PrintingSettingsOverlay::init_subjects() {
    init_macro_choice_subjects();
}

void PrintingSettingsOverlay::on_activate() {
    OverlayBase::on_activate();
    get_toolhead_settings_overlay().refresh_summary();
    query_plr_mesh_include();
    apply_test_print_confirm_default();
    // The nozzle-offset picker lists the printer's macros, which may have changed.
    publish_macro_choices();
}

} // namespace helix::settings
