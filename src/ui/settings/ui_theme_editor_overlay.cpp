// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_theme_editor_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_color_picker_view.h"
#include "ui_event_safety.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_panel_common.h"
#include "ui_settings_appearance.h"
#include "ui_toast_manager.h"

#include "border_radius_sizes.h"
#include "color_utils.h"
#include "core/timer_guard.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl.h"
#include "settings_manager.h"
#include "system/usage_actions.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

using namespace helix;

namespace {
/// The role the editor opens on: Primary, the color a theme is known by.
constexpr int kFirstEditedRole = 8;
constexpr uint32_t kPreviewDelayMs = 150;
/// A bar at or above this brightness (0-255) carries dark text.
constexpr int kLightBarBrightness = 128;
/// The role bars' names, in ModePalette::color_names() order.
constexpr std::array<const char*, 16> kRoleNames = {
    "Screen",     "Overlay",     "Card",    "Elevated",  "Border",   "Text",
    "Text muted", "Text subtle", "Primary", "Secondary", "Tertiary", "Info",
    "Success",    "Warning",     "Danger",  "Focus"};
std::string sanitize_filename(const std::string& name) {
    std::string result;
    result.reserve(name.size());

    for (char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            // Keep alphanumeric characters, convert to lowercase
            result += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else if (c == ' ' || c == '-' || c == '_') {
            // Replace spaces and dashes with underscores
            if (!result.empty() && result.back() != '_') {
                result += '_';
            }
        }
        // Skip all other characters (punctuation, special chars, etc.)
    }

    while (!result.empty() && result.back() == '_') {
        result.pop_back();
    }

    // Limit length
    constexpr size_t kMaxFilenameLen = 32;
    if (result.size() > kMaxFilenameLen) {
        result.resize(kMaxFilenameLen);
        while (!result.empty() && result.back() == '_') {
            result.pop_back();
        }
    }

    return result;
}

std::string generate_unique_filename(const std::string& base_name, const std::string& themes_dir) {
    struct stat st {};

    // Free: no user file by that name, and no shipped theme it would hide.
    auto free = [&st, &themes_dir](const std::string& candidate) {
        const std::string filepath = themes_dir + "/" + candidate + ".json";
        return stat(filepath.c_str(), &st) != 0 && !helix::has_default_theme(candidate);
    };
    if (free(base_name)) {
        return base_name;
    }

    // Append numbers until we find an available name
    for (int i = 2; i < 100; ++i) {
        const std::string candidate = base_name + "_" + std::to_string(i);
        if (free(candidate)) {
            return candidate;
        }
    }

    // Fallback: use timestamp
    auto now = std::chrono::system_clock::now();
    auto epoch = now.time_since_epoch();
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(epoch).count();

    return base_name + "_" + std::to_string(seconds);
}

} // namespace

namespace helix::settings {

void apply_as_active_theme(const helix::ThemeData& theme) {
    // Persist as active theme and apply live (no restart needed)
    DisplaySettingsManager::instance().set_theme_name(theme.filename);
    theme_manager_apply_theme(theme, theme_manager_is_dark_mode());
    get_appearance_settings_overlay().sync_explorer_to_active_theme();
}

bool save_and_apply_theme(const helix::ThemeData& theme) {
    const std::string filepath = helix::get_themes_directory() + "/" + theme.filename + ".json";
    if (!helix::save_theme_to_file(theme, filepath)) {
        spdlog::error("[Theme Editor] Failed to save theme to '{}'", filepath);
        return false;
    }
    apply_as_active_theme(theme);
    spdlog::info("[Theme Editor] Theme '{}' saved as {}.json and applied live", theme.name,
                 theme.filename);
    return true;
}

std::string new_theme_filename(const std::string& name, const std::string& themes_dir) {
    std::string base = sanitize_filename(name);
    if (base.empty()) {
        base = "custom_theme";
    }
    return generate_unique_filename(base, themes_dir);
}

const char* theme_role_label(size_t index) {
    return index < kRoleNames.size() ? kRoleNames[index] : "";
}

} // namespace helix::settings

helix::ModePalette& ThemeEditorOverlay::get_active_palette() {
    // Edit dark or light palette based on editing mode (set by caller)
    return editing_dark_mode_ ? editing_theme_.dark : editing_theme_.light;
}

const helix::ModePalette& ThemeEditorOverlay::get_active_palette() const {
    return editing_dark_mode_ ? editing_theme_.dark : editing_theme_.light;
}

void ThemeEditorOverlay::set_editing_dark_mode(bool is_dark) {
    editing_dark_mode_ = is_dark;
    spdlog::debug("[ThemeEditorOverlay] Editing {} palette", is_dark ? "dark" : "light");
}

