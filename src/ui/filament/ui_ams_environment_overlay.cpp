// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_environment_overlay.cpp
 * @brief Implementation of AmsEnvironmentOverlay (environment detail + dryer controls)
 */

#include "ui_ams_environment_overlay.h"

#include "ui_ams_detail.h"
#include "ui_ams_zone_overview_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_dryer_halo.h"
#include "ui_dryer_presentation.h"
#include "ui_error_reporting.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_panel_advanced.h"
#include "ui_temperature_utils.h"
#include "ui_unit_art.h"
#include "ui_zone_presentation.h"

#include "ams_backend.h"
#include "ams_dryer.h"
#include "ams_environment_zone.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/temperature_units.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "dryer_text.h"
#include "filament_database.h"
#include "filament_tube_stroker.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "preset_materials.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "standalone_dryer.h"
#include "system/usage_actions.h"
#include "ui/ui_widget_helpers.h"
#include "zone_host.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <optional>

namespace helix::ui {

constexpr int kDefaultDryerTempC = 55;
constexpr int kDefaultDryerDurationMin = 240;

namespace {

// The words this surface gives each fault kind; the raw vendor code never reaches here.
std::string fault_words(const std::vector<HeaterFault>& faults) {
    std::string out;
    for (const HeaterFault fault : faults) {
        const char* word = nullptr;
        switch (fault) {
        case HeaterFault::SensorFault:
            word = lv_tr("Sensor fault");
            break;
        case HeaterFault::Overtemp:
            word = lv_tr("Over-temperature");
            break;
        case HeaterFault::CommsLoss:
            word = lv_tr("Connection lost");
            break;
        case HeaterFault::Other:
            word = lv_tr("Dryer fault");
            break;
        case HeaterFault::None:
            break;
        }
        if (!word) {
            continue;
        }
        if (!out.empty()) {
            out += ", ";
        }
        out += word;
    }
    return out;
}

// A dryer whose owner is gone refuses with no message of its own; the user still gets a line.
void notify_dryer_error(AmsError err, const char* context) {
    if (err.user_msg.empty()) {
        err.user_msg = lv_tr("The dryer did not take the command.");
    }
    helix::ui::notify_ams_error(err, context);
    if (err.result != AmsResult::HELPER_MACROS_REQUIRED) {
        return;
    }
    const int status = lv_subject_get_int(
        get_printer_state().plugin_status_state().get_helix_macros_status_subject());
    if (status == static_cast<int>(HelixMacrosStatus::Outdated)) {
        get_global_advanced_panel().handle_helix_macros_update_clicked();
    } else {
        get_global_advanced_panel().handle_helix_macros_install_clicked();
    }
}

} // namespace

// DESTRUCTOR

AmsEnvironmentOverlay::~AmsEnvironmentOverlay() {
    if (subjects_initialized_ && lv_is_initialized()) {
        subjects_.deinit_all();
    }
}

// INITIALIZATION

std::vector<std::string> AmsEnvironmentOverlay::fallback_comfort_materials() {
    std::vector<std::string> out;
    for (const auto& m : helix::presets::all()) {
        if (!m.empty()) {
            out.push_back(m);
        }
    }
    return out;
}

void AmsEnvironmentOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_STRING(temp_text_subject_, temp_text_buf_, "--",
                                  "ams_env_overlay_temp_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(target_temp_text_subject_, target_temp_text_buf_, "",
                                  "ams_env_overlay_target_temp_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(humidity_text_subject_, humidity_text_buf_, "--",
                                  "ams_env_overlay_humidity_text", subjects_);
        UI_MANAGED_SUBJECT_INT(humidity_subject_, -1, "ams_env_overlay_humidity", subjects_);
        UI_MANAGED_SUBJECT_INT(humidity_visible_subject_, 0, "ams_env_overlay_humidity_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(title_text_subject_, title_text_buf_, "",
                                  "ams_env_overlay_title_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(slots_text_subject_, slots_text_buf_, "",
                                  "ams_env_overlay_slots_text", subjects_);
        UI_MANAGED_SUBJECT_INT(slots_visible_subject_, 0, "ams_env_overlay_slots_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(dryer_visible_subject_, 0, "ams_env_overlay_dryer_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(no_dryer_visible_subject_, 0, "ams_env_overlay_no_dryer_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(humidity_target_visible_subject_, 0,
                               "ams_env_overlay_humidity_target_visible", subjects_);
        UI_MANAGED_SUBJECT_INT(drying_active_subject_, 0, "ams_env_overlay_drying_active",
                               subjects_);
        UI_MANAGED_SUBJECT_STRING(drying_text_subject_, drying_text_buf_, "",
                                  "ams_env_overlay_drying_text", subjects_);
        UI_MANAGED_SUBJECT_INT(drying_progress_subject_, 0, "ams_env_overlay_drying_progress",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(temp_visible_subject_, 1, "ams_env_overlay_temp_visible", subjects_);
        UI_MANAGED_SUBJECT_INT(keep_dry_visible_subject_, 0, "ams_env_overlay_keep_dry_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(keep_dry_on_subject_, 0, "ams_env_overlay_keep_dry_on", subjects_);
        UI_MANAGED_SUBJECT_STRING(keep_dry_label_subject_, keep_dry_label_buf_, lv_tr("Keep dry"),
                                  "ams_env_overlay_keep_dry_label", subjects_);
        UI_MANAGED_SUBJECT_STRING(notice_text_subject_, notice_text_buf_, "",
                                  "ams_env_overlay_notice_text", subjects_);
        UI_MANAGED_SUBJECT_INT(notice_visible_subject_, 0, "ams_env_overlay_notice_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(controls_enabled_subject_, 1, "ams_env_overlay_controls_enabled",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(stop_enabled_subject_, 1, "ams_env_overlay_stop_enabled", subjects_);
        UI_MANAGED_SUBJECT_STRING(unit_logo_subject_, unit_logo_buf_, "",
                                  "ams_env_overlay_unit_logo", subjects_);
        UI_MANAGED_SUBJECT_INT(unit_logo_color_subject_, 0, "ams_env_overlay_unit_logo_color",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(unit_art_visible_subject_, 0, "ams_env_overlay_unit_art_visible",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(unit_logo_visible_subject_, 0, "ams_env_overlay_unit_logo_visible",
                               subjects_);
        // Per-material comfort row subjects (4 rows max)
        for (int i = 0; i < kMaxComfortRows; ++i) {
            char name[48];
            snprintf(name, sizeof(name), "ams_env_comfort_%d_visible", i);
            UI_MANAGED_SUBJECT_INT(comfort_visible_[i], 0, name, subjects_);

            snprintf(name, sizeof(name), "ams_env_comfort_%d_status", i);
            UI_MANAGED_SUBJECT_INT(comfort_status_[i], 0, name, subjects_);

            snprintf(name, sizeof(name), "ams_env_comfort_%d_text", i);
            UI_MANAGED_SUBJECT_STRING(comfort_text_[i], comfort_text_buf_[i], "", name, subjects_);
        }
        UI_MANAGED_SUBJECT_STRING(preset_options_subject_, preset_options_buf_, "",
                                  "ams_env_overlay_preset_options", subjects_);
        UI_MANAGED_SUBJECT_INT(preset_selected_subject_, 0, "ams_env_overlay_preset_selected",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(cycle_edited_subject_, 0, "ams_env_overlay_cycle_edited", subjects_);
        UI_MANAGED_SUBJECT_STRING(hours_label_subject_, hours_label_buf_, lv_tr("Hours"),
                                  "ams_env_overlay_hours_label", subjects_);
        // Zone selector + per-zone temperature ceiling.
        UI_MANAGED_SUBJECT_INT(zone_count_subject_, 0, "env_zone_count", subjects_);
        UI_MANAGED_SUBJECT_INT(zone_state_subject_, 0, "env_zone_state", subjects_);
        UI_MANAGED_SUBJECT_STRING(temp_range_subject_, temp_range_buf_, "", "env_temp_range",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(all_zones_visible_subject_, 0, "env_all_zones_visible", subjects_);
        UI_MANAGED_SUBJECT_STRING(all_zones_text_subject_, all_zones_text_buf_, "",
                                  "env_all_zones_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(queued_banner_subject_, queued_banner_buf_, "",
                                  "env_queued_banner_text", subjects_);
        UI_MANAGED_SUBJECT_INT(dry_gate_count_subject_, 0, "env_dry_gate_count", subjects_);
        UI_MANAGED_SUBJECT_INT(dry_rotate_visible_subject_, 0, "env_dry_rotate_visible", subjects_);
        UI_MANAGED_SUBJECT_INT(dry_rotate_on_subject_, 0, "env_dry_rotate_on", subjects_);
        UI_MANAGED_SUBJECT_STRING(dry_rotate_label_subject_, dry_rotate_label_buf_,
                                  lv_tr("Rotate Spool(s)"), "env_dry_rotate_label", subjects_);
    });
}

void AmsEnvironmentOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_ams_env_start_stop_clicked",
         [](lv_event_t*) { get_ams_environment_overlay().handle_start_stop(); }},
        {"on_ams_env_apply_clicked",
         [](lv_event_t*) { get_ams_environment_overlay().handle_apply(); }},
        {"on_ams_env_keep_dry_clicked",
         [](lv_event_t*) {
             auto& self = get_ams_environment_overlay();
             self.handle_keep_dry(lv_subject_get_int(&self.keep_dry_on_subject_) == 0);
         }},
        {"on_ams_env_keep_dry_info_clicked",
         [](lv_event_t*) {
             modal_alert(lv_tr("Keep dry"),
                         lv_tr("Starts drying on its own when the box gets humid"));
         }},
        {"on_ams_env_preset_changed",
         [](lv_event_t* e) {
             auto& self = get_ams_environment_overlay();
             const int selected =
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_target_obj(e)));
             spdlog::debug("[AmsEnvironmentOverlay] Preset selected: {}", selected);
             // Before a start, picking a preset by hand hands the fields back to the
             // preset machinery. During a cycle it is an edit like any other, which
             // keeps the refresh from walking it back to the running values.
             self.dryer_inputs_edited_ = lv_subject_get_int(&self.drying_active_subject_) != 0;
             self.apply_preset(selected);
             self.publish_cycle_edited();
         }},
        // The XML event_cb path always hands user_data through as a heap-owned string
        // (lv_obj_xml_event_cb_apply lv_strdup's it), not an encoded integer.
        {"on_zone_tab_clicked",
         [](lv_event_t* e) {
             if (const char* ud = static_cast<const char*>(lv_event_get_user_data(e))) {
                 get_ams_environment_overlay().select_zone(static_cast<size_t>(atoi(ud)));
             }
         }},
        {"on_env_dry_gate_clicked",
         [](lv_event_t* e) {
             if (const char* ud = static_cast<const char*>(lv_event_get_user_data(e))) {
                 get_ams_environment_overlay().toggle_dry_gate(static_cast<size_t>(atoi(ud)));
             }
         }},
        {"on_ams_env_art_frame_resized",
         [](lv_event_t*) { get_ams_environment_overlay().refit_art(); }},
        {"on_ams_env_art_clicked",
         [](lv_event_t*) { get_ams_environment_overlay().handle_art_clicked(); }},
        {"on_env_dry_rotate_clicked",
         [](lv_event_t*) { get_ams_environment_overlay().toggle_dry_rotate(); }},
        {"on_all_zones_clicked",
         [](lv_event_t*) {
             auto& overlay = get_ams_environment_overlay();
             // Pop this overlay off the stack before pushing the list. Left in place, a
             // later row click's show_zone() finds this singleton already in the stack
             // and NavigationManager ignores the push as a duplicate, so the row tap
             // would silently do nothing.
             if (helix::nav::is_on_top(overlay.get_root())) {
                 helix::nav::go_back();
             }
             get_ams_zone_overview_overlay().show(lv_screen_active(), all_environment_zones());
         }},
        {"on_ams_env_temp_clicked",
         [](lv_event_t*) {
             get_ams_environment_overlay().show_dryer_keypad(DryerField::Temperature);
         }},
        {"on_ams_env_duration_clicked",
         [](lv_event_t*) {
             get_ams_environment_overlay().show_dryer_keypad(DryerField::Duration);
         }},
        {"on_ams_env_humidity_target_clicked",
         [](lv_event_t*) {
             get_ams_environment_overlay().show_dryer_keypad(DryerField::HumidityTarget);
         }},
    });

