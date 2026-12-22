// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard_region_units.h"

#include "ui_callback_helpers.h"
#include "ui_settings_appearance.h"
#include "ui_settings_language_time.h"
#include "ui_wizard_helpers.h"

#include "config.h"
#include "core/static_panel_registry.h"
#include "core/temperature_units.h"
#include "display_settings_manager.h"
#include "region_defaults.h"
#include "system_settings_manager.h"
#include "timezone_env.h"

#include <spdlog/spdlog.h>

namespace helix::wizard {

namespace {
constexpr const char* kTempUnitKey = "/display/temp_unit";
constexpr const char* kDateFormatKey = "/display/date_format";
} // namespace

bool timezone_needs_attention(bool follows_system, bool system_zone_known) {
    return follows_system && !system_zone_known;
}

WizardRegionUnitsStep* get_wizard_region_units_step() {
    return &lazy_global<WizardRegionUnitsStep>("WizardRegionUnitsStep");
}

void WizardRegionUnitsStep::init_subjects() {
    subjects_.deinit_all();
    const bool attention =
        timezone_needs_attention(DisplaySettingsManager::instance().get_timezone().empty(),
                                 helix::timezone_env::system_zone_known());
    helix::ui::wizard::init_int_subject(subjects_, tz_attention_, attention ? 1 : 0,
                                        "wizard_region_units_tz_attention");
}

void WizardRegionUnitsStep::apply_region_defaults() {
    auto& display = DisplaySettingsManager::instance();
    const RegionDefaults defaults =
        region_defaults(SystemSettingsManager::instance().get_language(), display.get_timezone());
    if (temp_unit_follows_region_) {
        display.set_temp_unit(defaults.temp_unit);
    }
    if (date_format_follows_region_) {
        display.set_date_format(defaults.date_format);
    }
}

void WizardRegionUnitsStep::on_temp_unit_picked(int index) {
    temp_unit_follows_region_ = false;
    DisplaySettingsManager::instance().set_temp_unit(static_cast<units::TempUnit>(index));
}

void WizardRegionUnitsStep::on_date_format_picked(int index) {
    date_format_follows_region_ = false;
    DisplaySettingsManager::instance().set_date_format(static_cast<DateFormat>(index));
}

void WizardRegionUnitsStep::register_callbacks() {
    // The rows reuse their overlay twins' callbacks, which a settings overlay
    // registers only when first opened.
    helix::settings::get_language_time_settings_overlay().register_callbacks();
    helix::settings::get_appearance_settings_overlay().register_callbacks();
    register_xml_callbacks({
        {"on_wizard_timezone_changed",
         [](lv_event_t* e) {
             DisplaySettingsManager::instance().set_timezone_by_index(helix::ui::event_selected(e));
             get_wizard_region_units_step()->apply_region_defaults();
         }},
        {"on_wizard_temp_unit_changed",
         [](lv_event_t* e) {
             get_wizard_region_units_step()->on_temp_unit_picked(helix::ui::event_selected(e));
         }},
        {"on_wizard_date_format_changed",
         [](lv_event_t* e) {
             get_wizard_region_units_step()->on_date_format_picked(helix::ui::event_selected(e));
         }},
    });
}

lv_obj_t* WizardRegionUnitsStep::create(lv_obj_t* parent) {
    init_subjects();

    // An unpicked clock format already shows the chosen language's
    // (DisplaySettingsManager follows the language until one is picked).
    Config* config = Config::get_instance();
    // Units nobody picked follow the region: saved now, and again whenever the
    // timezone changes on this page, until a row is picked by hand.
    temp_unit_follows_region_ = config && !config->exists(kTempUnitKey);
    date_format_follows_region_ = config && !config->exists(kDateFormatKey);
    apply_region_defaults();

    lv_obj_t* root = static_cast<lv_obj_t*>(lv_xml_create(parent, "wizard_region_units", nullptr));
    if (!root) {
        spdlog::error("[{}] Failed to create screen from XML", log_name());
        return nullptr;
    }

    return root;
}

void WizardRegionUnitsStep::cleanup() {}

} // namespace helix::wizard