namespace {
/// The widget spacing slider's readout, one name per step; publish_property_values()
/// translates it.
const char* widget_spacing_name(int step) {
    switch (std::clamp(step, 0, helix::kMaxWidgetSpacing)) {
    case 0:
        return "Standard";
    case 1:
        return "Roomy";
    default:
        return "Spacious";
    }
}

// Never called: it puts the names above where the translation extractor finds them.
[[maybe_unused]] void widget_spacing_translation_hints() {
    (void)lv_tr("Standard");
    (void)lv_tr("Roomy");
    (void)lv_tr("Spacious");
}
} // namespace

// OVERLAYBASE IMPLEMENTATION

ThemeEditorOverlay::~ThemeEditorOverlay() {
    cancel_preview_timer();
    deinit_subjects();
}

void ThemeEditorOverlay::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_STRING(title_subject_, title_buf_, lv_tr("Edit Theme Colors"),
                                  "theme_editor_title", subjects_);
        UI_MANAGED_SUBJECT_INT(dirty_subject_, 0, "theme_editor_dirty", subjects_);
        UI_MANAGED_SUBJECT_STRING(radius_name_subject_, radius_name_buf_, "",
                                  "theme_editor_radius_name", subjects_);
        UI_MANAGED_SUBJECT_INT(border_width_subject_, 0, "theme_editor_border_width", subjects_);
        UI_MANAGED_SUBJECT_INT(border_opacity_subject_, 0, "theme_editor_border_opacity",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(shadow_subject_, 0, "theme_editor_shadow", subjects_);
        UI_MANAGED_SUBJECT_STRING(spacing_name_subject_, spacing_name_buf_, "",
                                  "theme_editor_spacing_name", subjects_);
        UI_MANAGED_SUBJECT_INT(separate_cards_subject_, 0, "theme_editor_separate_cards",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(button_style_subject_, 0, "theme_editor_button_style", subjects_);
        UI_MANAGED_SUBJECT_INT(progress_style_subject_, 0, "theme_editor_progress_style",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(background_style_subject_, 0, "theme_editor_background_style",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(card_corners_subject_, 0, "theme_editor_card_corners", subjects_);
        UI_MANAGED_SUBJECT_INT(small_text_subject_, 0, "theme_editor_small_text", subjects_);
        UI_MANAGED_SUBJECT_STRING(button_radius_name_subject_, button_radius_name_buf_, "",
                                  "theme_editor_button_radius_name", subjects_);
        UI_MANAGED_SUBJECT_STRING(save_as_status_subject_, save_as_status_buf_, "",
                                  "theme_save_as_status", subjects_);
        UI_MANAGED_SUBJECT_INT(save_as_status_shown_subject_, 0, "theme_save_as_status_shown",
                               subjects_);
        UI_MANAGED_SUBJECT_INT(role_selected_subject_, kFirstEditedRole,
                               "theme_editor_role_selected", subjects_);
    });
}

void ThemeEditorOverlay::deinit_subjects() {
    deinit_subjects_base(subjects_);
}

lv_obj_t* ThemeEditorOverlay::create(lv_obj_t* parent) {
    // The role bars bind their subjects by name as the XML is built.
    const size_t roles = helix::ModePalette::color_names().size();
    swatch_color_pool_.ensure_size(roles);
    role_name_pool_.ensure_size(roles);
    role_hex_pool_.ensure_size(roles);
    role_light_pool_.ensure_size(roles);
    for (size_t i = 0; i < roles && i < kRoleNames.size(); ++i) {
        role_name_pool_.set_string(i, lv_tr(kRoleNames[i]));
    }
    update_swatch_colors();
    // The header's Grid | Sliders switch binds the picker's subjects as it is
    // built, before the picker attaches.
    helix::ui::ensure_color_picker_view_subjects();

    // Create overlay root from XML (uses theme_editor_overlay component)
    overlay_root_ = helix::ui::create_xml_hidden(parent, "theme_editor_overlay");
    if (!overlay_root_) {
        spdlog::error("[{}] Failed to create overlay from XML", get_name());
        return nullptr;
    }

    panel_ = helix::ui::find_required(overlay_root_, "overlay_content", get_name());

    // The picker sits in the page with no readout (the selected role bar is
    // one) and its switch in the header (theme_editor_overlay.xml).
    lv_obj_t* picker_host = helix::ui::find_required(overlay_root_, "theme_picker", get_name());
    if (picker_host) {
        helix::ui::ColorPickerConfig cfg;
        cfg.palette = helix::ColorPalette::Theme;
        cfg.strip = helix::ui::ColorStrip::Custom;
        cfg.strip_caption = lv_tr("This theme");
        cfg.custom_strip = [this] { return theme_colors(); };
        cfg.compact_strip = true;
        picker_.attach(picker_host, 0x808080, cfg);
        picker_.on_change([this](uint32_t rgb) { handle_role_color(rgb); });
    }

    spdlog::debug("[{}] Created overlay", get_name());
    return overlay_root_;
}

void ThemeEditorOverlay::register_callbacks() {
    helix::ui::ThemeEditorMenu::register_callbacks();
    register_xml_callbacks({
        // Swatch click callback for color editing
        {"on_theme_swatch_clicked",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_swatch_click(
                 helix::ui::event_user_int(e).value_or(-1));
         }},
        // Unified slider callback for property adjustments; user_data names the property
        {"on_theme_property_changed",
         [](lv_event_t* e) {
             const char* property = static_cast<const char*>(lv_event_get_user_data(e));
             if (!property) {
                 return;
             }
             int value = lv_slider_get_value(lv_event_get_current_target_obj(e));
             auto& editor = get_theme_editor_overlay();
             if (strcmp(property, "border_radius") == 0) {
                 editor.handle_border_radius_changed(value);
             } else if (strcmp(property, "border_width") == 0) {
                 editor.handle_border_width_changed(value);
             } else if (strcmp(property, "border_opacity") == 0) {
                 editor.handle_border_opacity_changed(value);
             } else if (strcmp(property, "shadow") == 0) {
                 editor.handle_shadow_intensity_changed(value);
             } else if (strcmp(property, "widget_spacing") == 0) {
                 editor.handle_widget_spacing_changed(value);
             } else if (strcmp(property, "button_radius") == 0) {
                 editor.handle_button_radius_changed(value);
             }
         }},
        {"on_theme_button_style_changed",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_button_style_changed(
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_current_target_obj(e))));
         }},
        {"on_theme_progress_style_changed",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_progress_style_changed(
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_current_target_obj(e))));
         }},
        {"on_theme_background_style_changed",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_look_changed(
                 "background_style",
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_current_target_obj(e))));
         }},
        {"on_theme_card_corners_changed",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_look_changed(
                 "card_corners",
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_current_target_obj(e))));
         }},
        {"on_theme_small_text_changed",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_look_changed(
                 "small_text",
                 static_cast<int>(lv_dropdown_get_selected(lv_event_get_current_target_obj(e))));
         }},
        {"on_theme_separate_cards_changed",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_separate_cards_changed(
                 lv_obj_has_state(lv_event_get_current_target_obj(e), LV_STATE_CHECKED));
         }},
        // The header's back button: unsaved edits get a discard prompt first
        {"on_theme_back_clicked", on_back_clicked},
        // Action button callbacks
        {"on_theme_save_clicked",
         [](lv_event_t*) { get_theme_editor_overlay().handle_save_clicked(); }},
        {"on_theme_more_clicked",
         [](lv_event_t* e) {
             get_theme_editor_overlay().handle_more_clicked(lv_event_get_current_target_obj(e));
         }},
        {"on_theme_save_as_confirm",
         [](lv_event_t*) { get_theme_editor_overlay().handle_save_as_confirm(); }},
        {"on_theme_save_as_cancel",
         [](lv_event_t*) {
             auto& overlay = get_theme_editor_overlay();
             if (overlay.save_as_dialog_) {
                 Modal::hide(overlay.save_as_dialog_);
                 overlay.save_as_dialog_ = nullptr;
             }
         }},
    });
}