    // Both components must be registered before ams_environment_overlay.xml is parsed:
    // its zone strip's <repeat> instantiates <zone_tab>, which has to already be a known
    // component name at that point. The overlay registers itself too, so it is safe to
    // open directly (e.g. CLI --ams-environment) without first visiting the AMS panel.
    if (!lv_xml_component_get_scope("zone_tab")) {
        lv_xml_register_component_from_file(
            helix::asset_component_uri("ui_xml/components/zone_tab.xml").c_str());
    }
    if (!lv_xml_component_get_scope("ams_environment_overlay")) {
        lv_xml_register_component_from_file(
            helix::asset_component_uri("ui_xml/ams_environment_overlay.xml").c_str());
    }
}

// UI CREATION

lv_obj_t* AmsEnvironmentOverlay::create(lv_obj_t* parent) {
    // The tab <repeat> starts empty: on_ui_destroyed() released the pools a stale
    // count would bind new tabs to. before_show() publishes the real count.
    lv_subject_set_int(&zone_count_subject_, 0);
    lv_subject_set_int(&dry_gate_count_subject_, 0);
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    temp_input_ = helix::ui::find_required(overlay_root_, "temp_input", get_name());
    duration_input_ = helix::ui::find_required(overlay_root_, "duration_input", get_name());
    humidity_target_input_ =
        helix::ui::find_required(overlay_root_, "humidity_target_input", get_name());
    dryer_halo_.attach(lv_obj_find_by_name(overlay_root_, "dryer_halo"),
                       lv_obj_find_by_name(overlay_root_, "unit_art_picture"));

    // These fields are filled by the numeric keypad, so they opt out of the software
    // keyboard <text_input> gives every textarea by default. Without this a tap raises
    // both at once.
    KeyboardManager::instance().unregister_textarea(temp_input_);
    KeyboardManager::instance().unregister_textarea(duration_input_);
    KeyboardManager::instance().unregister_textarea(humidity_target_input_);

    return overlay_root_;
}

// SHOW / REFRESH

void AmsEnvironmentOverlay::show_zone(lv_obj_t* parent_screen,
                                      std::vector<helix::printer::EnvironmentZone> zones,
                                      size_t selected, bool with_selector, int scope_unit,
                                      helix::printer::ZoneHostKind scope_host) {
    zones_ = std::move(zones);
    scope_unit_ = scope_unit;
    scope_host_ = scope_host;
    selected_zone_ = zones_.empty() ? 0 : std::min(selected, zones_.size() - 1);
    with_selector_ =
        with_selector && zones_.size() > 1 && zones_.size() <= helix::printer::kMaxZoneTabs;
    deselected_dry_gates_.clear();
    dry_rotate_ = false;
    show(parent_screen);
}

void AmsEnvironmentOverlay::before_show() {
    reset_dryer_inputs();
    rebuild_tabs();
    publish_selected_zone();
}

void AmsEnvironmentOverlay::reset_dryer_inputs() {
    dryer_inputs_edited_ = false;
    // A cycle already running when the page opens counts as starting now, so the
    // fields show it.
    cycle_was_active_ = false;
    // What shows when no loaded material picks a preset.
    if (temp_input_) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(kDefaultDryerTempC));
        lv_textarea_set_text(temp_input_, buf);
    }
    if (duration_input_) {
        lv_textarea_set_text(duration_input_,
                             format_duration_hours(kDefaultDryerDurationMin).c_str());
    }
    // Blank leaves the target to the printer's own default; a chosen target applies to
    // one start only.
    if (humidity_target_input_) {
        lv_textarea_set_text(humidity_target_input_, "");
    }
}

void AmsEnvironmentOverlay::on_dryer_keypad_confirmed(float value, void* user_data) {
    auto* self = static_cast<AmsEnvironmentOverlay*>(user_data);
    if (!self) {
        return;
    }
    self->apply_dryer_keypad_value(self->keypad_field_, value);
}

void AmsEnvironmentOverlay::publish_humidity_target_placeholder(const DryerInfo& dryer) {
    if (!humidity_target_input_) {
        return;
    }
    // Blank sends no target, so the field shows the one the dryer applies instead.
    char buf[16];
    if (dryer.default_humidity_target) {
        snprintf(buf, sizeof(buf), "%.0f%%", *dryer.default_humidity_target);
    } else {
        snprintf(buf, sizeof(buf), "%s", lv_tr("auto"));
    }
    // DECLARATIVE_OK: the XML engine has no placeholder binding. The XML's
    // placeholder_tag carries the same fallback through a language change, and every
    // publish re-asserts the dryer's own default.
    lv_textarea_set_placeholder_text(humidity_target_input_, buf);
}

lv_obj_t* AmsEnvironmentOverlay::dryer_input(DryerField field) const {
    switch (field) {
    case DryerField::Temperature:
        return temp_input_;
    case DryerField::Duration:
        return duration_input_;
    case DryerField::HumidityTarget:
        return humidity_target_input_;
    }
    return nullptr;
}

void AmsEnvironmentOverlay::show_dryer_keypad(DryerField field) {
    if (zones_.empty()) {
        return;
    }
    const DryerInfo& dryer = zones_[selected_zone_].dryer;
    if (!dryer.supported) {
        return;
    }
    if (field == DryerField::HumidityTarget && !dryer.supports_humidity_target) {
        return;
    }

    lv_obj_t* input = dryer_input(field);
    if (!input) {
        return;
    }

    // Seed from what the field already shows, so an abandoned keypad leaves the value
    // it opened on rather than a default.
    const char* shown = lv_textarea_get_text(input);
    float initial = (shown && shown[0]) ? static_cast<float>(atoi(shown)) : 0.0f;
    if (field == DryerField::Temperature) {
        // The field holds the display unit; the keypad takes Celsius.
        initial = static_cast<float>(helix::units::display_temp_to_celsius(initial));
    }
    if (field == DryerField::Duration) {
        // To the two places the field shows, so the keypad opens on the same number.
        initial = std::round(static_cast<float>(parse_duration_hours(shown).value_or(0)) * 100.0f /
                             60.0f) /
                  100.0f;
    }

    keypad_field_ = field;

    // The keypad clamps to this range itself, which is the same range Start Drying
    // clamps to. Bounding the entry means the field cannot show a number the
    // command would silently replace. A humidity target of 0 clears the field.
    // Duration is entered in hours, to two places, and sent in minutes.
    float min_value =
        std::ceil(static_cast<float>(dryer.clamp_duration(1)) * 100.0f / 60.0f) / 100.0f;
    float max_value = static_cast<float>(dryer.max_duration_min) / 60.0f;
    const char* title = lv_tr("Hours");
    const char* unit = "h";
    bool allow_decimal = true;
    std::optional<float> default_value;
    switch (field) {
    case DryerField::Temperature:
        allow_decimal = false;
        min_value = dryer.min_temp_c;
        max_value = dryer.max_temp_c;
        title = lv_tr("Temperature");
        unit = "";
        break;
    case DryerField::Duration:
        break;
    case DryerField::HumidityTarget:
        allow_decimal = false;
        min_value = 0.0f;
        max_value = DryerInfo::kMaxHumidityTargetPct;
        title = lv_tr("Target humidity");
        unit = "%";
        default_value = dryer.default_humidity_target;
        break;
    }

    ui_keypad_config_t config = {.initial_value = initial,
                                 .min_value = min_value,
                                 .max_value = max_value,
                                 .title_label = title,
                                 .unit_label = unit,
                                 .allow_decimal = allow_decimal,
                                 .allow_negative = false,
                                 .callback = on_dryer_keypad_confirmed,
                                 .user_data = this,
                                 .temperature = field == DryerField::Temperature};
    config.default_value = default_value;

    ui_keypad_show(&config);
}

