// SPDX-License-Identifier: GPL-3.0-or-later
#include "favorite_macro_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_icon_picker.h"
#include "ui_picker_option_row.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "device_display_name.h"
#include "favorite_macro_config.h"
#include "i_moonraker_api.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "theme_manager.h"
#include "tile_color.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>
#include <vector>

namespace helix {

namespace {

constexpr const char* kMacroChoiceSubject = "favorite_macro_cfg_choice";

// Curated icon list for the picker grid (matches FavoriteMacroWidget).
const char* const kCuratedIcons[] = {
    "play",        "pause",     "stop",  "refresh",     "home",
    "cog",         "wrench",    "fan",   "thermometer", "lightbulb_outline",
    "power",       "bell",      "flash", "water",       "fire",
    "printer_3d",  "check",     "bed",   "filament",    "cooldown",
    "script_text", "hourglass", "speed", "arrow_up",    "arrow_down",
};
constexpr size_t kCuratedIconCount = std::size(kCuratedIcons);

} // namespace

FavoriteMacroOverlay::~FavoriteMacroOverlay() {
    preview_.stop();
}

void FavoriteMacroOverlay::edit(const std::string& panel_id, const std::string& widget_id,
                                std::function<void()> on_change) {
    panel_id_ = panel_id;
    widget_id_ = widget_id;
    on_change_ = std::move(on_change);
}

void FavoriteMacroOverlay::init_subjects() {
    tile_color::register_subjects();
    UI_MANAGED_SUBJECT_INT(tab_subject_, 0, "fav_macro_config_tab", subjects_);
    // Default 1 mirrors FavoriteMacroConfig::require_confirmation, so the toggle reads
    // correctly even before before_show() loads a widget's config.
    UI_MANAGED_SUBJECT_INT(require_confirm_subject_, 1, "fav_macro_require_confirm", subjects_);
    UI_MANAGED_SUBJECT_INT(has_param_defaults_subject_, 0, "fav_macro_has_param_defaults",
                           subjects_);
}

void FavoriteMacroOverlay::register_callbacks() {
    register_xml_callbacks({
        {"fav_macro_config_tab_cb",
         [](lv_event_t* e) {
             auto* self = from_event<FavoriteMacroOverlay>(e);
             const auto tab = helix::ui::event_user_int(e);
             if (self && tab) {
                 lv_subject_set_int(&self->tab_subject_, *tab);
             }
         }},
        {"fav_macro_config_confirm_cb",
         [](lv_event_t* e) {
             auto* self = from_event<FavoriteMacroOverlay>(e);
             auto* sw = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             if (self && sw) {
                 const bool enabled = lv_obj_has_state(sw, LV_STATE_CHECKED);
                 // The switch owns its own checked state; push it back to the subject so the
                 // bound consequence hint follows the toggle.
                 lv_subject_set_int(&self->require_confirm_subject_, enabled ? 1 : 0);
                 self->select_require_confirmation(enabled);
             }
         }},
        {"fav_macro_config_defaults_cb",
         [](lv_event_t* e) {
             if (auto* self = from_event<FavoriteMacroOverlay>(e)) {
                 self->open_defaults_editor();
             }
         }},
        {"fav_macro_config_color_cb",
         [](lv_event_t* e) {
             auto* self = from_event<FavoriteMacroOverlay>(e);
             const int index = helix::ui::event_user_int(e).value_or(-1);
             if (self && index >= 0 && index < static_cast<int>(tile_color::palette_size())) {
                 self->select_color(tile_color::palette_at(index));
             }
         }},
    });
}

void FavoriteMacroOverlay::load_config() {
    auto& wc = PanelWidgetManager::instance().get_widget_config(panel_id_);
    auto c = favorite_macro_config_from_json(wc.get_widget_config(widget_id_));
    macro_name_ = c.macro;
    icon_name_ = c.icon;
    icon_color_ = c.color;
    require_confirmation_ = c.require_confirmation;
}

void FavoriteMacroOverlay::persist() {
    FavoriteMacroConfig c{macro_name_, icon_name_, icon_color_, require_confirmation_};
    const nlohmann::json config = favorite_macro_config_to_json(c);
    PanelWidgetManager::instance().save_widget_config(panel_id_, widget_id_, config);
    preview_.apply(config);
    if (on_change_)
        on_change_();
}

void FavoriteMacroOverlay::before_show() {
    load_config();
    lv_subject_set_int(&tab_subject_, 0);
    lv_subject_set_int(&require_confirm_subject_, require_confirmation_ ? 1 : 0);
    refresh_param_defaults_visible();
    populate_macro_list();
    populate_icon_grid();
    tile_color::publish_palette(icon_color_);
    tile_color::publish_icon(effective_icon().c_str());
    show_preview();
    scroll_macro_into_view();
    spdlog::debug("[FavoriteMacroConfig] Opened: widget={}, macro={}", widget_id_, macro_name_);
}

void FavoriteMacroOverlay::repopulate() {
    populate_macro_list();
    populate_icon_grid();
    show_preview();
}

void FavoriteMacroOverlay::show_preview() {
    lv_obj_t* frame =
        overlay_root_ ? lv_obj_find_by_name(overlay_root_, "fav_preview_frame") : nullptr;
    if (!frame) {
        return;
    }
    FavoriteMacroConfig c{macro_name_, icon_name_, icon_color_, require_confirmation_};
    preview_.show(frame, "favorite_macro", favorite_macro_config_to_json(c));
}

void FavoriteMacroOverlay::on_activate() {
    OverlayBase::on_activate();
    preview_.resume();
    scroll_macro_into_view();
}

void FavoriteMacroOverlay::on_deactivating(DeactivateReason /*reason*/) {
    preview_.pause();
}

void FavoriteMacroOverlay::on_dismissed() {
    preview_.stop();
}

void FavoriteMacroOverlay::refresh_param_defaults_visible() {
    const bool has_params =
        !macro_name_.empty() &&
        macro_takes_saved_defaults(MacroParamCache::instance().get(macro_name_).knowledge);
    lv_subject_set_int(&has_param_defaults_subject_, has_params ? 1 : 0);
}

void FavoriteMacroOverlay::open_defaults_editor() {
    auto cached = MacroParamCache::instance().get(macro_name_);
    if (!macro_takes_saved_defaults(cached.knowledge)) {
        // The Options row is hidden for these macros; this guards a stale
        // subject value after the configured macro changed.
        spdlog::debug("[FavoriteMacroOverlay] No defaults editor for '{}' (no parameters)",
                      macro_name_);
        return;
    }

    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        spdlog::warn("[FavoriteMacroOverlay] No active screen for the defaults editor");
        return;
    }