void ThemeEditorOverlay::on_activate() {
    OverlayBase::on_activate();

    // Load the current theme for editing
    // (Theme selection happens in the preview overlay's dropdown, not here)
    std::string theme_name = DisplaySettingsManager::instance().get_theme_name();
    load_theme(theme_name);

    spdlog::debug("[{}] Activated", get_name());
}

void ThemeEditorOverlay::on_deactivating(DeactivateReason reason) {
    // The menu hangs off the screen, not the overlay: left up, its Reset would
    // act on an editor no longer on screen.
    hide_more_menu();
    OverlayBase::on_deactivating(reason);
}

void ThemeEditorOverlay::cleanup() {
    spdlog::debug("[{}] Cleanup", get_name());

    cancel_preview_timer();
    hide_more_menu();
    picker_.detach();

    // Clean up discard confirmation dialog if showing
    if (discard_dialog_) {
        Modal::hide(discard_dialog_);
        discard_dialog_ = nullptr;
    }
    pending_discard_action_ = nullptr;

    // Clean up save as dialog if showing
    if (save_as_dialog_) {
        Modal::hide(save_as_dialog_);
        save_as_dialog_ = nullptr;
    }

    panel_ = nullptr;

    OverlayBase::cleanup();
}

void ThemeEditorOverlay::on_ui_destroyed() {
    // The tree is gone: nothing may reach the role bars, and a dialog opened
    // from them has no owner left.
    cancel_preview_timer();
    hide_more_menu();
    picker_.detach();
    if (discard_dialog_) {
        Modal::hide(discard_dialog_);
        discard_dialog_ = nullptr;
    }
    pending_discard_action_ = nullptr;
    if (save_as_dialog_) {
        Modal::hide(save_as_dialog_);
        save_as_dialog_ = nullptr;
    }
    swatch_color_pool_.reclaim();
    panel_ = nullptr;
}

