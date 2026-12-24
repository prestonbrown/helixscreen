// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard_appearance.h"

#include "ui_callback_helpers.h"
#include "ui_settings_appearance.h"
#include "ui_settings_display.h"
#include "ui_wizard_helpers.h"

#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "display_settings_manager.h"
#include "platform_info.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"
#include "wizard_step_logic.h"

#include <spdlog/spdlog.h>

namespace helix::wizard {

WizardAppearanceStep* get_wizard_appearance_step() {
    return &lazy_global<WizardAppearanceStep>("WizardAppearanceStep");
}

void WizardAppearanceStep::init_subjects() {
    subjects_.deinit_all();
    helix::ui::wizard::init_int_subject(subjects_, show_ui_scale_,
                                        helix::settings::fitting_ui_scale_has_choice() ? 1 : 0,
                                        "wizard_appearance_show_ui_scale");
    helix::ui::wizard::init_int_subject(subjects_, scale_restart_, 0,
                                        "wizard_appearance_scale_restart");
}

void WizardAppearanceStep::apply_theme_by_index(int index) {
    const auto themes = helix::discover_themes(helix::get_themes_directory());
    if (index < 0 || index >= static_cast<int>(themes.size())) {
        spdlog::warn("[WizardAppearance] Theme index {} out of range ({} themes)", index,
                     themes.size());
        return;
    }
    helix::ThemeData theme = helix::load_theme_from_file(themes[index].filename);
    if (!theme.is_valid()) {
        spdlog::error("[WizardAppearance] Failed to load theme '{}'", themes[index].filename);
        return;
    }
    auto& display = DisplaySettingsManager::instance();
    display.set_theme_by_index(index);
    theme_manager_apply_theme(theme, display.get_dark_mode());
    display.on_theme_changed();
    spdlog::info("[WizardAppearance] Theme set to '{}'", themes[index].filename);
}

bool WizardAppearanceStep::ui_scale_needs_restart() {
    return helix::wizard_ui_scale_needs_restart(helix::settings::running_ui_scale(),
                                                helix::settings::stored_ui_scale(),
                                                !helix::is_sandboxed_app_platform());
}

void WizardAppearanceStep::refresh_restart_note() {
    lv_subject_set_int(&scale_restart_, ui_scale_needs_restart() ? 1 : 0);
}

void WizardAppearanceStep::on_ui_scale_picked(int index) {
    helix::settings::store_ui_scale_pick(index);
    refresh_restart_note();
}

bool WizardAppearanceStep::restarts_instead_of_leaving(StepId resume_after) {
    if (!ui_scale_needs_restart()) {
        return false;
    }
    spdlog::info("[WizardAppearance] UI scale {:.2f} -> {:.2f}: restarting, wizard resumes at {}",
                 helix::settings::running_ui_scale(), helix::settings::stored_ui_scale(),
                 to_string(resume_after));
    if (!helix::wizard_store_resume_step(Config::get_instance(), resume_after)) {
        spdlog::warn("[WizardAppearance] Could not save the wizard resume step; the new UI scale "
                     "applies on the next start");
        return false;
    }
    app_request_restart_service();
    return true;
}

void WizardAppearanceStep::register_callbacks() {
    // The theme and dark mode rows reuse their overlay twin's callbacks, which a
    // settings overlay registers only when first opened.
    helix::settings::get_appearance_settings_overlay().register_callbacks();
    register_xml_callbacks({
        {"on_wizard_theme_changed",
         [](lv_event_t* e) { apply_theme_by_index(helix::ui::event_selected(e)); }},
        {"on_wizard_ui_scale_changed",
         [](lv_event_t* e) {
             get_wizard_appearance_step()->on_ui_scale_picked(helix::ui::event_selected(e));
         }},
    });
}

lv_obj_t* WizardAppearanceStep::create(lv_obj_t* parent) {
    init_subjects();
    root_ = static_cast<lv_obj_t*>(lv_xml_create(parent, "wizard_appearance", nullptr));
    if (!root_) {
        spdlog::error("[{}] Failed to create screen from XML", log_name());
        return nullptr;
    }

    helix::settings::populate_ui_scale_row(root_);
    refresh_restart_note();

    lv_obj_t* theme_row = helix::ui::find_required(root_, "row_theme", log_name());
    if (lv_obj_t* dropdown =
            theme_row ? helix::ui::find_required(theme_row, "dropdown", log_name()) : nullptr) {
        auto& display = DisplaySettingsManager::instance();
        lv_dropdown_set_options(dropdown, display.get_theme_options().c_str());
        lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(display.get_theme_index()));
    }
    return root_;
}

void WizardAppearanceStep::cleanup() {
    root_ = nullptr;
}

} // namespace helix::wizard