    std::string name = macro_name_;
    param_modal_.show_for_defaults(screen, name, cached.params,
                                   MacroParamDefaults::instance().get(name),
                                   [name](const MacroParamDefaultRecord& record) {
                                       MacroParamDefaults::instance().set(name, record);
                                   });
}

void FavoriteMacroOverlay::populate_macro_list() {
    lv_obj_t* list =
        overlay_root_ ? helix::ui::find_required(overlay_root_, "macro_list", get_name()) : nullptr;
    if (!list) {
        return;
    }
    helix::ui::safe_clean_children(list);
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[FavoriteMacroOverlay] No API available for macro list");
        return;
    }

    listed_macros_ = pickable_macro_names(api->hardware().macros());
    const std::string row_height = std::to_string(theme_manager_get_spacing("touch_target_min"));
    for (std::size_t i = 0; i < listed_macros_.size(); ++i) {
        const std::string& macro = listed_macros_[i];
        const std::string display = get_display_name(macro, DeviceType::MACRO);
        helix::ui::create_picker_option_row(
            list, display.c_str(), kMacroChoiceSubject, static_cast<int>(i),
            [this, tok = object_lifetime_.token(), macro]() {
                if (!tok.expired()) { // L081_OK: a row click runs on the main thread
                    select_macro(macro);
                }
            },
            {"height", row_height.c_str()});
    }
    publish_macro_choice();
    spdlog::debug("[FavoriteMacroOverlay] Populated macro list ({} macros)", listed_macros_.size());
}

void FavoriteMacroOverlay::scroll_macro_into_view() {
    lv_obj_t* list = overlay_root_ ? lv_obj_find_by_name(overlay_root_, "macro_list") : nullptr;
    const auto it = std::find(listed_macros_.begin(), listed_macros_.end(), macro_name_);
    if (!list || it == listed_macros_.end()) {
        return;
    }
    // The list has its height only once the whole panel is laid out.
    lv_obj_update_layout(overlay_root_);
    lv_obj_scroll_to_view(lv_obj_get_child(list, static_cast<int>(it - listed_macros_.begin())),
                          LV_ANIM_OFF);
}

std::string FavoriteMacroOverlay::effective_icon() const {
    return icon_name_.empty() ? "play" : icon_name_;
}

void FavoriteMacroOverlay::populate_icon_grid() {
    lv_obj_t* grid =
        overlay_root_ ? helix::ui::find_required(overlay_root_, "icon_grid", get_name()) : nullptr;
    if (!grid) {
        return;
    }
    helix::ui::safe_clean_children(grid);
    helix::ui::populate_icon_grid(grid, kCuratedIcons, kCuratedIconCount, effective_icon(),
                                  [this](const char* name) { select_icon(name); });
}

void FavoriteMacroOverlay::publish_macro_choice() {
    const auto it = std::find(listed_macros_.begin(), listed_macros_.end(), macro_name_);
    helix::ui::set_choice(kMacroChoiceSubject,
                          it == listed_macros_.end()
                              ? -1
                              : static_cast<int>(std::distance(listed_macros_.begin(), it)));
}

void FavoriteMacroOverlay::refresh_highlights() {
    publish_macro_choice();
    if (lv_obj_t* grid =
            overlay_root_ ? lv_obj_find_by_name(overlay_root_, "icon_grid") : nullptr) {
        helix::ui::refresh_icon_grid(grid, effective_icon());
    }
    tile_color::publish_selection(icon_color_);
    tile_color::publish_icon(effective_icon().c_str());
}

void FavoriteMacroOverlay::select_macro(const std::string& name) {
    macro_name_ = name;
    persist();
    refresh_highlights();
    // The "Default Parameters" row follows the new macro's parameter knowledge.
    refresh_param_defaults_visible();
    spdlog::info("[FavoriteMacroOverlay] Selected macro: {}", name);
}

void FavoriteMacroOverlay::select_icon(const std::string& name) {
    icon_name_ = (name == "play") ? "" : name;
    persist();
    refresh_highlights();
    spdlog::info("[FavoriteMacroOverlay] Selected icon: {}",
                 icon_name_.empty() ? "play (default)" : icon_name_);
}

void FavoriteMacroOverlay::select_color(uint32_t color) {
    icon_color_ = color;
    persist();
    refresh_highlights();
    spdlog::info("[FavoriteMacroOverlay] Selected color: 0x{:06X}", color);
}

void FavoriteMacroOverlay::select_require_confirmation(bool enabled) {
    require_confirmation_ = enabled;
    persist();
    spdlog::info("[FavoriteMacroOverlay] Require confirmation: {}", enabled ? "on" : "off");
}

} // namespace helix