// THEME EDITOR API

void ThemeEditorOverlay::load_theme(const std::string& filename) {
    // Pass just the theme name - load_theme_from_file() handles path resolution
    helix::ThemeData loaded = helix::load_theme_from_file(filename);
    if (!loaded.is_valid()) {
        spdlog::error("[{}] Failed to load theme '{}'", get_name(), filename);
        return;
    }

    // Store both copies - editing and original for revert
    editing_theme_ = loaded;
    original_theme_ = loaded;

    // Clear dirty state since we just loaded
    clear_dirty();

    update_swatch_colors();

    update_property_sliders();

    // Apply editing theme colors to editor UI elements (sliders, buttons, etc.)
    // This ensures consistent styling from the start, not just after user interaction
    theme_manager_preview(editing_theme_);

    spdlog::info("[{}] Loaded theme '{}' for editing", get_name(), loaded.name);
}

// PRIVATE HELPERS

void ThemeEditorOverlay::update_swatch_colors() {
    for (size_t i = 0; i < swatch_color_pool_.size(); ++i) {
        publish_role(i);
    }
    if (picker_.attached()) {
        picker_.refresh_strip();
        select_role(editing_color_index_ >= 0 ? editing_color_index_ : kFirstEditedRole);
    }
}

void ThemeEditorOverlay::update_property_sliders() {
    publish_property_values();
    if (!overlay_root_) {
        return;
    }

    lv_obj_t* radius_row = helix::ui::find_required(overlay_root_, "row_border_radius", get_name());
    lv_obj_t* radius_slider = helix::ui::find_required(radius_row, "slider", get_name());
    if (radius_slider) {
        lv_slider_set_value(radius_slider, editing_theme_.properties.border_radius_size,
                            LV_ANIM_OFF);
    }

    lv_obj_t* width_row = helix::ui::find_required(overlay_root_, "row_border_width", get_name());
    lv_obj_t* width_slider = helix::ui::find_required(width_row, "slider", get_name());
    if (width_slider) {
        lv_slider_set_value(width_slider, editing_theme_.properties.border_width, LV_ANIM_OFF);
    }

    lv_obj_t* opacity_row =
        helix::ui::find_required(overlay_root_, "row_border_opacity", get_name());
    lv_obj_t* opacity_slider = helix::ui::find_required(opacity_row, "slider", get_name());
    if (opacity_slider) {
        lv_slider_set_value(opacity_slider, editing_theme_.properties.border_opacity, LV_ANIM_OFF);
    }

    lv_obj_t* shadow_row =
        helix::ui::find_required(overlay_root_, "row_shadow_intensity", get_name());
    lv_obj_t* shadow_slider = helix::ui::find_required(shadow_row, "slider", get_name());
    if (shadow_slider) {
        lv_slider_set_value(shadow_slider, editing_theme_.properties.shadow_intensity, LV_ANIM_OFF);
    }

    lv_obj_t* spacing_row =
        helix::ui::find_required(overlay_root_, "row_widget_spacing", get_name());
    lv_obj_t* spacing_slider = helix::ui::find_required(spacing_row, "slider", get_name());
    if (spacing_slider) {
        lv_slider_set_value(spacing_slider, editing_theme_.properties.widget_spacing, LV_ANIM_OFF);
    }

    sync_button_radius_slider();

    spdlog::debug("[{}] Property sliders updated: border_radius_size={} ({}), border_width={}, "
                  "border_opacity={}, shadow_intensity={}",
                  get_name(), editing_theme_.properties.border_radius_size,
                  helix::BorderRadiusSizes::name(editing_theme_.properties.border_radius_size),
                  editing_theme_.properties.border_width, editing_theme_.properties.border_opacity,
                  editing_theme_.properties.shadow_intensity);
}