void AmsEnvironmentOverlay::apply_dryer_keypad_value(DryerField field, float value) {
    lv_obj_t* input = dryer_input(field);
    if (!input) {
        return;
    }
    char buf[16] = "";
    if (field == DryerField::Duration) {
        snprintf(buf, sizeof(buf), "%s",
                 format_duration_hours(static_cast<int>(std::lround(value * 60.0f))).c_str());
    } else if (field == DryerField::Temperature) {
        snprintf(buf, sizeof(buf), "%d", helix::units::to_display_temp_whole(value));
    } else if (field != DryerField::HumidityTarget || value > 0.0f) {
        snprintf(buf, sizeof(buf), "%d", static_cast<int>(value));
    }
    lv_textarea_set_text(input, buf);
    dryer_inputs_edited_ = true;
    publish_cycle_edited();
}

void AmsEnvironmentOverlay::select_zone(size_t index) {
    if (index >= zones_.size() || index == selected_zone_) {
        return;
    }
    selected_zone_ = index;
    // Only the values change. The widget tree stays exactly as it was built.
    rebuild_tabs();
    publish_selected_zone();
    if (is_visible()) {
        follow_lanes_for_shown_zone();
    }
}

void AmsEnvironmentOverlay::follow_lanes_for_shown_zone() {
    lanes_observer_.reset();
    // A dryer place that follows a lane shows what the lane holds now.
    auto& ams = AmsState::instance();
    if (shown_zone_is_filament_system() || !ams.are_subjects_initialized()) {
        return;
    }
    lanes_observer_ = helix::ui::observe<int>(
        ams.get_slots_version_subject(), this,
        [](AmsEnvironmentOverlay* self, int) {
            if (self->is_visible() &&
                helix::standalone_dryer::any_assigned(self->spool_places_.positions()))
                self->refit_art_now();
        },
        ams.get_subjects_lifetime());
}

size_t AmsEnvironmentOverlay::zone_count() const {
    return with_selector_ ? zones_.size() : 0;
}

IZoneHost* AmsEnvironmentOverlay::shown_host() const {
    return zones_.empty() ? nullptr : zone_host_of(zones_[selected_zone_]);
}

bool AmsEnvironmentOverlay::shown_zone_is_filament_system() const {
    const auto kind = zones_.empty() ? scope_host_ : zones_[selected_zone_].host;
    return kind == helix::printer::ZoneHostKind::FilamentSystem;
}

int AmsEnvironmentOverlay::acting_unit_index() const {
    if (!zones_.empty() && zones_[selected_zone_].unit_index >= 0) {
        return zones_[selected_zone_].unit_index;
    }
    return -1;
}

void AmsEnvironmentOverlay::toggle_dry_gate(size_t index) {
    if (index >= dry_gates_.size()) {
        return;
    }
    const int gate = dry_gates_[index];
    const auto it = std::find(deselected_dry_gates_.begin(), deselected_dry_gates_.end(), gate);
    if (it != deselected_dry_gates_.end()) {
        deselected_dry_gates_.erase(it);
    } else if (deselected_dry_gates_.size() + 1 < dry_gates_.size()) {
        deselected_dry_gates_.push_back(gate);
    }
    publish_dry_gates();
}

void AmsEnvironmentOverlay::toggle_dry_rotate() {
    dry_rotate_ = !dry_rotate_;
    publish_dry_gates();
}

std::vector<int> AmsEnvironmentOverlay::selected_dry_gates() const {
    std::vector<int> selected;
    for (int gate : dry_gates_) {
        if (std::find(deselected_dry_gates_.begin(), deselected_dry_gates_.end(), gate) ==
            deselected_dry_gates_.end()) {
            selected.push_back(gate);
        }
    }
    if (selected.size() == dry_gates_.size()) {
        selected.clear();
    }
    return selected;
}

void AmsEnvironmentOverlay::publish_dry_gates() {
    IZoneHost* const host = shown_host();
    AmsBackend* const backend = AmsState::instance().get_backend();
    const int unit = acting_unit_index();
    const DryerInfo dryer = (host && unit >= 0) ? host->dryer_info(unit) : DryerInfo{};

    // One chip per heated gate on the unit.
    dry_gates_.clear();
    if (dryer.supported && dryer.supports_gate_selection) {
        for (const auto& z : host->environment_zones(unit)) {
            if (z.dryer.supported) {
                dry_gates_.insert(dry_gates_.end(), z.gates.begin(), z.gates.end());
            }
        }
        std::sort(dry_gates_.begin(), dry_gates_.end());
        dry_gates_.erase(std::unique(dry_gates_.begin(), dry_gates_.end()), dry_gates_.end());
    }
    // A gate no longer offered (another unit's, after a zone switch) is not a choice.
    deselected_dry_gates_.erase(
        std::remove_if(deselected_dry_gates_.begin(), deselected_dry_gates_.end(),
                       [this](int gate) {
                           return std::find(dry_gates_.begin(), dry_gates_.end(), gate) ==
                                  dry_gates_.end();
                       }),
        deselected_dry_gates_.end());

    const size_t n = dry_gates_.size();
    dry_gate_label_pool_.ensure_size(n);
    dry_gate_selected_pool_.ensure_size(n);
    for (size_t i = 0; i < n; ++i) {
        const int gate = dry_gates_[i];
        const bool selected = std::find(deselected_dry_gates_.begin(), deselected_dry_gates_.end(),
                                        gate) == deselected_dry_gates_.end();
        dry_gate_label_pool_.set_string(
            i, lane_label(backend ? backend->lane_noun() : active_lane_noun(), gate));
        dry_gate_selected_pool_.set_int(i, selected ? 1 : 0);
    }
    if (lv_subject_get_int(&dry_gate_count_subject_) != static_cast<int>(n)) {
        lv_subject_set_int(&dry_gate_count_subject_, static_cast<int>(n));
    }

    snprintf(dry_rotate_label_buf_, sizeof(dry_rotate_label_buf_), "%s", lv_tr("Rotate Spool(s)"));
    lv_subject_set_string(&dry_rotate_label_subject_, dry_rotate_label_buf_);
    snprintf(keep_dry_label_buf_, sizeof(keep_dry_label_buf_), "%s", lv_tr("Keep dry"));
    lv_subject_set_string(&keep_dry_label_subject_, keep_dry_label_buf_);
    // A dryer that picks its gates rotates the picked ones; one shared heater
    // rotates every empty gate, so Rotate stands alone there.
    const bool rotate_offered =
        dryer.supports_rotation && (n > 0 || (dryer.supported && !dryer.supports_gate_selection));
    lv_subject_set_int(&dry_rotate_visible_subject_, rotate_offered ? 1 : 0);
    lv_subject_set_int(&dry_rotate_on_subject_, rotate_offered && dry_rotate_ ? 1 : 0);
}

void AmsEnvironmentOverlay::rebuild_tabs() {
    const size_t n = zone_count();
    tab_label_pool_.ensure_size(n);
    tab_state_pool_.ensure_size(n);
    tab_active_pool_.ensure_size(n);

    AmsBackend* backend = AmsState::instance().get_backend();
    const auto info = backend ? AmsState::instance().system_info() : nullptr;
    const std::string type_name = info ? info->type_name : std::string{};
    const LaneNoun slot_noun = backend ? backend->lane_noun() : active_lane_noun();

    for (size_t i = 0; i < n; ++i) {
        tab_label_pool_.set_string(
            i, zone_display_label(zones_[i], lv_tr("Unit"), slot_noun, type_name));
        tab_state_pool_.set_int(i, static_cast<int>(zones_[i].state));
        tab_active_pool_.set_int(i, i == selected_zone_ ? 1 : 0);
    }

    lv_subject_set_int(&zone_count_subject_, static_cast<int>(n));
}

void AmsEnvironmentOverlay::refresh() {
    if (!overlay_) {
        return;
    }

    spdlog::debug("[{}] Refreshing from backend", get_name());
    update_from_backend();
}

// LIFECYCLE

