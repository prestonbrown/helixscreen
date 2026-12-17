// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_device_operations_overlay.cpp
 * @brief Implementation of AmsDeviceOperationsOverlay (progressive disclosure)
 */

#include "ui_ams_device_operations_overlay.h"

#include "ui_ams_detail.h"
#include "ui_ams_device_section_detail_overlay.h"
#include "ui_ams_lane_pull_out_modal.h"
#if HELIX_HAS_PATH_SENSOR_READOUT
#include "ui_ams_path_sensors_overlay.h"
#endif
#include "ui_ams_recover_state_modal.h"
#if HELIX_HAS_TOOL_MAP_EDITOR
#include "ui_ams_tool_map_overlay.h"
#endif
#if HELIX_HAS_AMS_STATISTICS
#include "ui_ams_statistics_overlay.h"

#include "ams_statistics_source.h"
#include "ams_statistics_view.h"
#endif
#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_settings_toolhead.h"
#include "ui_unit_art.h"
#include "ui_utils.h"

#include "ams_backend.h"
#include "ams_bypass_policy.h"
#include "ams_spool_retention.h"
#include "ams_spoolman_tag_links.h"
#include "ams_state.h"
#include "ams_types.h"
#include "ams_unit_shell.h"
#include "ams_unit_type_menu.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "display_numbering.h"
#include "lvgl.h"
#include "settings_manager.h"
#include "sort_small.h"
#include "system/telemetry_manager.h"
#include "ui/ams_drawing_utils.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix::ui {

// ============================================================================
// DESTRUCTOR
// ============================================================================

AmsDeviceOperationsOverlay::~AmsDeviceOperationsOverlay() {
    // subjects_ tears the subjects down, withdrawing each XML-scope name before
    // the storage it resolves to goes away.
}

// ============================================================================
// INITIALIZATION
// ============================================================================

void AmsDeviceOperationsOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        // System info text (e.g. "System: AFC · v1.2.3")
        UI_MANAGED_SUBJECT_STRING(system_info_subject_, system_info_buf_, "",
                                  "ams_device_ops_system_info", subjects_);

        // Capability subjects
        UI_MANAGED_SUBJECT_INT(supports_bypass_subject_, 0, "ams_device_ops_supports_bypass",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(bypass_override_offered_subject_, 0,
                               "ams_device_ops_bypass_override_offered", subjects_);
        UI_MANAGED_SUBJECT_INT(hw_bypass_sensor_subject_, 0, "ams_device_ops_hw_bypass_sensor",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(supports_auto_heat_subject_, 0, "ams_device_ops_supports_auto_heat",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(has_backend_subject_, 0, "ams_device_ops_has_backend", subjects_);
        UI_MANAGED_SUBJECT_INT(bypass_is_virtual_subject_, 0, "ams_device_ops_bypass_is_virtual",
                               subjects_);

        // Keep-spool-info-on-eject row visibility. Gates on
        // AmsBackend::lane_record_is_only_identity() in update_from_backend().
        UI_MANAGED_SUBJECT_INT(record_only_identity_subject_, 0,
                               "ams_device_ops_record_only_identity", subjects_);

        // Link-spools-from-tags row visibility. Gates on
        // ISpoolmanTagLinks::tags_name_spoolman_spools() in update_from_backend().
        UI_MANAGED_SUBJECT_INT(tags_name_spools_subject_, 0, "ams_device_ops_tags_name_spools",
                               subjects_);

        // The firmware's own spool-retention setting: whether it owns the
        // behavior (ISpoolRetention::firmware_owns_spool_retention()) and its
        // value on every lane (printer_retains_spool_info()). Set in update_from_backend().
        UI_MANAGED_SUBJECT_INT(printer_retains_spool_info_subject_, 0,
                               "ams_device_ops_printer_retains_spool_info", subjects_);
        UI_MANAGED_SUBJECT_INT(firmware_owns_spool_retention_subject_, 0,
                               "ams_device_ops_firmware_owns_spool_retention", subjects_);

        // "Reset Endless Spool" row visibility. Gates on
        // EndlessSpoolCapabilities::editable() in update_from_backend().
        UI_MANAGED_SUBJECT_INT(can_reset_endless_spool_subject_, 0,
                               "ams_device_ops_can_reset_endless_spool", subjects_);
        // "Tool Map" row visibility: AmsToolMapOverlay::can_edit(), set in
        // update_from_backend().
        UI_MANAGED_SUBJECT_INT(can_edit_tool_map_subject_, 0, "ams_device_ops_can_edit_tool_map",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(has_statistics_subject_, 0, "ams_device_ops_has_statistics",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(counters_over_subject_, 0, "ams_device_ops_counters_over",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(counters_over_text_subject_, counters_over_text_buf_, "",
                                  "ams_device_ops_counters_over_text", subjects_);
        UI_MANAGED_SUBJECT_INT(can_abort_subject_, 0, "ams_device_ops_can_abort", subjects_);
        UI_MANAGED_SUBJECT_INT(can_home_subject_, 0, "ams_device_ops_can_home", subjects_);
        UI_MANAGED_SUBJECT_INT(can_recover_subject_, 0, "ams_device_ops_can_recover", subjects_);
        UI_MANAGED_SUBJECT_STRING(path_sensors_summary_subject_, path_sensors_summary_buf_, "",
                                  "ams_path_sensors_summary", subjects_);
        UI_MANAGED_SUBJECT_INT(has_path_sensor_readout_subject_,
                               HELIX_HAS_PATH_SENSOR_READOUT ? 1 : 0,
                               "ams_device_ops_has_path_sensor_readout", subjects_);
        UI_MANAGED_SUBJECT_STRING(details_subject_, details_buf_, "", "ams_device_ops_details",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(has_details_subject_, 0, "ams_device_ops_has_details", subjects_);

        UI_MANAGED_SUBJECT_STRING(unit_type_units_subject_, unit_type_units_buf_, "",
                                  "ams_unit_type_units", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_type_unit_subject_, 0, "ams_unit_type_unit", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_type_many_units_subject_, 0, "ams_unit_type_many_units",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(unit_type_options_subject_, unit_type_options_buf_, "",
                                  "ams_unit_type_options", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_type_selected_subject_, 0, "ams_unit_type_selected", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_type_available_subject_, 0, "ams_unit_type_available",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(unit_colors_available_subject_, 0, "ams_unit_colors_available",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(unit_colors_options_subject_, unit_colors_options_buf_, "",
                                  "ams_unit_colors_options", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_colors_option_subject_, 0, "ams_unit_colors_option", subjects_);
        UI_MANAGED_SUBJECT_COLOR(unit_color_main_subject_, lv_color_black(), "ams_unit_color_main",
                                 subjects_);
        UI_MANAGED_SUBJECT_COLOR(unit_color_accent_subject_, lv_color_black(),
                                 "ams_unit_color_accent", subjects_);
        UI_MANAGED_SUBJECT_COLOR(unit_color_panels_subject_, lv_color_black(),
                                 "ams_unit_color_panels", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_color_drawn_subjects_[0], 0, "ams_unit_color_main_drawn",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(unit_color_drawn_subjects_[1], 0, "ams_unit_color_accent_drawn",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(unit_color_drawn_subjects_[2], 0, "ams_unit_color_panels_drawn",
                               subjects_);
    });
}

namespace {
/// A hold on an overview tile, whose user_data is its unit's index. A hold that opens the
/// unit's colors is not also a tap on the tile.
void unit_tile_long_pressed_cb(lv_event_t* e) {
    const auto unit = event_user_int(e);
    if (unit && open_unit_colors(*unit))
        end_press(e);
}
} // namespace

void AmsDeviceOperationsOverlay::register_callbacks() {
    // The Toolhead settings row binds the summary subject, which has to exist before
    // this page's XML does.
    helix::settings::get_toolhead_settings_overlay().ensure_subjects();
    register_xml_callbacks({
        {"on_ams_device_ops_toolhead_settings",
         [](lv_event_t*) {
             helix::settings::get_toolhead_settings_overlay().show(
                 get_ams_device_operations_overlay().parent_screen_);
         }},
        {"on_ams_device_ops_path_sensors",
         [](lv_event_t*) {
#if HELIX_HAS_PATH_SENSOR_READOUT // its row is hidden without it
             get_ams_path_sensors_overlay().show(
                 get_ams_device_operations_overlay().parent_screen_);
#endif
         }},
        {"on_ams_device_ops_home",
         [](lv_event_t*) {
             AmsBackend* backend = AmsState::instance().get_backend();
             if (!backend) {
                 NOTIFY_WARNING("{}", lv_tr("No Multi-Filament System connected"));
                 return;
             }
             AmsError result = backend->reset();
             if (result.success()) {
                 NOTIFY_INFO("{}", lv_tr("Homing..."));
             } else {
                 helix::ui::notify_ams_error(result, lv_tr("Home failed"));
             }
             get_ams_device_operations_overlay().refresh();
         }},
        {"on_ams_device_ops_recover",
         [](lv_event_t*) {
             AmsBackend* backend = AmsState::instance().get_backend();
             if (!backend) {
                 NOTIFY_WARNING("{}", lv_tr("No Multi-Filament System connected"));
                 return;
             }
             if (AmsRecoverStateModal::show_owned()) {
                 return; // The modal sends the state the user asserts.
             }
             AmsError result = backend->recover();
             if (result.success()) {
                 NOTIFY_INFO("{}", lv_tr("Recovering..."));
             } else {
                 helix::ui::notify_ams_error(result, lv_tr("Recovery failed"));
             }
             get_ams_device_operations_overlay().refresh();
         }},
        {"on_ams_device_ops_abort",
         [](lv_event_t*) {
             abort_ams_operation();
             get_ams_device_operations_overlay().refresh();
         }},
        {"on_ams_device_ops_bypass_toggled",
         [](lv_event_t*) {
             // The switch flips its own CHECKED state before this runs, so the widget
             // is not the authority on intent: the controller reads the backend, the
             // same way the sidebar toggle and the home tile do. It owns the print
             // guard, the hardware-sensor refusal and the unload-first chain.
             get_ams_device_operations_overlay().bypass_toggle_.toggle();

             // Put the switch back where the backend actually is. A refusal, or an
             // armed unload->enable chain that has not settled yet, leaves the widget
             // flipped ahead of reality; sync_from_backend() republishes
             // ams_bypass_active from every backend, and the notify re-applies the
             // binding for the case where that value did NOT change (lv_subject_set_int
             // is a no-op notify-wise when the value is unchanged, which is exactly
             // the refusal case).
             AmsState::instance().sync_from_backend();
             lv_subject_notify(AmsState::instance().get_bypass_active_subject());
         }},
        {"on_ams_endless_spool_toggled",
         [](lv_event_t* e) {
             const bool enable = event_checked(e);
             AmsBackend* backend = AmsState::instance().get_backend();
             AmsError result = backend ? backend->set_endless_spool_enabled(enable)
                                       : AmsErrorHelper::not_supported("Endless Spool");
             if (result.success()) {
                 return; // The backend's next report moves ams_endless_spool_on.
             }
             helix::ui::notify_ams_error(result, lv_tr("Endless Spool change failed"));
             // The switch flipped itself and the refusal left ams_endless_spool_on
             // where it was; an unchanged set does not notify, so the binding is
             // re-applied by hand.
             lv_subject_notify(AmsState::instance().get_endless_spool_on_subject());
         }},
        {"on_ams_always_show_bypass_spool_toggled",
         [](lv_event_t* e) {
             SettingsManager::instance().set_ams_always_show_bypass_spool(event_checked(e));
         }},
        {"on_ams_keep_spool_info_toggled",
         [](lv_event_t* e) {
             SettingsManager::instance().set_ams_keep_spool_info_on_eject(event_checked(e));
         }},
        {"on_ams_firmware_keep_spool_info_toggled",
         [](lv_event_t* e) {
             const bool keep = event_checked(e);
             AmsBackend* backend = AmsState::instance().get_backend();
             auto* retention = backend ? backend->as<helix::ISpoolRetention>() : nullptr;
             AmsError result = retention ? retention->set_firmware_spool_retention(keep)
                               : backend ? AmsErrorHelper::not_supported("Firmware spool retention")
                                         : AmsErrorHelper::not_supported("Keep Spool Info");
             auto& overlay = get_ams_device_operations_overlay();
             if (result.success()) {
                 // The firmware reports the value back on its next status
                 // frame; show what was asked for until then.
                 lv_subject_set_int(&overlay.printer_retains_spool_info_subject_, keep ? 1 : 0);
                 return;
             }
             helix::ui::notify_ams_error(result, lv_tr("Keep Spool Info on Eject"));
             lv_subject_notify(&overlay.printer_retains_spool_info_subject_);
         }},
        {"on_ams_tag_links_spoolman_toggled",
         [](lv_event_t* e) {
             SettingsManager::instance().set_ams_tag_links_spoolman(event_checked(e));
         }},
        {"on_ams_unit_type_unit_changed",
         [](lv_event_t* e) {
             auto* dropdown = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             get_ams_device_operations_overlay().on_unit_type_unit_picked(
                 static_cast<int>(lv_dropdown_get_selected(dropdown)));
         }},
        {"on_ams_unit_type_changed",
         [](lv_event_t* e) {
             auto* dropdown = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             get_ams_device_operations_overlay().on_unit_type_picked(
                 static_cast<int>(lv_dropdown_get_selected(dropdown)));
         }},
        {"on_ams_unit_colors_changed",
         [](lv_event_t* e) {
             auto* dropdown = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             get_ams_device_operations_overlay().on_unit_colors_option_picked(
                 static_cast<int>(lv_dropdown_get_selected(dropdown)));
         }},
        {"on_ams_unit_color_clicked",
         [](lv_event_t* e) {
             // The swatch's index is its region, in UnitColorRegion order.
             const int index = event_user_int(e).value_or(-1);
             if (index >= 0 && index < static_cast<int>(kUnitColorRegions.size()))
                 get_ams_device_operations_overlay().on_unit_color_clicked(
                     kUnitColorRegions[static_cast<size_t>(index)]);
         }},
        {"on_ams_unit_tile_long_pressed", unit_tile_long_pressed_cb},
        {"on_ams_unit_view_long_pressed", ams_detail_view_long_pressed_cb},
        {"on_ams_force_bypass_controls_toggled",
         [](lv_event_t* e) {
             SettingsManager::instance().set_ams_force_bypass_controls(event_checked(e));
             // Both gating subjects are recomputed from the backend rather than from
             // the setting, so neither moves on its own when the override flips.
             // AmsState drives the sidebar toggle and the path node; this overlay
             // drives its own section.
             AmsState::instance().sync_from_backend();
             get_ams_device_operations_overlay().update_from_backend();
         }},
        {"on_ams_tool_map_clicked",
         [](lv_event_t*) {
#if HELIX_HAS_TOOL_MAP_EDITOR // without the editor the row stays hidden
             get_ams_tool_map_overlay().show(get_ams_device_operations_overlay().parent_screen_);
#endif
         }},
        {"on_ams_reset_endless_spool_clicked",
         [](lv_event_t*) {
             // The reset wipes ALL failover config, so it needs a confirmation, not a
             // bare tap. on_confirm re-fetches the backend so it cannot dangle if the
             // panel/backend changed while the dialog was open; the dialog closes
             // itself after the press.
             //
             // Both outcomes are announced. refresh() only re-derives
             // can_reset_endless_spool_subject_ from editable(), which a reset does not
             // change, and this overlay renders no endless-spool assignments at all (the
             // backup arrows live on AmsPanel and are not refreshed from here) - so
             // without a toast, wiping every backup looks exactly like a no-op.
             helix::ui::modal_confirm(
                 lv_tr("Reset Endless Spool?"),
                 lv_tr("This clears every Endless Spool backup. The print will stop on runout "
                       "until you set up Endless Spool again."),
                 ModalSeverity::Warning, lv_tr("Reset"), [] {
                     AmsBackend* b = AmsState::instance().get_backend();
                     if (!b) {
                         return;
                     }
                     AmsError result = b->reset_endless_spool();
                     if (!result.success()) {
                         helix::ui::notify_ams_error(result, lv_tr("Reset Endless Spool failed"));
                     } else {
                         NOTIFY_INFO("{}", lv_tr("Endless Spool backups cleared"));
                     }
                     get_ams_device_operations_overlay().refresh();
                 });
         }},
        {"on_ams_section_clicked",
         [](lv_event_t* e) {
             auto& self = get_ams_device_operations_overlay();
             auto* row = lv_event_get_current_target_obj(e);
             auto index = reinterpret_cast<size_t>(lv_obj_get_user_data(row));
             if (index >= self.cached_sections_.size()) {
                 spdlog::warn("[{}] Invalid section index: {}", self.get_name(), index);
                 return;
             }
             const auto& section = self.cached_sections_[index];
             get_ams_device_section_detail_overlay().show(self.parent_screen_, section.id,
                                                          section.label);
         }},
        {"on_ams_statistics_clicked",
         [](lv_event_t*) {
#if HELIX_HAS_AMS_STATISTICS // without it the row stays hidden
             get_ams_statistics_overlay().show(get_ams_device_operations_overlay().parent_screen_);
#endif
         }},
    });
}

// ============================================================================
// UI CREATION
// ============================================================================

lv_obj_t* AmsDeviceOperationsOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    section_list_container_ =
        helix::ui::find_required(overlay_root_, "section_list_container", get_name());

    action_observer_ = observe<int>(
        AmsState::instance().get_ams_action_subject(), this,
        [](AmsDeviceOperationsOverlay* self, int) { self->update_abort_available(); },
        AmsState::instance().get_subjects_lifetime());
    can_cancel_observer_ = observe<int>(
        AmsState::instance().get_ams_can_cancel_subject(), this,
        [](AmsDeviceOperationsOverlay* self, int) { self->update_abort_available(); },
        AmsState::instance().get_subjects_lifetime());
    hidden_operation_observer_ = observe<int>(
        AmsState::instance().get_ams_hidden_operation_subject(), this,
        [](AmsDeviceOperationsOverlay* self, int) { self->update_abort_available(); },
        AmsState::instance().get_subjects_lifetime());
    revision_observer_ = observe<int>(
        AmsState::instance().get_ams_data_revision_subject(), this,
        [](AmsDeviceOperationsOverlay* self, int) {
            self->update_recovery_available();
            self->update_statistics_row();
        },
        AmsState::instance().get_subjects_lifetime());
    path_sensors_observer_ = observe<int>(
        AmsState::instance().get_path_sensors_version_subject(), this,
        [](AmsDeviceOperationsOverlay* self, int) { self->refresh_path_sensors_summary(); },
        AmsState::instance().get_subjects_lifetime());

    return overlay_root_;
}

void AmsDeviceOperationsOverlay::on_ui_destroyed() {
    section_list_container_ = nullptr;
    action_observer_.reset();
    can_cancel_observer_.reset();
    hidden_operation_observer_.reset();
    revision_observer_.reset();
    path_sensors_observer_.reset();
    // A tree re-created for a layout change is the same open view: the bypass
    // the user was promised still follows the unload.
    if (rebuilding_tree()) {
        return;
    }
    // The user was told the unload leads to bypass, so closing must say it no longer will.
    if (bypass_toggle_.pending_enable()) {
        NOTIFY_INFO("{}", lv_tr("Bypass canceled"));
    }
    bypass_toggle_.cancel_pending();
}

void abort_ams_operation() {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        NOTIFY_WARNING("{}", lv_tr("No Multi-Filament System connected"));
        return;
    }
    // Said first: a backend that reports its own result toasts it from inside
    // cancel(), and that toast must come after this one.
    NOTIFY_INFO("{}", lv_tr("Aborting..."));
    TelemetryManager::instance().notify_filament_op_cancel_requested();
    helix::ui::AmsLanePullOutModal::withdraw_offer();
    AmsError result = backend->cancel();
    if (!result.success()) {
        helix::ui::notify_ams_error(result, lv_tr("Abort failed"));
    }
}

std::vector<DeviceDetailRow> ams_device_detail_rows(const AmsSystemInfo& info) {
    std::vector<DeviceDetailRow> rows;
    for (size_t i = 0; i < info.units.size(); ++i) {
        const AmsUnit& unit = info.units[i];
        if (unit.absent) {
            continue;
        }
        const std::string name = helix::ui::unit_display_name(unit, static_cast<int>(i));
        if (!unit.firmware_version.empty()) {
            rows.push_back(
                {fmt::format(fmt::runtime(lv_tr("{} firmware")), name), unit.firmware_version});
        }
        if (!unit.serial_number.empty()) {
            rows.push_back(
                {fmt::format(fmt::runtime(lv_tr("{} serial")), name), unit.serial_number});
        }
    }
    if (info.toolchange_purge_volume > 0.0f) {
        rows.push_back({lv_tr("Toolchange purge"),
                        fmt::format("{:.0f} mm\xC2\xB3", info.toolchange_purge_volume)});
    }
    if (info.spoolman_mode != SpoolmanMode::OFF) {
        rows.push_back({lv_tr("Spoolman"), lv_tr(spoolman_mode_to_string(info.spoolman_mode))});
    }
    if (info.pending_spool_id >= 0) {
        rows.push_back({lv_tr("Pending spool"), fmt::format("#{}", info.pending_spool_id)});
    }
    return rows;
}

namespace {
/// Set @p subject to @p value, notifying even when it already holds it: a dropdown whose
/// options were just replaced shows their first entry until its value is announced again.
void set_int_and_notify(lv_subject_t* subject, int value) {
    if (lv_subject_get_int(subject) == value) {
        lv_subject_notify(subject);
    } else {
        lv_subject_set_int(subject, value);
    }
}
} // namespace

void AmsDeviceOperationsOverlay::update_unit_type(const AmsSystemInfo* info) {
    if (!subjects_initialized_) {
        return;
    }
    const int units = info ? static_cast<int>(info->units.size()) : 0;
    bool any_choices = false;
    std::string names;
    unit_type_units_.clear();
    for (int i = 0; i < units; ++i) {
        const AmsUnit& unit = info->units[static_cast<size_t>(i)];
        any_choices = any_choices || !tray::unit_shell_choices(unit).empty();
        names += (i ? "\n" : "") + unit_display_name(unit, i);
        unit_type_units_.push_back(ams_unit_identity(unit));
    }
    lv_subject_set_int(&unit_type_available_subject_, any_choices ? 1 : 0);
    lv_subject_set_int(&unit_type_many_units_subject_, units > 1 ? 1 : 0);
    if (!any_choices) {
        unit_type_identity_.clear();
        unit_type_menu_ = {};
        lv_subject_set_int(&unit_colors_available_subject_, 0);
        return;
    }
    // The unit the rows set, by identity: a unit that moved keeps them, one that left gives
    // them to the viewed unit (by its own number, which need not be its position), else the
    // first.
    int pos = -1;
    for (int i = 0; i < units && pos < 0; ++i) {
        if (unit_type_units_[static_cast<size_t>(i)] == unit_type_identity_)
            pos = i;
    }
    const int viewed = AmsState::instance().viewed_unit();
    for (int i = 0; i < units && pos < 0; ++i) {
        if (viewed >= 0 && info->units[static_cast<size_t>(i)].unit_index == viewed)
            pos = i;
    }
    pos = std::max(pos, 0);
    unit_type_identity_ = unit_type_units_[static_cast<size_t>(pos)];

    snprintf(unit_type_units_buf_, sizeof(unit_type_units_buf_), "%s", names.c_str());
    lv_subject_set_string(&unit_type_units_subject_, unit_type_units_buf_);
    set_int_and_notify(&unit_type_unit_subject_, pos);

    const AmsUnit& unit = info->units[static_cast<size_t>(pos)];
    unit_type_menu_ =
        unit_type_menu(unit, SettingsManager::instance().get_ams_unit_drawing(unit_type_identity_),
                       lv_tr("Automatic"));
    snprintf(unit_type_options_buf_, sizeof(unit_type_options_buf_), "%s",
             unit_type_menu_.options.c_str());
    lv_subject_set_string(&unit_type_options_subject_, unit_type_options_buf_);
    set_int_and_notify(&unit_type_selected_subject_, unit_type_menu_.selected);
    update_unit_colors(*info, pos);
}

bool unit_colors_editable(const AmsSystemInfo& info, int unit_index) {
    if (unit_index < 0 || unit_index >= static_cast<int>(info.units.size()))
        return false;
    const bool climate = unit_reports_climate(unit_index);
    const tray::UnitShell* shell = unit_art_shell_for(info, unit_index, climate);
    return shell && shell->color_regions != 0 && unit_art_available(info, unit_index, climate);
}

bool open_unit_colors(int unit_index) {
    const auto info = AmsState::instance().system_info();
    if (!info || !unit_colors_editable(*info, unit_index))
        return false;
    return get_ams_device_operations_overlay().show_unit_colors(
        lv_screen_active(), ams_unit_identity(info->units[static_cast<size_t>(unit_index)]));
}

bool open_device_section(const std::string& section_id, const std::string& focus_action) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return false;
    }
    for (const auto& section : backend->get_device_sections()) {
        if (section.id != section_id) {
            continue;
        }
        auto& overlay = get_ams_device_section_detail_overlay();
        overlay.show(lv_screen_active(), section.id, section.label);
        lv_obj_t* root = overlay.get_root();
        if (lv_obj_t* row = root && !focus_action.empty()
                                ? lv_obj_find_by_name(root, focus_action.c_str())
                                : nullptr) {
            lv_obj_update_layout(root);
            lv_obj_scroll_to_view_recursive(row, LV_ANIM_OFF);
        }
        return true;
    }
    spdlog::warn("[AMS Device Operations] No section '{}' to open", section_id);
    return false;
}

bool AmsDeviceOperationsOverlay::show_unit_colors(lv_obj_t* parent_screen,
                                                  const std::string& identity) {
    spdlog::info("[{}] Opening the colors of {}", get_name(), identity);
    unit_type_identity_ = identity;
    open_on_unit_ = true;
    const bool shown = show(parent_screen);
    open_on_unit_ = false;
    if (!shown)
        return false;
    if (lv_obj_t* rows =
            get_root() ? lv_obj_find_by_name(get_root(), "unit_colors_rows") : nullptr) {
        lv_obj_update_layout(get_root());
        lv_obj_scroll_to_view_recursive(rows, LV_ANIM_OFF);
    }
    return true;
}

void AmsDeviceOperationsOverlay::update_unit_colors(const AmsSystemInfo& info, int pos) {
    const bool colorable = unit_colors_editable(info, pos);
    const tray::UnitShell* shell =
        colorable ? unit_art_shell_for(info, pos, unit_reports_climate(pos)) : nullptr;
    lv_subject_set_int(&unit_colors_available_subject_, colorable ? 1 : 0);
    if (!colorable || unit_type_identity_ != unit_colors_identity_) {
        unit_colors_custom_ = false;
        unit_colors_identity_ = colorable ? unit_type_identity_ : std::string{};
    }
    if (!colorable) {
        unit_colors_picked_ = {};
        unit_colors_baked_ = {};
        return;
    }
    unit_colors_picked_ = SettingsManager::instance().get_ams_unit_colors(unit_type_identity_);
    unit_colors_baked_ =
        UnitColors{shell->color_defaults[0], shell->color_defaults[1], shell->color_defaults[2]};

    snprintf(unit_colors_options_buf_, sizeof(unit_colors_options_buf_), "%s",
             unit_color_options_text().c_str());
    lv_subject_set_string(&unit_colors_options_subject_, unit_colors_options_buf_);
    set_int_and_notify(&unit_colors_option_subject_, unit_colors_custom_
                                                         ? unit_color_option_count() - 1
                                                         : unit_color_option(unit_colors_picked_));

    const UnitColors shown = unit_colors_shown(unit_colors_picked_, unit_colors_baked_);
    lv_subject_set_color(&unit_color_main_subject_, lv_color_hex(shown.main.value_or(0)));
    lv_subject_set_color(&unit_color_accent_subject_, lv_color_hex(shown.accent.value_or(0)));
    lv_subject_set_color(&unit_color_panels_subject_, lv_color_hex(shown.panels.value_or(0)));
    // A region the drawing does not paint has no swatch.
    for (size_t i = 0; i < kUnitColorRegions.size(); ++i)
        lv_subject_set_int(&unit_color_drawn_subjects_[i],
                           unit_color_region_drawn(shell->color_regions, kUnitColorRegions[i]) ? 1
                                                                                               : 0);
}

void AmsDeviceOperationsOverlay::save_unit_colors(const UnitColors& colors) {
    if (unit_type_identity_.empty()) {
        return;
    }
    SettingsManager::instance().set_ams_unit_colors(unit_type_identity_, colors);
    // Every unit picture redraws in the new colors.
    AmsState::instance().bump_slots_version();
    refill_unit_rows();
}

void AmsDeviceOperationsOverlay::on_unit_colors_option_picked(int option) {
    if (const auto colors = unit_colors_for_option(option)) {
        unit_colors_custom_ = false;
        save_unit_colors(*colors);
        return;
    }
    // Custom saves nothing: the swatches are the user's to change from what they show.
    if (option == unit_color_option_count() - 1) {
        unit_colors_custom_ = true;
        set_int_and_notify(&unit_colors_option_subject_, option);
    }
}

void AmsDeviceOperationsOverlay::on_unit_color_clicked(UnitColorRegion region) {
    if (unit_type_identity_.empty()) {
        return;
    }
    const UnitColors shown = unit_colors_shown(unit_colors_picked_, unit_colors_baked_);
    // Resolved against the unit the rows were filled for when the picker opened.
    unit_color_picker_.set_color_callback(
        [this, region, identity = unit_type_identity_](uint32_t rgb, const std::string&) {
            if (identity != unit_type_identity_) {
                return;
            }
            // Done on the color the swatch already showed saves nothing; a region still unset
            // keeps the art's own.
            if (const auto colors =
                    unit_colors_with_pick(unit_colors_picked_, unit_colors_baked_, region, rgb))
                save_unit_colors(*colors);
        });
    unit_color_picker_.show_with_color(lv_screen_active(), shown.get(region).value_or(0));
}

void AmsDeviceOperationsOverlay::on_unit_type_unit_picked(int option) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend || option < 0 || option >= static_cast<int>(unit_type_units_.size())) {
        return;
    }
    // The option names the unit as the dropdown listed it, whatever has moved since.
    unit_type_identity_ = unit_type_units_[static_cast<size_t>(option)];
    const AmsSystemInfo info = backend->get_system_info();
    update_unit_type(&info);
}

void AmsDeviceOperationsOverlay::on_unit_type_picked(int option) {
    if (unit_type_identity_.empty()) {
        return;
    }
    // Resolved against the menu on screen and the unit it was built for, not a fresh reading:
    // units can arrive or reorder while the dropdown is open.
    SettingsManager::instance().set_ams_unit_drawing(
        unit_type_identity_, unit_type_menu_choice(unit_type_menu_, option));
    // Every unit picture redraws from the new pick.
    AmsState::instance().bump_slots_version();
    // The new drawing decides whether the unit has colors to pick.
    refill_unit_rows();
}

void AmsDeviceOperationsOverlay::refill_unit_rows() {
    if (AmsBackend* backend = AmsState::instance().get_backend()) {
        const AmsSystemInfo info = backend->get_system_info();
        update_unit_type(&info);
    }
}

void AmsDeviceOperationsOverlay::refresh() {
    if (!overlay_) {
        return;
    }

    spdlog::debug("[{}] Refreshing from backend", get_name());
    update_from_backend();
    helix::settings::get_toolhead_settings_overlay().refresh_summary();
    refresh_path_sensors_summary();
}

void AmsDeviceOperationsOverlay::refresh_path_sensors_summary() {
#if HELIX_HAS_PATH_SENSOR_READOUT // the Sensors row is hidden without it
    const std::string summary = path_sensors_summary(AmsState::instance().path_sensors());
    if (summary != lv_subject_get_string(&path_sensors_summary_subject_)) {
        lv_subject_set_string(&path_sensors_summary_subject_, summary.c_str());
    }
#endif
}

// ============================================================================
// BACKEND QUERIES
// ============================================================================

void AmsDeviceOperationsOverlay::update_abort_available() {
    if (!subjects_initialized_) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    auto& ams = AmsState::instance();
    const auto action = static_cast<AmsAction>(lv_subject_get_int(ams.get_ams_action_subject()));
    const bool hidden = lv_subject_get_int(ams.get_ams_hidden_operation_subject()) != 0;
    const bool offered = ams_cancel_reach(action, backend && backend->can_cancel_operation(),
                                          hidden) != AmsCancelReach::None;
    lv_subject_set_int(&can_abort_subject_, offered ? 1 : 0);
}

void AmsDeviceOperationsOverlay::update_recovery_available() {
    if (!subjects_initialized_) {
        return;
    }
    // Home sends reset() and Recover recover(); a machine with no command
    // behind either shows the button disabled rather than toasting a refusal.
    AmsBackend* backend = AmsState::instance().get_backend();
    lv_subject_set_int(&can_home_subject_, backend && backend->reset_available() ? 1 : 0);
    lv_subject_set_int(&can_recover_subject_, backend && backend->recover_available() ? 1 : 0);
}

void AmsDeviceOperationsOverlay::update_from_backend() {
    AmsBackend* backend = AmsState::instance().get_backend();

    if (!backend) {
        spdlog::warn("[{}] No backend available", get_name());
        lv_subject_set_int(&has_backend_subject_, 0);
        lv_subject_set_int(&supports_bypass_subject_, 0);
        lv_subject_set_int(&bypass_override_offered_subject_, 0);
        lv_subject_set_int(&hw_bypass_sensor_subject_, 0);
        lv_subject_set_int(&supports_auto_heat_subject_, 0);
        lv_subject_set_int(&bypass_is_virtual_subject_, 0);
        lv_subject_set_int(&record_only_identity_subject_, 0);
        lv_subject_set_int(&tags_name_spools_subject_, 0);
        lv_subject_set_int(&printer_retains_spool_info_subject_, 0);
        lv_subject_set_int(&firmware_owns_spool_retention_subject_, 0);
        lv_subject_set_int(&can_reset_endless_spool_subject_, 0);
        lv_subject_set_int(&can_edit_tool_map_subject_, 0);
        update_statistics_row();
        lv_subject_set_int(&can_abort_subject_, 0);
        lv_subject_set_int(&can_home_subject_, 0);
        lv_subject_set_int(&can_recover_subject_, 0);
        details_buf_[0] = '\0';
        lv_subject_set_string(&details_subject_, details_buf_);
        lv_subject_set_int(&has_details_subject_, 0);
        system_info_buf_[0] = '\0';
        lv_subject_set_string(&system_info_subject_, system_info_buf_);
        update_unit_type(nullptr);

        if (section_list_container_) {
            helix::ui::safe_clean_children(section_list_container_); // [L081]
        }
        cached_sections_.clear();
        return;
    }

    // Has backend
    lv_subject_set_int(&has_backend_subject_, 1);
    update_abort_available();

    // Query capabilities
    auto info = backend->get_system_info();
    update_unit_type(&info);

    // System info line (e.g. "System: AFC · v1.2.3")
    if (info.version.empty() || info.version == "unknown") {
        snprintf(system_info_buf_, sizeof(system_info_buf_), "%s: %s", lv_tr("System"),
                 info.type_name.c_str());
    } else {
        snprintf(system_info_buf_, sizeof(system_info_buf_), "%s: %s · v%s", lv_tr("System"),
                 info.type_name.c_str(), info.version.c_str());
    }
    lv_subject_set_string(&system_info_subject_, system_info_buf_);

    std::string details;
    for (const DeviceDetailRow& row : ams_device_detail_rows(info)) {
        if (!details.empty()) {
            details += '\n';
        }
        details += row.label + ": " + row.value;
    }
    snprintf(details_buf_, sizeof(details_buf_), "%s", details.c_str());
    lv_subject_set_string(&details_subject_, details_buf_);
    lv_subject_set_int(&has_details_subject_, details.empty() ? 0 : 1);

    lv_subject_set_int(&supports_bypass_subject_, helix::bypass_available_for(info) ? 1 : 0);
    lv_subject_set_int(&bypass_override_offered_subject_,
                       helix::bypass_override_offered(info) ? 1 : 0);
    lv_subject_set_int(&hw_bypass_sensor_subject_, info.has_hardware_bypass_sensor ? 1 : 0);

    lv_subject_set_int(&supports_auto_heat_subject_, backend->supports_auto_heat_on_load() ? 1 : 0);

    // The always-show-bypass row is only meaningful where the bypass node
    // hides when disengaged, i.e. where the reported bypass is virtual.
    lv_subject_set_int(&bypass_is_virtual_subject_, backend->bypass_is_virtual() ? 1 : 0);

    // HelixScreen's Keep Spool Info on Eject decides something only where its
    // lane record is a lane's only identity; firmware that holds the spool
    // decides an eject itself.
    lv_subject_set_int(&record_only_identity_subject_,
                       backend->lane_record_is_only_identity() ? 1 : 0);

    // Linking a lane from its tag means something only where a tag can name a
    // Spoolman spool.
    const auto* tag_links = backend->as<helix::ISpoolmanTagLinks>();
    lv_subject_set_int(&tags_name_spools_subject_,
                       tag_links != nullptr && tag_links->tags_name_spoolman_spools() ? 1 : 0);

    // Firmware with its own per-lane retention setting owns Keep Spool Info:
    // the switch shows and writes that setting instead of HelixScreen's.
    const auto* retention = backend->as<helix::ISpoolRetention>();
    lv_subject_set_int(&printer_retains_spool_info_subject_,
                       retention && retention->printer_retains_spool_info() ? 1 : 0);
    lv_subject_set_int(&firmware_owns_spool_retention_subject_,
                       retention && retention->firmware_owns_spool_retention() ? 1 : 0);

    // "Reset Endless Spool" lights up for any backend whose endless-spool
    // mapping the UI may write (editable() = available + not ReadOnly): AFC's
    // per-slot edges, Happy Hare's groups, and the mock. CFS and
    // AD5X IFS are read-only, so the row stays hidden there. The base
    // reset_endless_spool() re-checks this and rejects if it moved, so a
    // stale button that won the race just reports the refusal.
    lv_subject_set_int(&can_reset_endless_spool_subject_,
                       backend->get_endless_spool_capabilities().editable() ? 1 : 0);
#if HELIX_HAS_TOOL_MAP_EDITOR // without the editor the row stays hidden
    lv_subject_set_int(&can_edit_tool_map_subject_, AmsToolMapOverlay::can_edit(*backend) ? 1 : 0);
#endif

    update_recovery_available();
    update_statistics_row();

    // Populate section rows
    populate_section_list();
}

void AmsDeviceOperationsOverlay::update_statistics_row() {
    int has = 0;
    int over = 0;
    std::string over_text;
#if HELIX_HAS_AMS_STATISTICS
    AmsBackend* backend = AmsState::instance().get_backend();
    if (const auto* source = backend ? backend->as<IAmsStatistics>() : nullptr) {
        const AmsStatistics stats = source->get_statistics();
        has = stats.available ? 1 : 0;
        over = counters_over_limit(stats);
        over_text = counters_over_text(over);
    }
#endif
    if (lv_subject_get_int(&has_statistics_subject_) != has) {
        lv_subject_set_int(&has_statistics_subject_, has);
    }
    if (lv_subject_get_int(&counters_over_subject_) != over) {
        lv_subject_set_int(&counters_over_subject_, over);
    }
    if (over_text != lv_subject_get_string(&counters_over_text_subject_)) {
        lv_subject_set_string(&counters_over_text_subject_, over_text.c_str());
    }
}

// ============================================================================
// SECTION LIST
// ============================================================================

void AmsDeviceOperationsOverlay::populate_section_list() {
    if (!section_list_container_) {
        return;
    }

    helix::ui::safe_clean_children(section_list_container_); // [L081]
    cached_sections_.clear();

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }

    cached_sections_ = backend->get_device_sections();

    // Sort by display_order
    helix::sort_small(
        cached_sections_.begin(), cached_sections_.end(),
        [](const auto& a, const auto& b) { return a.display_order < b.display_order; });

    // Only show sections that have actions
    auto all_actions = backend->get_device_actions();

    for (const auto& section : cached_sections_) {
        bool has_actions = std::any_of(all_actions.begin(), all_actions.end(),
                                       [&](const auto& a) { return a.section == section.id; });
        if (has_actions) {
            create_section_row(section_list_container_, section);
        }
    }

    spdlog::debug("[{}] Populated {} section rows", get_name(), cached_sections_.size());
}

void AmsDeviceOperationsOverlay::create_section_row(lv_obj_t* parent,
                                                    const helix::printer::DeviceSection& section) {
    // Reuse the standard setting_action_row XML component
    const char* attrs[] = {"label",
                           lv_tr(section.label.c_str()),
                           "label_tag",
                           section.label.c_str(),
                           "icon",
                           section.icon.c_str(),
                           "description",
                           lv_tr(section.description.c_str()),
                           "description_tag",
                           section.description.c_str(),
                           "callback",
                           "on_ams_section_clicked",
                           nullptr};

    lv_obj_t* row = static_cast<lv_obj_t*>(lv_xml_create(parent, "setting_action_row", attrs));
    if (!row) {
        spdlog::warn("[{}] Failed to create section row for '{}'", get_name(), section.id);
        return;
    }
    // Every row from the XML component is called "action_row", so a section list
    // reads as N identical names and none of them can be addressed from
    // `helix-screen ctl`. Rename to the section id, which is already unique.
    lv_obj_set_name(row, fmt::format("section_row_{}", section.id).c_str());

    // Store section index in user_data for click dispatch
    size_t section_index = 0;
    for (size_t i = 0; i < cached_sections_.size(); i++) {
        if (cached_sections_[i].id == section.id) {
            section_index = i;
            break;
        }
    }
    lv_obj_set_user_data(row, reinterpret_cast<void*>(section_index));
}

} // namespace helix::ui