// The slider rows' readouts bind these.
void ThemeEditorOverlay::publish_property_values() {
    if (!subjects_initialized_) {
        return;
    }
    const auto& props = editing_theme_.properties;
    lv_subject_set_string(&radius_name_subject_,
                          lv_tr(helix::BorderRadiusSizes::name(props.border_radius_size)));
    lv_subject_set_int(&border_width_subject_, props.border_width);
    lv_subject_set_int(&border_opacity_subject_, props.border_opacity);
    lv_subject_set_int(&shadow_subject_, props.shadow_intensity);
    lv_subject_set_string(&spacing_name_subject_, lv_tr(widget_spacing_name(props.widget_spacing)));
    lv_subject_set_int(&separate_cards_subject_,
                       props.card_style == helix::CardStyle::Separate ? 1 : 0);
    lv_subject_set_int(&button_style_subject_, static_cast<int>(props.button_style));
    lv_subject_set_int(&progress_style_subject_, static_cast<int>(props.progress_style));
    lv_subject_set_int(&background_style_subject_, static_cast<int>(props.background_style));
    lv_subject_set_int(&card_corners_subject_, static_cast<int>(props.card_corners));
    lv_subject_set_int(&small_text_subject_, static_cast<int>(props.small_text));
    lv_subject_set_string(&button_radius_name_subject_, lv_tr(helix::BorderRadiusSizes::name(
                                                            props.effective_button_radius_size())));
}

void ThemeEditorOverlay::sync_button_radius_slider() {
    if (!overlay_root_) {
        return;
    }
    lv_obj_t* row = helix::ui::find_required(overlay_root_, "row_button_radius", get_name());
    lv_obj_t* slider = helix::ui::find_required(row, "slider", get_name());
    if (slider) {
        lv_slider_set_value(slider, editing_theme_.properties.effective_button_radius_size(),
                            LV_ANIM_OFF);
    }
}

void ThemeEditorOverlay::mark_dirty() {
    if (!dirty_) {
        dirty_ = true;
        update_title_dirty_indicator();
        spdlog::debug("[{}] Theme marked as dirty (unsaved changes)", get_name());
    }
}

void ThemeEditorOverlay::clear_dirty() {
    if (dirty_) {
        dirty_ = false;
        update_title_dirty_indicator();
        spdlog::trace("[{}] Dirty state cleared", get_name());
    }
}

void ThemeEditorOverlay::update_title_dirty_indicator() {
    if (!subjects_initialized_) {
        return;
    }
    // The header title and the Save button bind these
    lv_subject_set_string(&title_subject_, dirty_ ? lv_tr("Edit Theme Colors (Modified)")
                                                  : lv_tr("Edit Theme Colors"));
    lv_subject_set_int(&dirty_subject_, dirty_ ? 1 : 0);
}

void ThemeEditorOverlay::show_save_as_status(const char* text) {
    if (!subjects_initialized_) {
        return;
    }
    lv_subject_set_string(&save_as_status_subject_, text);
    lv_subject_set_int(&save_as_status_shown_subject_, text[0] != '\0' ? 1 : 0);
}

// BACK BUTTON

void ThemeEditorOverlay::on_back_clicked(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[ThemeEditorOverlay] on_back_clicked");
    static_cast<void>(lv_event_get_current_target(e));
    get_theme_editor_overlay().handle_back_clicked();
    LVGL_SAFE_EVENT_CB_END();
}

void ThemeEditorOverlay::handle_back_clicked() {
    if (dirty_) {
        // Show confirmation before closing
        show_discard_confirmation([this]() { close(); });
    } else {
        // Not dirty, close immediately
        helix::nav::go_back();
    }
}

// INSTANCE HANDLERS - Slider Property Changes

// Translation hints for border radius size names (dynamic lookup via BorderRadiusSizes::name()).
// These are never called — they exist so the translation extractor can find the strings.
// clang-format off
[[maybe_unused]] static void border_radius_translation_hints_() {
    (void)lv_tr("None"); (void)lv_tr("Minimal"); (void)lv_tr("Subtle"); (void)lv_tr("Soft");
    (void)lv_tr("Rounded"); (void)lv_tr("Bold"); (void)lv_tr("Pill"); (void)lv_tr("Full");
}
// clang-format on

void ThemeEditorOverlay::handle_widget_spacing_changed(int value) {
    editing_theme_.properties.widget_spacing = std::clamp(value, 0, helix::kMaxWidgetSpacing);
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Widget spacing changed to {}", get_name(),
                  editing_theme_.properties.widget_spacing);
}

void ThemeEditorOverlay::handle_separate_cards_changed(bool separate) {
    editing_theme_.properties.card_style =
        separate ? helix::CardStyle::Separate : helix::CardStyle::Fused;
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Separate cards {}", get_name(), separate ? "on" : "off");
}