void AmsEnvironmentOverlay::on_activate() {
    OverlayBase::on_activate();

    // Keep the readouts live while the overlay is open. Environment temperature/
    // humidity and dryer state do NOT bump AmsState's slots_version (that tracks
    // slot data only), so observe the per-unit environment indicator text subjects
    // and the system dryer subjects directly; each re-pulls via refresh() on change.
    // update_from_backend() only writes subject strings/ints — no synchronous widget
    // deletion — so running it inside the deferred observer callbacks is safe.
    using helix::ui::observe;
    auto& ams = AmsState::instance();

    auto refresh_if_visible = [](AmsEnvironmentOverlay* self) {
        if (self->is_visible()) {
            self->refresh();
        }
    };

    // A standalone zone's unit_index is a registry handle: it must never index AmsState's
    // per-unit subjects, so a standalone screen watches the registry alone.
    const bool filament_system = shown_zone_is_filament_system();

    // A unit past the per-unit subjects is the one the overview's unit view shows, and the
    // env chip there mirrors it.
    const int unit = acting_unit_index();
    lv_subject_t* temp_subject = nullptr;
    lv_subject_t* humidity_subject = nullptr;
    if (filament_system) {
        temp_subject = ams.get_env_ind_temp_text_subject(unit);
        if (!temp_subject)
            temp_subject = ams.get_env_ind_detail_temp_text_subject();
        humidity_subject = ams.get_env_ind_humidity_text_subject(unit);
        if (!humidity_subject)
            humidity_subject = ams.get_env_ind_detail_humidity_text_subject();
    }

    if (auto* s = temp_subject) {
        env_temp_observer_ = observe<const char*>(
            s, this,
            [refresh_if_visible](AmsEnvironmentOverlay* self, const char*) {
                refresh_if_visible(self);
            },
            ams.get_subjects_lifetime());
    }
    if (auto* s = humidity_subject) {
        env_humidity_observer_ = observe<const char*>(
            s, this,
            [refresh_if_visible](AmsEnvironmentOverlay* self, const char*) {
                refresh_if_visible(self);
            },
            ams.get_subjects_lifetime());
    }
    if (auto* s = filament_system ? ams.get_dryer_active_subject() : nullptr) {
        dryer_active_observer_ = observe<int>(
            s, this,
            [refresh_if_visible](AmsEnvironmentOverlay* self, int) { refresh_if_visible(self); },
            ams.get_subjects_lifetime());
    }
    if (auto* s = filament_system ? ams.get_dryer_current_temp_subject() : nullptr) {
        dryer_temp_observer_ = observe<int>(
            s, this,
            [refresh_if_visible](AmsEnvironmentOverlay* self, int) { refresh_if_visible(self); },
            ams.get_subjects_lifetime());
    }
    // Standalone dryers report through the registry, which bumps one coalesced version.
    auto& registry = standalone_dryer::StandaloneDryerRegistry::instance();
    registry_observer_ = observe<int>(
        registry.version_subject(), this,
        [refresh_if_visible](AmsEnvironmentOverlay* self, int) { refresh_if_visible(self); },
        registry.subjects_lifetime());
    follow_lanes_for_shown_zone();

    // Pull current state immediately on activation.
    refresh();

    spdlog::trace("[{}] Activated", get_name());
}

void AmsEnvironmentOverlay::on_deactivating(DeactivateReason) {
    env_temp_observer_.reset();
    env_humidity_observer_.reset();
    dryer_active_observer_.reset();
    dryer_temp_observer_.reset();
    registry_observer_.reset();
    lanes_observer_.reset();
    spool_places_.close();
    dryer_halo_.update(DryerHalo::Phase::Off, false);

    spdlog::debug("[{}] Deactivated", get_name());
}

void AmsEnvironmentOverlay::on_ui_destroyed() {
    // select_zone() and a confirmed keypad still write the dryer inputs while closed.
    dryer_halo_.detach();
    temp_input_ = nullptr;
    duration_input_ = nullptr;
    humidity_target_input_ = nullptr;
    tab_label_pool_.reclaim();
    tab_state_pool_.reclaim();
    tab_active_pool_.reclaim();
    dry_gate_label_pool_.reclaim();
    dry_gate_selected_pool_.reclaim();
}

// BACKEND QUERIES

void AmsEnvironmentOverlay::update_from_backend() {
    if (zones_.empty()) {
        // Nothing to re-match against: an empty scope, or a refresh() before any
        // show_zone(). Pull what the scope reports, so a unit with no zones stays
        // empty rather than filling with every other unit's.
        if (IZoneHost* const host = zone_host(scope_host_)) {
            zones_ = host->environment_zones(scope_unit_);
        }
    } else {
        // Keep the set the caller chose and refresh its values in place. Re-deriving
        // by a single unit would narrow a multi-unit set to one, and on_activate() calls
        // refresh() in the tick the overlay opens. Zone ids are stable across polls,
        // so a full fetch re-matches by id. A filament-system zone that has gone away
        // keeps its last values rather than shifting the view under whoever is looking
        // at it; a standalone one reads as an offline dryer, since its owner (a plugin)
        // may have stopped while a cycle still runs on the device.
        const auto fresh = all_environment_zones();
        for (auto& z : zones_) {
            const auto it = std::find_if(
                fresh.begin(), fresh.end(),
                [&z](const helix::printer::EnvironmentZone& f) { return f.id == z.id; });
            if (it != fresh.end()) {
                z = *it;
            } else if (z.host == helix::printer::ZoneHostKind::Standalone) {
                z.dryer.offline = true;
                // Zone ids read "sd/<owner>/...": only a plugin's dryers stop with the plugin.
                z.setup_hint =
                    z.id.rfind("sd/plugin:", 0) == 0
                        ? lv_tr("The plugin that drives this dryer stopped. A cycle already "
                                "running continues on the dryer.")
                        : lv_tr("The dryer is no longer reported by the printer.");
            }
        }
    }
    publish_selected_zone();
}

void AmsEnvironmentOverlay::publish_selected_zone() {
    if (zones_.empty()) {
        spdlog::warn("[{}] No zone available", get_name());
        snprintf(title_text_buf_, sizeof(title_text_buf_), "%s",
                 lv_tr("No Multi-Filament System connected"));
        lv_subject_set_string(&title_text_subject_, title_text_buf_);
        lv_subject_set_int(&dryer_visible_subject_, 0);
        lv_subject_set_int(&no_dryer_visible_subject_, 1);
        lv_subject_set_int(&humidity_target_visible_subject_, 0);
        lv_subject_set_int(&drying_active_subject_, 0);
        dryer_halo_.update(DryerHalo::Phase::Off, false);
        lv_subject_set_int(&unit_logo_visible_subject_, 0);
        lv_subject_set_int(&unit_art_visible_subject_, 0);
        lv_subject_set_int(&humidity_visible_subject_, 0);
        lv_subject_set_int(&humidity_subject_, -1);
        lv_subject_set_int(&all_zones_visible_subject_, 0);
        lv_subject_set_int(&zone_state_subject_,
                           static_cast<int>(helix::printer::ZoneDryingState::Idle));
        queued_banner_buf_[0] = '\0';
        lv_subject_set_string(&queued_banner_subject_, queued_banner_buf_);
        slots_text_buf_[0] = '\0';
        lv_subject_set_string(&slots_text_subject_, slots_text_buf_);
        lv_subject_set_int(&slots_visible_subject_, 0);
        publish_dry_gates();
        return;
    }

    // The dryer mirror drives AmsState's scalar dryer subjects that other surfaces read,
    // so it tracks whichever unit the on-screen zone belongs to. A zone spanning units
    // has no single unit to mirror, so the mirror keeps its last target rather than
    // following a bad guess.
    const auto& zone = zones_[selected_zone_];
    const bool filament_system = zone.host == helix::printer::ZoneHostKind::FilamentSystem;
    if (filament_system && zone.unit_index >= 0) {
        AmsState::instance().set_dryer_mirror_unit(zone.unit_index);
    }

    // Best-effort: zones_ (handed in by show_zone()) is self-sufficient, so a caller
    // that resolves zones without going through AmsState's current backend still gets
    // a correct display. The type name only feeds zone_display_label()'s last-resort
    // fallback form.
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto info = backend ? AmsState::instance().system_info() : nullptr;
    const std::string type_name = info ? info->type_name : std::string{};
    const LaneNoun slot_noun = backend ? backend->lane_noun() : active_lane_noun();

    // Title prefers what the zone calls itself. A rig with several boxes names them
    // ("Box Turtle 1", "Night Owl"), and an ordinal against the system type cannot tell
    // one from another on the screen where you pick between them.
    //
    // A unit with a heater is its dryer: "ACE Pro Dryer". Without one, a humidity
    // sensor is what the page shows ("Box Turtle Humidity"); a box with neither keeps
    // the bare name rather than promise a number the card does not show. One key each
    // with the name inside, so a translation can place it.
    const std::string label = zone_display_label(zone, lv_tr("Unit"), slot_noun, type_name);
    if (!filament_system) {
        // The tabs carry the zone labels; the title names the device.
        // One chamber shown alone (no tabs) of a dryer with several: name it too.
        std::string title = zone.device_label.empty() ? label : zone.device_label;
        IZoneHost* const zone_owner = zone_host_of(zone);
        if (zones_.size() == 1 && !zone.device_label.empty() && zone_owner &&
            zone_owner->environment_zones(zone.unit_index).size() > 1) {
            title += " " + label;
        }
        snprintf(title_text_buf_, sizeof(title_text_buf_), "%s", title.c_str());
    } else if (zone.dryer.supported) {
        snprintf(title_text_buf_, sizeof(title_text_buf_), lv_tr("%s Dryer"), label.c_str());
    } else if (zone.env.has_humidity) {
        snprintf(title_text_buf_, sizeof(title_text_buf_), lv_tr("%s Humidity"), label.c_str());
    } else {
        snprintf(title_text_buf_, sizeof(title_text_buf_), "%s", label.c_str());
    }
    lv_subject_set_string(&title_text_subject_, title_text_buf_);

    // The unit's picture is the art its card on the AMS page shows.
    const LogoArt logo =
        !filament_system ? LogoArt{}
        : info && zone.unit_index >= 0 && zone.unit_index < static_cast<int>(info->units.size())
            ? AmsState::get_unit_logo(info->units[static_cast<size_t>(zone.unit_index)], *info)
            : AmsState::get_logo(type_name);
    const bool has_logo = filament_system && logo.path && logo.path[0];
    snprintf(unit_logo_buf_, sizeof(unit_logo_buf_), "%s", has_logo ? logo.path : "");
    lv_subject_set_string(&unit_logo_subject_, unit_logo_buf_);
    lv_subject_set_int(&unit_logo_color_subject_, logo.color ? 1 : 0);
    lv_subject_set_int(&unit_logo_visible_subject_, has_logo ? 1 : 0);
    // The dryer belongs to the whole device, so a unit that is one slice of a device shows all
    // of it. A standalone dryer shows the drawing its provider names.
    const bool has_art =
        filament_system
            ? info && helix::ui::unit_art_available(
                          *info, zone.unit_index, helix::ui::unit_reports_climate(zone.unit_index),
                          helix::ui::UnitArtScope::Device)
            : helix::ui::unit_art_drawing_available(zone.drawing);
    lv_subject_set_int(&unit_art_visible_subject_, has_art ? 1 : 0);
    if (has_art)
        show_art(zone, info.get());

    // A standalone dryer has no lanes; the line says who drives it instead.
    const std::string gates = filament_system ? zone_slot_text(zone, slot_noun) : zone.source_note;
    snprintf(slots_text_buf_, sizeof(slots_text_buf_), "%s", gates.c_str());
    lv_subject_set_string(&slots_text_subject_, slots_text_buf_);
    lv_subject_set_int(&slots_visible_subject_, gates.empty() ? 0 : 1);

    const float temp_c = zone.env.temperature_c;
    // An offline dryer's readings are the last it sent: no number is better than a stale one.
    const bool stale = zone.dryer.offline;
    const float humidity_pct = stale ? 0.0f : zone.env.humidity_pct;
    const bool has_humidity = zone.env.has_humidity && !stale;
    // Where gates dry one by one the cycle belongs to the unit: an idle lane on a unit
    // that is drying shows the running cycle, and Stop is what its button offers.
    DryerInfo dryer = zone.dryer;
    if (filament_system && dryer.supports_gate_selection && backend && zone.unit_index >= 0) {
        dryer.active = helix::dryer_info(*backend, zone.unit_index).active;
    }
    publish_dry_gates();

    lv_subject_set_int(&zone_state_subject_, static_cast<int>(zone.state));

    // Name the zone actually holding the heater, so the wait is attributable. The cap is
    // a printer-wide resource, not a property of whatever subset zones_ holds - a badge
    // opened on the queued unit alone never has the running unit's zone in zones_ at all,
    // so search everything the backend reports rather than just what's on screen.
    if (filament_system && zone.state == helix::printer::ZoneDryingState::Queued) {
        std::string blocker;
        const auto all_zones = backend ? backend->get_environment_zones(-1) : zones_;
        for (const auto& z : all_zones) {
            if (z.state == helix::printer::ZoneDryingState::Active) {
                blocker = zone_display_label(z, lv_tr("Unit"), slot_noun, type_name);
                break;
            }
        }
        if (blocker.empty()) {
            snprintf(queued_banner_buf_, sizeof(queued_banner_buf_), "%s",
                     lv_tr("Waiting for another box to finish."));
        } else {
            // One key with the name inside it, not two fragments concatenated around
            // it: a translator has to move the name to build a sentence in a language
            // that does not put it in the middle.
            snprintf(queued_banner_buf_, sizeof(queued_banner_buf_),
                     lv_tr("Waiting for %s to finish. One heater at a time."), blocker.c_str());
        }
    } else {
        queued_banner_buf_[0] = '\0';
    }
    lv_subject_set_string(&queued_banner_subject_, queued_banner_buf_);

    // Update temperature display (current temp always in temp_text, target in target_temp_text)
    const bool from_dryer =
        dryer.current_temp_c > 0.0f && (dryer.active || !zone.env.has_temperature());
    const float display_temp = from_dryer ? dryer.current_temp_c : temp_c;
    const bool has_temp = from_dryer || zone.env.has_temperature();
    snprintf(temp_text_buf_, sizeof(temp_text_buf_), "%s",
             has_temp ? helix::units::format_display_temp(display_temp).c_str() : "--");
    lv_subject_set_string(&temp_text_subject_, temp_text_buf_);
    // A standalone zone with nothing reported (or an offline one) shows no temperature
    // at all.
    const bool show_temp = filament_system || (!stale && has_temp);
    lv_subject_set_int(&temp_visible_subject_, show_temp ? 1 : 0);

    // Target temp (shown via XML visibility binding when drying_active=1)
    if (dryer.active && dryer.target_temp_c > 0) {
        snprintf(target_temp_text_buf_, sizeof(target_temp_text_buf_), "%s",
                 helix::units::format_display_temp(dryer.target_temp_c).c_str());
    } else {
        target_temp_text_buf_[0] = '\0';
    }
    lv_subject_set_string(&target_temp_text_subject_, target_temp_text_buf_);

    // Update humidity display (show "--" if no sensor, i.e. 0%)
    if (humidity_pct > 0) {
        snprintf(humidity_text_buf_, sizeof(humidity_text_buf_), "%.0f%%", humidity_pct);
    } else {
        snprintf(humidity_text_buf_, sizeof(humidity_text_buf_), "--");
    }
    lv_subject_set_string(&humidity_text_subject_, humidity_text_buf_);
    // The drop shows no reading exactly when the text does.
    lv_subject_set_int(&humidity_subject_, has_humidity && humidity_pct > 0
                                               ? static_cast<int>(std::lround(humidity_pct * 10.0f))
                                               : -1);

    // Humidity readout + Material Comfort strip, for THIS zone. Matches the
    // badge's own rule (AmsState env_ind_humidity_visible): a reading exists
    // only when the zone reports an environment with a humidity sensor.
    lv_subject_set_int(&humidity_visible_subject_, has_humidity ? 1 : 0);

    // Dryer visibility
    lv_subject_set_int(&dryer_visible_subject_, dryer.supported ? 1 : 0);
    lv_subject_set_int(&no_dryer_visible_subject_, dryer.supported ? 0 : 1);
    lv_subject_set_int(&humidity_target_visible_subject_,
                       dryer.supported && dryer.supports_humidity_target ? 1 : 0);
    publish_humidity_target_placeholder(dryer);

    // Keep dry, the offline notice or the fault line, and what the dryer's state lets the
    // user press.
    lv_subject_set_int(&keep_dry_visible_subject_,
                       dryer.supported && dryer.supports_keep_dry ? 1 : 0);
    lv_subject_set_int(&keep_dry_on_subject_, dryer.keep_dry ? 1 : 0);
    const std::string notice =
        dryer.offline && !zone.setup_hint.empty() ? zone.setup_hint : fault_words(dryer.faults);
    snprintf(notice_text_buf_, sizeof(notice_text_buf_), "%s", notice.c_str());
    lv_subject_set_string(&notice_text_subject_, notice_text_buf_);
    lv_subject_set_int(&notice_visible_subject_, dryer.supported && !notice.empty() ? 1 : 0);
    lv_subject_set_int(&controls_enabled_subject_, dryer.start_blocked() ? 0 : 1);
    // An offline dryer can still be told to stop; only one whose host has gone cannot.
    lv_subject_set_int(&stop_enabled_subject_, zone_dryer_info(zone).supported ? 1 : 0);

    // Drying active state
    lv_subject_set_int(&drying_active_subject_, dryer.active ? 1 : 0);

    // The halo breathes behind the unit drawing while it dries: brighter while the dryer
    // climbs to its target, dimmer while it holds there. A logo gets none: behind a mark
    // it reads as a box. A closed overlay can still publish, and a queued zone is waiting
    // for the heater.
    const bool drying_now = is_visible() && has_art && dryer.active &&
                            zone.state != helix::printer::ZoneDryingState::Queued;
    const bool climbing = dryer.phase == DryingPhase::Heating ||
                          (dryer.phase == DryingPhase::Unknown && !dryer.is_at_temp(3.0f));
    dryer_halo_.update(!drying_now ? DryerHalo::Phase::Off
                       : climbing  ? DryerHalo::Phase::Heating
                                   : DryerHalo::Phase::Holding,
                       DisplaySettingsManager::instance().get_animations_enabled() &&
                           !helix::ui::reduced_effects());

    if (dryer.active) {
        snprintf(drying_text_buf_, sizeof(drying_text_buf_), "%s",
                 drying_status_text(dryer).c_str());
        lv_subject_set_string(&drying_text_subject_, drying_text_buf_);

        int progress = dryer.get_progress_pct();
        // Negative when the cycle's length is unknown; the bar hides on it.
        lv_subject_set_int(&drying_progress_subject_, progress);
    }

    // Material comfort ranges
    update_comfort_text(humidity_pct);

    // Per zone, so a rig whose boxes differ is believed. Happy Hare reports one global
    // heater_max_temp, so its zones share a ceiling; that is an upstream limit.
    if (dryer.supported) {
        char range[24];
        helix::ui::temperature::format_temperature_range(static_cast<int>(dryer.min_temp_c),
                                                         static_cast<int>(dryer.max_temp_c), range,
                                                         sizeof(range), false);
        snprintf(temp_range_buf_, sizeof(temp_range_buf_), "%s %s (%s)", lv_tr("Temp"),
                 helix::units::display_temp_symbol(), range);
    } else {
        snprintf(temp_range_buf_, sizeof(temp_range_buf_), "%s %s", lv_tr("Temp"),
                 helix::units::display_temp_symbol());
    }
    lv_subject_set_string(&temp_range_subject_, temp_range_buf_);

    // Populate dryer presets and auto-select based on loaded materials. A value the
    // user typed is left alone: refresh() runs on every dryer and environment change,
    // and auto-selecting over it would walk the field back to the preset within a
    // second of them entering it.
    // While a cycle runs the fields show it: filled when it starts (or when the page
    // opens on one) and kept current until the user edits a value.
    // The humidity target a finished cycle left in its field applied to that cycle only.
    if (cycle_was_active_ && !dryer.active && humidity_target_input_ &&
        !cycle_humidity_text_.empty() &&
        cycle_humidity_text_ == lv_textarea_get_text(humidity_target_input_)) {
        lv_textarea_set_text(humidity_target_input_, "");
    }
    if (dryer.supported) {
        populate_presets();
        if (dryer.active && (!cycle_was_active_ || !dryer_inputs_edited_)) {
            show_cycle_in_inputs(dryer);
        } else if (!dryer.active && !dryer_inputs_edited_) {
            auto_select_preset();
        }
    }
    cycle_was_active_ = dryer.supported && dryer.active;
    snprintf(hours_label_buf_, sizeof(hours_label_buf_), "%s",
             cycle_was_active_ ? lv_tr("Hours left") : lv_tr("Hours"));
    lv_subject_set_string(&hours_label_subject_, hours_label_buf_);
    publish_cycle_edited();

    // Cross-unit affordance: reached from the overview, Back is already the way to the
    // list, so offering a second route would stack a duplicate.
    const bool overview_beneath =
        helix::nav::is_in_stack(get_ams_zone_overview_overlay().get_root());
    const size_t total = all_environment_zones().size();
    const bool offer_all_zones = !overview_beneath && total > zones_.size();
    snprintf(all_zones_text_buf_, sizeof(all_zones_text_buf_), "%s", lv_tr("View all boxes"));
    lv_subject_set_string(&all_zones_text_subject_, all_zones_text_buf_);
    lv_subject_set_int(&all_zones_visible_subject_, offer_all_zones ? 1 : 0);
}