void ThemeEditorOverlay::handle_button_style_changed(int index) {
    editing_theme_.properties.button_style = static_cast<helix::ButtonStyle>(
        std::clamp(index, 0, static_cast<int>(helix::ButtonStyle::Outline)));
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Button style changed to {}", get_name(),
                  helix::button_style_keyword(editing_theme_.properties.button_style));
}

void ThemeEditorOverlay::handle_progress_style_changed(int index) {
    editing_theme_.properties.progress_style = static_cast<helix::ProgressStyle>(
        std::clamp(index, 0, static_cast<int>(helix::ProgressStyle::Glass)));
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Progress style changed to {}", get_name(),
                  helix::progress_style_keyword(editing_theme_.properties.progress_style));
}

void ThemeEditorOverlay::handle_look_changed(const char* property, int index) {
    if (!property) {
        return;
    }
    auto& props = editing_theme_.properties;
    const bool second = index == 1; // each of these has two choices
    if (strcmp(property, "background_style") == 0) {
        props.background_style =
            second ? helix::BackgroundStyle::Paper : helix::BackgroundStyle::Plain;
    } else if (strcmp(property, "card_corners") == 0) {
        props.card_corners = second ? helix::CardCorners::Crossed : helix::CardCorners::Plain;
    } else if (strcmp(property, "small_text") == 0) {
        props.small_text =
            second ? helix::SmallTextFace::Technical : helix::SmallTextFace::Standard;
    }
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] {} changed to {}", get_name(), property, index);
}

void ThemeEditorOverlay::handle_button_radius_changed(int value) {
    const int clamped = std::clamp(value, 0, helix::BorderRadiusSizes::count() - 1);
    if (clamped == editing_theme_.properties.effective_button_radius_size()) {
        return; // the slider following the border radius, not an edit
    }
    editing_theme_.properties.button_radius_size = clamped;
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Button radius size changed to {} ({})", get_name(), clamped,
                  helix::BorderRadiusSizes::name(clamped));
}

void ThemeEditorOverlay::handle_border_radius_changed(int value) {
    int clamped = std::clamp(value, 0, helix::BorderRadiusSizes::count() - 1);
    editing_theme_.properties.border_radius_size = clamped;
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    // Buttons without a radius of their own follow the corners.
    sync_button_radius_slider();
    spdlog::debug("[{}] Border radius size changed to {} ({})", get_name(), clamped,
                  helix::BorderRadiusSizes::name(clamped));
}

void ThemeEditorOverlay::handle_border_width_changed(int value) {
    editing_theme_.properties.border_width = value;
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Border width changed to {}", get_name(), value);
}

void ThemeEditorOverlay::handle_border_opacity_changed(int value) {
    editing_theme_.properties.border_opacity = value;
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Border opacity changed to {}", get_name(), value);
}

void ThemeEditorOverlay::handle_shadow_intensity_changed(int value) {
    editing_theme_.properties.shadow_intensity = value;
    mark_dirty();
    theme_manager_preview(editing_theme_);
    publish_property_values();
    spdlog::debug("[{}] Shadow intensity changed to {}", get_name(), value);
}

// INSTANCE HANDLERS - Action Buttons

void ThemeEditorOverlay::handle_save_clicked() {
    if (!editing_theme_.is_valid()) {
        spdlog::error("[{}] Cannot save - editing theme is invalid", get_name());
        return;
    }

    if (helix::settings::save_and_apply_theme(editing_theme_)) {
        helix::usage::count(helix::usage::Action::ThemeSaved);
        clear_dirty();
        original_theme_ = editing_theme_;
        // Close the editor overlay
        helix::nav::go_back();
    }
}

void ThemeEditorOverlay::handle_save_as_clicked() {
    show_save_as_dialog();
}

void ThemeEditorOverlay::handle_more_clicked(lv_obj_t* anchor) {
    if (!anchor || more_menu_.is_visible()) {
        return;
    }
    more_menu_.set_action_callback([this](int action, int /*item*/) {
        if (action == helix::ui::ThemeEditorMenu::kActionReset) {
            handle_reset_clicked();
        } else if (action == helix::ui::ThemeEditorMenu::kActionSaveAs) {
            handle_save_as_clicked();
        }
    });
    more_menu_.show_below_widget(lv_obj_get_screen(anchor), anchor);
}

void ThemeEditorOverlay::hide_more_menu() {
    more_menu_.set_action_callback(nullptr);
    more_menu_.hide();
}