// MATERIAL COMFORT RANGES

void AmsEnvironmentOverlay::update_comfort_text(float humidity_pct) {
    // Without a live humidity reading the comfort verdict is meaningless: a 0%
    // reading would compare <= every material's "good" ceiling and render a
    // fabricated all-"OK" panel (e.g. boxes with a heater but no humidity
    // sensor — common on the QIDI box). Hide the rows entirely so the overlay
    // shows "--" for humidity and no comfort claim, rather than a false all-clear.
    if (humidity_pct <= 0.0f) {
        for (int i = 0; i < kMaxComfortRows; ++i) {
            lv_subject_set_int(&comfort_visible_[i], 0);
        }
        return;
    }

    // Collect unique materials loaded in slots
    std::vector<std::string> loaded_materials;
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto snapshot =
        backend && shown_zone_is_filament_system() ? AmsState::instance().system_info() : nullptr;
    if (snapshot) {
        const AmsSystemInfo& info = *snapshot;
        const int unit_index = acting_unit_index();
        if (unit_index >= 0 && unit_index < static_cast<int>(info.units.size())) {
            const auto& unit = info.units[unit_index];
            for (int i = 0; i < unit.slot_count; ++i) {
                int gi = unit.first_slot_global_index + i;
                SlotInfo slot = backend->get_slot_info(gi);
                if (!slot.material.empty()) {
                    bool already_listed = false;
                    for (const auto& m : loaded_materials) {
                        if (m == slot.material) {
                            already_listed = true;
                            break;
                        }
                    }
                    if (!already_listed) {
                        loaded_materials.push_back(slot.material);
                    }
                }
            }
        }
    }

    // Fall back to the user's configured quick-preset materials if no slots are
    // loaded, so this list agrees with every other preset copy in the codebase.
    if (loaded_materials.empty()) {
        loaded_materials = fallback_comfort_materials();
    }

    // Update subjects for each comfort row (up to kMaxComfortRows)
    int row_idx = 0;
    for (const auto& mat_name : loaded_materials) {
        if (row_idx >= kMaxComfortRows)
            break;

        const auto range = filament::get_comfort_range(mat_name.c_str());
        if (!range)
            continue;

        const char* status_text;
        int status_val; // 0=OK, 1=Marginal, 2=Too humid
        if (humidity_pct <= range->max_humidity_good) {
            status_text = lv_tr("OK");
            status_val = 0;
        } else if (humidity_pct <= range->max_humidity_warn) {
            status_text = lv_tr("Marginal");
            status_val = 1;
        } else {
            status_text = lv_tr("Too humid");
            status_val = 2;
        }

        // Set status subject (controls which icon variant is visible in XML)
        lv_subject_set_int(&comfort_status_[row_idx], status_val);

        snprintf(comfort_text_buf_[row_idx], sizeof(comfort_text_buf_[row_idx]),
                 "%s: %s (< %.0f%%)", mat_name.c_str(), status_text, range->max_humidity_good);
        lv_subject_set_string(&comfort_text_[row_idx], comfort_text_buf_[row_idx]);

        lv_subject_set_int(&comfort_visible_[row_idx], 1);

        row_idx++;
    }

    for (int i = row_idx; i < kMaxComfortRows; ++i) {
        lv_subject_set_int(&comfort_visible_[i], 0);
    }
}

// DRYER PRESETS

void AmsEnvironmentOverlay::populate_presets() {
    IZoneHost* const host = shown_host();
    if (!host) {
        return;
    }

    cached_presets_ = host->drying_presets(acting_unit_index());

    // The box's max settable temp clamps both the label and the applied value, so a
    // preset whose nominal dry temp exceeds this box's ceiling (e.g. PA at 70°C on a
    // 65°C box) displays and sends the same clamped value.
    const DryerInfo dryer = host->dryer_info(acting_unit_index());

    std::string options;
    for (const auto& preset : cached_presets_) {
        if (!options.empty()) {
            options += '\n';
        }
        options +=
            drying_preset_label(preset.name, dryer.clamp_temp(preset.temp_c), preset.duration_min);
    }
    // refresh() runs on every dryer change; an unchanged list keeps the dropdown, and
    // the preset the user is looking at, as they are.
    if (options != preset_options_buf_) {
        snprintf(preset_options_buf_, sizeof(preset_options_buf_), "%s", options.c_str());
        lv_subject_set_string(&preset_options_subject_, preset_options_buf_);
        if (lv_subject_get_int(&preset_selected_subject_) >=
            static_cast<int>(cached_presets_.size())) {
            lv_subject_set_int(&preset_selected_subject_, 0);
        }
    }

    spdlog::debug("[{}] Populated {} presets", get_name(), cached_presets_.size());
}

void AmsEnvironmentOverlay::apply_preset(int index) {
    if (index < 0 || index >= static_cast<int>(cached_presets_.size())) {
        return;
    }

    const auto& preset = cached_presets_[index];

    // Clamp to the box's reported limits so the value shown in the field matches
    // what Start Drying will actually send (see populate_presets()).
    float applied_temp = preset.temp_c;
    if (IZoneHost* const host = shown_host()) {
        applied_temp = host->dryer_info(acting_unit_index()).clamp_temp(preset.temp_c);
    }

    if (temp_input_) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d",
                 helix::units::to_display_temp_whole(static_cast<int>(applied_temp)));
        lv_textarea_set_text(temp_input_, buf);
    }
    if (duration_input_) {
        lv_textarea_set_text(duration_input_, format_duration_hours(preset.duration_min).c_str());
    }

    spdlog::debug("[{}] Applied preset: {} ({}°C, {}min)", get_name(), preset.name, preset.temp_c,
                  preset.duration_min);
}

void AmsEnvironmentOverlay::auto_select_preset() {
    if (cached_presets_.empty()) {
        return;
    }

    // A standalone dryer has no slots to take a material from: its fields follow the
    // preset the dropdown shows.
    if (!shown_zone_is_filament_system()) {
        apply_preset(lv_subject_get_int(&preset_selected_subject_));
        return;
    }

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return;
    }

    // Collect loaded materials and find the most conservative drying preset
    const auto snapshot = AmsState::instance().system_info();
    if (!snapshot) {
        return;
    }
    const AmsSystemInfo& info = *snapshot;
    const int unit_index = acting_unit_index();
    if (unit_index < 0 || unit_index >= static_cast<int>(info.units.size())) {
        return;
    }

    const auto& unit = info.units[unit_index];
    float lowest_dry_temp = 999.0f;
    std::string best_match_name;

    for (int i = 0; i < unit.slot_count; ++i) {
        int gi = unit.first_slot_global_index + i;
        SlotInfo slot = backend->get_slot_info(gi);
        if (slot.material.empty())
            continue;

        const auto range = filament::get_comfort_range(slot.material);
        if (range && range->dry_temp_c > 0 && range->dry_temp_c < lowest_dry_temp) {
            lowest_dry_temp = static_cast<float>(range->dry_temp_c);
            best_match_name = slot.material;
        }
    }

    if (best_match_name.empty()) {
        // No loaded material picks one: the fields follow the preset the dropdown shows.
        apply_preset(lv_subject_get_int(&preset_selected_subject_));
        return;
    }

    // Find matching preset by temperature (most conservative)
    int best_idx = -1;
    float best_diff = 999.0f;
    for (int i = 0; i < static_cast<int>(cached_presets_.size()); ++i) {
        float diff = std::abs(cached_presets_[i].temp_c - lowest_dry_temp);
        if (diff < best_diff) {
            best_diff = diff;
            best_idx = i;
        }
    }

    if (best_idx >= 0) {
        lv_subject_set_int(&preset_selected_subject_, best_idx);
        apply_preset(best_idx);
        spdlog::debug("[{}] Auto-selected preset '{}' for loaded material '{}' (dry temp {}°C)",
                      get_name(), cached_presets_[best_idx].name, best_match_name, lowest_dry_temp);
    }
}

// STATIC CALLBACKS

std::string stopped_lanes_text(const std::vector<int>& gates, LaneNoun noun) {
    std::string lanes;
    for (int gate : gates) {
        if (!lanes.empty()) {
            lanes += ", ";
        }
        lanes += lane_label(noun, gate);
    }
    // One key with the list inside it, so a translator can place the list.
    char buf[160];
    snprintf(buf, sizeof(buf), lv_tr("Stopped drying %s"), lanes.c_str());
    return buf;
}

void AmsEnvironmentOverlay::handle_start_stop() {
    IZoneHost* const host = shown_host();

    if (!host) {
        NOTIFY_WARNING("{}", lv_tr("No Multi-Filament System connected"));
    } else {
        const int unit = acting_unit_index();
        // A read: every host treats a negative unit as "no per-unit data" and returns
        // a safe default, so -1 costs nothing here.
        DryerInfo dryer = host->dryer_info(unit);
        // A host without the capability answers an unsupported dryer above: never active,
        // with no gates, rotation or humidity target for a request to carry.
        IDryer* const drier = host->dryer();
        AmsBackend* const backend = AmsState::instance().get_backend();
        const std::string zone_id = zones_.empty() ? std::string{} : zones_[selected_zone_].id;

        if (dryer.active) {
            // Stop drying
            if (unit < 0) {
                spdlog::warn("[AmsEnvironmentOverlay] Cannot stop drying - zone '{}' cannot be "
                             "attributed to a unit",
                             zone_id);
            } else {
                const std::vector<int> gates = selected_dry_gates();
                spdlog::info("[AmsEnvironmentOverlay] Stopping drying ({} selected gates)",
                             gates.size());
                AmsError result = drier ? drier->stop_drying_gates(unit, gates)
                                        : AmsErrorHelper::not_supported("Dryer");
                if (result.success() && gates.empty()) {
                    NOTIFY_INFO("{}", lv_tr("Drying stopped"));
                } else if (result.success()) {
                    NOTIFY_INFO("{}", stopped_lanes_text(gates, backend ? backend->lane_noun()
                                                                        : active_lane_noun()));
                } else {
                    notify_dryer_error(result, lv_tr("Stop failed"));
                }
            }
        } else if (unit < 0) {
            spdlog::warn("[AmsEnvironmentOverlay] Cannot start drying - zone '{}' cannot be "
                         "attributed to a unit",
                         zone_id);
        } else if (dryer.start_blocked() || zones_[selected_zone_].dryer.start_blocked()) {
            spdlog::warn("[AmsEnvironmentOverlay] Cannot start drying - zone '{}' is offline or "
                         "faulted",
                         zone_id);
        } else {
            const DryingRequest request = request_from_inputs(dryer, unit);
            spdlog::info("[AmsEnvironmentOverlay] Starting drying: {}°C for {}min, humidity "
                         "target {}",
                         request.temp_c, request.duration_min,
                         request.humidity_pct ? *request.humidity_pct : 0.0f);
            AmsError result = drier ? drier->start_drying_request(request)
                                    : AmsErrorHelper::not_supported("Dryer");
            if (result.success()) {
                helix::usage::count(helix::usage::Action::DryerStartedAms);
                NOTIFY_INFO("{}", lv_tr("Drying started"));
            } else {
                notify_dryer_error(result, lv_tr("Start failed"));
            }
        }

        refresh();
    }
}

void AmsEnvironmentOverlay::show_art(const helix::printer::EnvironmentZone& zone,
                                     const AmsSystemInfo* info) {
    lv_obj_t* const unit_art =
        overlay_root_ ? lv_obj_find_by_name(overlay_root_, "unit_art_picture") : nullptr;
    if (!unit_art)
        return;
    // The widget fits its drawing to the frame (fit="drawing") as it shows it.
    if (zone.host == helix::printer::ZoneHostKind::FilamentSystem) {
        if (info)
            helix::ui::unit_art_set_unit(unit_art, *info, zone.unit_index,
                                         helix::ui::unit_reports_climate(zone.unit_index),
                                         helix::ui::UnitArtScope::Device);
    } else {
        const int bays = helix::ui::unit_art_drawing_bays(zone.drawing);
        spool_places_.open(zone.device_id, bays, [this]() { refit_art_now(); });
        helix::ui::unit_art_set_drawing(unit_art, zone.drawing, spool_places_.drawn_lanes());
    }
}

void AmsEnvironmentOverlay::handle_art_clicked() {
    if (selected_zone_ >= zones_.size() || overlay_root_ == nullptr)
        return;
    const helix::printer::EnvironmentZone& zone = zones_[selected_zone_];
    if (zone.host == helix::printer::ZoneHostKind::FilamentSystem)
        return;
    lv_obj_t* art = lv_obj_find_by_name(overlay_root_, "unit_art_picture");
    if (!art)
        return;
    // A tap with no pointer behind it (a remote click) lands on no spool.
    lv_point_t point{-1, -1};
    if (lv_indev_t* indev = lv_indev_active())
        lv_indev_get_point(indev, &point);
    // The zone's place among its dryer's zones, in the order the dryer names them.
    int zone_index = 0;
    int zone_count = 0;
    for (size_t i = 0; i < zones_.size(); ++i) {
        if (zones_[i].device_id != zone.device_id)
            continue;
        if (i == selected_zone_)
            zone_index = zone_count;
        ++zone_count;
    }
    spool_places_.handle_tap(art, point, zone_index, zone_count, zone.label);
}

void AmsEnvironmentOverlay::refit_art() {
    // The frame reports its new size from inside LVGL's layout pass, where nothing can be
    // measured or laid out again, so the drawing is shown afresh once the pass is over. A
    // second show at an unchanged size reuses the image it already has.
    lifetime_.defer("AmsEnvironmentOverlay::refit_art", [this]() { refit_art_now(); });
}

void AmsEnvironmentOverlay::refit_art_now() {
    if (selected_zone_ >= zones_.size() || lv_subject_get_int(&unit_art_visible_subject_) == 0)
        return;
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto info = backend ? AmsState::instance().system_info() : nullptr;
    show_art(zones_[selected_zone_], info.get());
}

void AmsEnvironmentOverlay::handle_keep_dry(bool on) {
    IZoneHost* const host = shown_host();
    const int unit = acting_unit_index();
    IDryer* const drier = host ? host->dryer() : nullptr;
    // The chip shows what the dryer reports, so a refusal or a declined confirmation
    // re-publishes the subject, and the chip shows the dryer's state again.
    auto put_toggle_back = [] {
        lv_subject_notify(&get_ams_environment_overlay().keep_dry_on_subject_);
    };
    if (!drier || unit < 0) {
        put_toggle_back();
        return;
    }
    const DryerInfo dryer = host->dryer_info(unit);
    // Turning it on starts cycles by itself, so a dryer that cannot be started refuses;
    // turning it off is always allowed, so a faulted dryer can be made safe.
    if (on && (dryer.start_blocked() || zones_[selected_zone_].dryer.start_blocked())) {
        NOTIFY_WARNING("{}",
                       lv_tr("Keep dry cannot turn on while the dryer is offline or faulted."));
        put_toggle_back();
        return;
    }
    if (!on && dryer.active && dryer.keep_dry_off_stops_cycle) {
        ConfirmOptions opts;
        opts.owner_token = lifetime_.token();
        opts.on_dismiss = put_toggle_back;
        modal_confirm(
            lv_tr("Turn off Keep dry?"), lv_tr("This also stops the running cycle."),
            ModalSeverity::Warning, lv_tr("Turn off"),
            [unit] { get_ams_environment_overlay().apply_keep_dry(unit, false); }, opts);
        return;
    }
    apply_keep_dry(unit, on);
}

void AmsEnvironmentOverlay::apply_keep_dry(int unit, bool on) {
    IZoneHost* const host = shown_host();
    IDryer* const drier = host ? host->dryer() : nullptr;
    const AmsError result =
        drier ? drier->set_keep_dry(unit, on) : AmsErrorHelper::not_supported("Keep dry");
    if (!result.success()) {
        notify_dryer_error(result, lv_tr("Keep dry change failed"));
        lv_subject_notify(&keep_dry_on_subject_);
    }
    refresh();
}

DryingRequest AmsEnvironmentOverlay::request_from_inputs(const DryerInfo& dryer, int unit) const {
    // The duration field shows hours; every backend takes minutes.
    float temp_c = static_cast<float>(kDefaultDryerTempC);
    int duration_min = kDefaultDryerDurationMin;
    if (temp_input_) {
        const char* text = lv_textarea_get_text(temp_input_);
        if (text && text[0])
            temp_c = static_cast<float>(helix::units::display_temp_to_celsius(atoi(text)));
    }
    if (duration_input_) {
        duration_min =
            parse_duration_hours(lv_textarea_get_text(duration_input_)).value_or(duration_min);
    }
    // Blank, or a dryer that takes no target, sends the plain temp + time command, and
    // the printer applies its own default target, if it has one.
    float humidity_pct = 0.0f;
    if (humidity_target_input_) {
        const char* text = lv_textarea_get_text(humidity_target_input_);
        if (text && text[0])
            humidity_pct = static_cast<float>(atoi(text));
    }

    temp_c = dryer.clamp_temp(temp_c);
    // A dryer with a shortest cycle takes whole steps of at least that; the others keep the
    // typed value up to their ceiling.
    duration_min = dryer.min_duration_min > 0 ? dryer.clamp_duration(duration_min)
                                              : std::min(duration_min, dryer.max_duration_min);
    if (duration_min <= 0)
        duration_min = kDefaultDryerDurationMin;

    DryingRequest request;
    request.temp_c = temp_c;
    request.duration_min = duration_min;
    request.humidity_pct = dryer.humidity_target(humidity_pct);
    request.unit = unit;
    request.gates = selected_dry_gates();
    request.rotate = dry_rotate_ && lv_subject_get_int(&dry_rotate_visible_subject_) != 0;
    return request;
}