void ThemeEditorOverlay::handle_reset_clicked() {
    // Check if this theme has a default we can reset to
    if (helix::has_default_theme(editing_theme_.filename)) {
        // Built-in theme: Show confirmation and reset to defaults
        if (dirty_) {
            show_discard_confirmation([this]() { perform_reset_to_default(); });
        } else {
            perform_reset_to_default();
        }
    } else {
        // User-created theme: Revert to original loaded state
        if (dirty_) {
            show_discard_confirmation([this]() {
                // Restore original theme
                editing_theme_ = original_theme_;
                clear_dirty();

                update_swatch_colors();
                update_property_sliders();

                // Preview the original theme
                theme_manager_preview(editing_theme_);

                spdlog::info("[{}] User theme reverted to last saved state", get_name());
                ToastManager::instance().show(ToastSeverity::INFO,
                                              "Theme reverted to last saved state");
            });
        } else {
            // Not dirty, no changes to revert
            spdlog::debug("[{}] No changes to revert", get_name());
            ToastManager::instance().show(ToastSeverity::INFO, lv_tr("No changes to revert"));
        }
    }
}

void ThemeEditorOverlay::perform_reset_to_default() {
    auto result = helix::reset_theme_to_default(editing_theme_.filename);
    if (!result) {
        spdlog::error("[{}] Failed to reset theme to default", get_name());
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Failed to reset theme"));
        return;
    }

    editing_theme_ = *result;
    original_theme_ = *result;
    clear_dirty();

    update_swatch_colors();
    update_property_sliders();

    // Preview the default theme
    theme_manager_preview(editing_theme_);

    spdlog::info("[{}] Theme '{}' reset to defaults", get_name(), editing_theme_.name);
    ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Theme reset to defaults"));
}

// COLOR PICKER, DIALOGS

void ThemeEditorOverlay::handle_swatch_click(int palette_index) {
    if (palette_index < 0 || palette_index >= static_cast<int>(swatch_color_pool_.size())) {
        spdlog::warn("[{}] handle_swatch_click: invalid index {}", get_name(), palette_index);
        return;
    }
    select_role(palette_index);
}

void ThemeEditorOverlay::select_role(int palette_index) {
    if (palette_index < 0 ||
        palette_index >= static_cast<int>(helix::ModePalette::color_names().size())) {
        return;
    }
    editing_color_index_ = palette_index;
    lv_subject_set_int(&role_selected_subject_, palette_index);
    const uint32_t rgb =
        helix::parse_hex_color(get_active_palette().at(static_cast<size_t>(palette_index)))
            .value_or(0x808080);
    picker_.set_label(static_cast<size_t>(palette_index) < kRoleNames.size()
                          ? lv_tr(kRoleNames[static_cast<size_t>(palette_index)])
                          : "");
    picker_.set_color(rgb);
    if (overlay_root_) {
        const std::string name = "role_" + std::to_string(palette_index);
        if (lv_obj_t* bar = lv_obj_find_by_name(overlay_root_, name.c_str())) {
            // The list scrolls inside the page; measure it first, since a
            // freshly built page has no layout yet.
            lv_obj_update_layout(overlay_root_);
            lv_obj_scroll_to_view(bar, LV_ANIM_OFF);
        }
    }
    spdlog::debug("[{}] Editing role {}", get_name(), palette_index);
}

void ThemeEditorOverlay::handle_role_color(uint32_t rgb) {
    if (editing_color_index_ < 0 ||
        editing_color_index_ >= static_cast<int>(helix::ModePalette::color_names().size())) {
        return;
    }
    const auto i = static_cast<size_t>(editing_color_index_);
    get_active_palette().at(i) = helix::color_to_hex_string(rgb);
    publish_role(i);
    picker_.refresh_strip();
    mark_dirty();
    schedule_preview();
}

void ThemeEditorOverlay::publish_role(size_t i) {
    if (i >= swatch_color_pool_.size()) {
        return;
    }
    const std::string& hex = get_active_palette().at(i);
    if (hex.empty()) {
        return;
    }
    const lv_color_t color = theme_manager_parse_hex_color(hex.c_str());
    swatch_color_pool_.set_color(i, lv_color_to_u32(color) & 0xFFFFFF);
    if (i < role_hex_pool_.size()) {
        role_hex_pool_.set_string(i, hex);
        role_light_pool_.set_int(i, theme_compute_brightness(color) >= kLightBarBrightness ? 1 : 0);
    }
}

std::vector<uint32_t> ThemeEditorOverlay::theme_colors() const {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < helix::ModePalette::color_names().size(); ++i) {
        if (const auto rgb = helix::parse_hex_color(get_active_palette().at(i))) {
            out.push_back(*rgb);
        }
    }
    return out;
}