void AmsEnvironmentOverlay::show_cycle_in_inputs(const DryerInfo& dryer) {
    // An edit restarts the cycle with what the page shows, so a cycle that turns the
    // spools shows Rotate on.
    if (dryer.rotating && !dry_rotate_) {
        dry_rotate_ = true;
        publish_dry_gates();
    }
    char buf[16] = "";
    if (temp_input_ && dryer.target_temp_c > 0.0f) {
        snprintf(buf, sizeof(buf), "%d",
                 helix::units::to_display_temp_whole(
                     static_cast<int>(std::lround(dryer.target_temp_c))));
        lv_textarea_set_text(temp_input_, buf);
    }
    // The time left to a tenth of an hour: the field reads "3.9", not a countdown's
    // "3.98" that changes every minute.
    constexpr int kTenthHourMin = 6;
    const int left = dryer.remaining_min > 0 ? dryer.remaining_min : dryer.duration_min;
    const int minutes = std::max(
        kTenthHourMin,
        static_cast<int>(std::lround(left / static_cast<double>(kTenthHourMin))) * kTenthHourMin);
    // A value the dryer does not report is left blank rather than showing a preset's
    // as the cycle's.
    if (duration_input_) {
        lv_textarea_set_text(duration_input_,
                             left > 0 ? format_duration_hours(minutes).c_str() : "");
    }
    if (humidity_target_input_) {
        char humidity[16] = "";
        if (dryer.cycle_humidity_target) {
            snprintf(humidity, sizeof(humidity), "%.0f", *dryer.cycle_humidity_target);
        }
        lv_textarea_set_text(humidity_target_input_, humidity);
    }
    cycle_temp_text_ = temp_input_ ? lv_textarea_get_text(temp_input_) : "";
    cycle_duration_text_ = duration_input_ ? lv_textarea_get_text(duration_input_) : "";
    cycle_humidity_text_ =
        humidity_target_input_ ? lv_textarea_get_text(humidity_target_input_) : "";
    dryer_inputs_edited_ = false;

    // The preset that runs this cycle, when one does: its temperature, and its length
    // where the dryer reports the cycle's.
    const int target = static_cast<int>(std::lround(dryer.target_temp_c));
    int match = -1;
    for (int i = 0; i < static_cast<int>(cached_presets_.size()); ++i) {
        const auto& p = cached_presets_[static_cast<size_t>(i)];
        if (static_cast<int>(std::lround(dryer.clamp_temp(p.temp_c))) != target) {
            continue;
        }
        if (match < 0 || p.duration_min == dryer.duration_min) {
            match = i;
        }
    }
    if (match >= 0) {
        lv_subject_set_int(&preset_selected_subject_, match);
    }
}

void AmsEnvironmentOverlay::publish_cycle_edited() {
    bool edited = false;
    if (lv_subject_get_int(&drying_active_subject_) != 0) {
        const char* temp = temp_input_ ? lv_textarea_get_text(temp_input_) : "";
        const char* duration = duration_input_ ? lv_textarea_get_text(duration_input_) : "";
        const char* humidity =
            humidity_target_input_ ? lv_textarea_get_text(humidity_target_input_) : "";
        edited = cycle_temp_text_ != temp || cycle_duration_text_ != duration ||
                 cycle_humidity_text_ != humidity;
    }
    if (lv_subject_get_int(&cycle_edited_subject_) != (edited ? 1 : 0)) {
        lv_subject_set_int(&cycle_edited_subject_, edited ? 1 : 0);
    }
}

void AmsEnvironmentOverlay::handle_apply() {
    IZoneHost* const host = shown_host();
    const int unit = acting_unit_index();
    IDryer* const drier = host ? host->dryer() : nullptr;
    if (!drier || unit < 0) {
        return;
    }
    const DryerInfo dryer = host->dryer_info(unit);
    if (!dryer.active) {
        return;
    }
    DryingRequest request = request_from_inputs(dryer, unit);
    const bool temp_changed = std::lround(request.temp_c) != std::lround(dryer.target_temp_c);
    const bool duration_changed =
        duration_input_ && cycle_duration_text_ != lv_textarea_get_text(duration_input_);
    if (!duration_changed) {
        // An untouched duration restarts on what is left, never on the whole session.
        request.duration_min = dryer.remaining_min > 0 ? dryer.remaining_min : dryer.duration_min;
    }
    // Neither typed nor reported: a restart would stop the cycle and then be refused.
    if (request.duration_min <= 0) {
        NOTIFY_WARNING("{}", lv_tr("Invalid duration"));
        return;
    }

    // The cycle's own target shows in the field; only a different one needs a restart.
    const bool humidity_changed =
        humidity_target_input_ &&
        cycle_humidity_text_ != lv_textarea_get_text(humidity_target_input_);
    const bool in_place = !humidity_changed && (!temp_changed || dryer.supports_live_temp) &&
                          (!duration_changed || dryer.supports_live_duration);
    if (in_place) {
        const AmsError result =
            drier->update_drying(temp_changed ? request.temp_c : -1.0f,
                                 duration_changed ? request.duration_min : -1, -1, unit);
        if (result.success()) {
            spdlog::info("[AmsEnvironmentOverlay] Running cycle updated in place: {}°C, {}min",
                         request.temp_c, request.duration_min);
            NOTIFY_INFO("{}", lv_tr("Drying updated"));
            dryer_inputs_edited_ = false;
            cycle_was_active_ = false;
            refresh();
            return;
        }
        if (result.result != AmsResult::NOT_SUPPORTED) {
            notify_dryer_error(result, lv_tr("Update failed"));
            return;
        }
    }

    // The dryer cannot take this change while it runs: the cycle stops and starts again.
    const std::string message = fmt::format(
        fmt::runtime(lv_tr("This dryer cannot change a running cycle. It stops, then starts "
                           "again at {} for {} h.")),
        helix::units::format_display_temp(static_cast<int>(std::lround(request.temp_c))),
        format_duration_hours(request.duration_min));
    ConfirmOptions opts;
    opts.owner_token = lifetime_.token();
    modal_confirm(
        lv_tr("Restart drying?"), message.c_str(), ModalSeverity::Warning, lv_tr("Restart"),
        [request] { get_ams_environment_overlay().restart_cycle(request); }, opts);
}

void AmsEnvironmentOverlay::restart_cycle(const DryingRequest& request) {
    IZoneHost* const host = shown_host();
    IDryer* const drier = host ? host->dryer() : nullptr;
    if (!drier) {
        return;
    }
    if (request.duration_min <= 0) {
        NOTIFY_WARNING("{}", lv_tr("Invalid duration"));
        return;
    }
    spdlog::info("[AmsEnvironmentOverlay] Restarting drying: {}°C for {}min", request.temp_c,
                 request.duration_min);
    AmsError result = drier->stop_drying_gates(request.unit, request.gates);
    if (result.success()) {
        result = drier->start_drying_request(request);
    }
    if (result.success()) {
        NOTIFY_INFO("{}", lv_tr("Drying restarted"));
    } else {
        notify_dryer_error(result, lv_tr("Restart failed"));
    }
    dryer_inputs_edited_ = false;
    cycle_was_active_ = false;
    refresh();
}

void open_environment_for_unit(int unit_index, helix::printer::ZoneHostKind host) {
    IZoneHost* const zone_host_ptr = zone_host(host);
    if (!zone_host_ptr) {
        spdlog::warn("[AMS Environment] No host for unit {} - nothing to show", unit_index);
        return;
    }

    auto zones = zone_host_ptr->environment_zones(unit_index);
    const auto shape = helix::printer::select_zone_presentation(zones);
    spdlog::info("[AMS Environment] Unit {} has {} zone(s), presentation {}", unit_index,
                 zones.size(), static_cast<int>(shape));

    // A standalone handle names one zone of its dryer; open on that one.
    size_t selected = 0;
    if (host == helix::printer::ZoneHostKind::Standalone) {
        const auto it = std::find_if(zones.begin(), zones.end(),
                                     [unit_index](const helix::printer::EnvironmentZone& z) {
                                         return z.unit_index == unit_index;
                                     });
        if (it != zones.end()) {
            selected = static_cast<size_t>(it - zones.begin());
        }
    }

    switch (shape) {
    case helix::printer::ZonePresentation::List:
        get_ams_zone_overview_overlay().show(lv_screen_active(), std::move(zones));
        return;
    case helix::printer::ZonePresentation::Tabs:
        get_ams_environment_overlay().show_zone(lv_screen_active(), std::move(zones), selected,
                                                true, unit_index, host);
        return;
    case helix::printer::ZonePresentation::Single:
        break;
    }
    get_ams_environment_overlay().show_zone(lv_screen_active(), std::move(zones), selected, false,
                                            unit_index, host);
}

void ensure_ams_env_indicator_registered() {
    static bool s_registered = false;
    if (s_registered) {
        return;
    }

    // The badge's click callback and component file are shared by the single-unit
    // AmsPanel and the multi-unit overview; whichever runs first registers them.
    // The event_cb registration is last-wins-safe, but a second component
    // registration would orphan the first scope node (lv_xml_register_component_from_data
    // does no dedup), so the guard makes this happen exactly once per process.
    lv_xml_register_event_cb(nullptr, "on_env_indicator_clicked", [](lv_event_t* e) {
        auto* ind = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
        int unit =
            ind ? static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(ind))) : 0;
        spdlog::info("[AMS Environment] Indicator clicked - opening environment for unit {}", unit);
        open_environment_for_unit(unit);
    });

    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_environment_indicator.xml").c_str());
    lv_xml_register_component_from_file(
        helix::asset_component_uri("ui_xml/components/ams_env_pill.xml").c_str());

    s_registered = true;
}

} // namespace helix::ui