void ThemeEditorOverlay::schedule_preview() {
    if (preview_timer_) {
        lv_timer_reset(preview_timer_);
        return;
    }
    preview_timer_ = lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<ThemeEditorOverlay*>(lv_timer_get_user_data(t));
            self->preview_timer_ = nullptr;
            theme_manager_preview(self->editing_theme_);
        },
        kPreviewDelayMs, this);
    lv_timer_set_repeat_count(preview_timer_, 1);
}

void ThemeEditorOverlay::cancel_preview_timer() {
    if (preview_timer_) {
        helix::ui::lv_timer_cancel_safe(preview_timer_);
        preview_timer_ = nullptr;
    }
}

void ThemeEditorOverlay::show_save_as_dialog() {
    // Close existing dialog if any
    if (save_as_dialog_) {
        Modal::hide(save_as_dialog_);
        save_as_dialog_ = nullptr;
    }

    // No error line from a previous attempt
    show_save_as_status("");

    save_as_dialog_ = helix::ui::ComponentModal::show_owned("theme_save_as_modal");
    if (!save_as_dialog_) {
        spdlog::error("[{}] Failed to show Save As dialog", get_name());
        return;
    }

    // Find and configure the textarea
    // required-names: theme_save_as_modal
    lv_obj_t* input = helix::ui::find_required(save_as_dialog_, "theme_name_input", get_name());
    if (input) {
        // Pre-fill with current theme name as suggestion
        std::string suggested_name = editing_theme_.name + " Copy";
        lv_textarea_set_text(input, suggested_name.c_str());
        lv_textarea_set_cursor_pos(input, LV_TEXTAREA_CURSOR_LAST);

        // Register with keyboard manager for on-screen keyboard
        helix::ui::modal_register_keyboard(save_as_dialog_, input);
    }

    spdlog::debug("[{}] Showing Save As dialog", get_name());
}

void ThemeEditorOverlay::show_discard_confirmation(std::function<void()> on_discard) {
    // Store the action to execute if user confirms discard
    pending_discard_action_ = std::move(on_discard);

    // The dialog closes itself on either button, so discard_dialog_ exists only
    // for the force-close path that runs when the overlay deactivates.
    helix::ui::ConfirmOptions opts;
    opts.on_cancel = [] {
        auto& overlay = get_theme_editor_overlay();
        overlay.discard_dialog_ = nullptr;
        overlay.pending_discard_action_ = nullptr;
        spdlog::debug("[ThemeEditorOverlay] Discard cancelled by user");
    };
    opts.on_dismiss = [] {
        // Backdrop tap / ESC resolves the pending action the same way cancel
        // does - without this the stored action would leak.
        auto& overlay = get_theme_editor_overlay();
        overlay.discard_dialog_ = nullptr;
        overlay.pending_discard_action_ = nullptr;
    };
    discard_dialog_ = helix::ui::modal_confirm(
        lv_tr("Discard Changes?"), lv_tr("You have unsaved changes. Discard them?"),
        ModalSeverity::Warning, lv_tr("Discard"),
        [] {
            auto& overlay = get_theme_editor_overlay();
            overlay.discard_dialog_ = nullptr;
            if (overlay.pending_discard_action_) {
                auto action = std::move(overlay.pending_discard_action_);
                overlay.pending_discard_action_ = nullptr;
                action();
            }
        },
        opts);

    if (!discard_dialog_) {
        spdlog::error("[{}] Failed to show discard confirmation dialog", get_name());
        pending_discard_action_ = nullptr;
    }
}

// SAVE AS DIALOG

void ThemeEditorOverlay::handle_save_as_confirm() {
    if (!save_as_dialog_) {
        spdlog::error("[{}] handle_save_as_confirm: no dialog", get_name());
        return;
    }

    // Get theme name from input field
    // required-names: theme_save_as_modal
    lv_obj_t* input = helix::ui::find_required(save_as_dialog_, "theme_name_input", get_name());
    if (!input) {
        return;
    }

    const char* raw_name = lv_textarea_get_text(input);
    if (!raw_name || std::strlen(raw_name) == 0) {
        show_save_as_status(lv_tr("Please enter a theme name"));
        return;
    }

    helix::ThemeData saved = editing_theme_;
    saved.name = raw_name;
    saved.filename = helix::settings::new_theme_filename(saved.name, helix::get_themes_directory());
    if (!helix::settings::save_and_apply_theme(saved)) {
        show_save_as_status(lv_tr("Failed to save theme file"));
        return;
    }
    helix::usage::count(helix::usage::Action::ThemeSaved);
    editing_theme_ = saved;

    // Clear dirty state
    clear_dirty();
    original_theme_ = editing_theme_;

    Modal::hide(save_as_dialog_);
    save_as_dialog_ = nullptr;

    // Close the editor overlay
    helix::nav::go_back();
}
