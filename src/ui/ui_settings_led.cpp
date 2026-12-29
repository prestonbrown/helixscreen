// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_led.cpp
 * @brief Implementation of LedSettingsOverlay
 */

#include "ui_settings_led.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_led_chip_factory.h"
#include "ui_toast_manager.h"
#include "ui_update_queue.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "printer_state.h"
#include "theme_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <optional>

namespace helix::settings {

using helix::ui::event_checked;
using helix::ui::find_required;

LedSettingsOverlay::~LedSettingsOverlay() {
    discard_unsaved_macro_entry();
}

void LedSettingsOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_INT(auto_state_enabled_subject_, 0, "led_auto_state_enabled", subjects_);
    UI_MANAGED_SUBJECT_INT(led_on_at_start_subject_, 0, "led_on_at_start_enabled", subjects_);
    UI_MANAGED_SUBJECT_INT(print_macros_drive_leds_subject_, 0, "led_print_macros_drive_leds",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(auto_preset_count_, 0, "led_auto_preset_count", subjects_);
}

namespace {
int event_slider_value(lv_event_t* e) {
    return lv_slider_get_value(lv_event_get_current_target_obj(e));
}
} // namespace

void LedSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_led_on_at_start_changed",
         [](lv_event_t* e) {
             get_led_settings_overlay().handle_led_on_at_start_changed(event_checked(e));
         }},
        {"on_startup_brightness_changed",
         [](lv_event_t* e) {
             get_led_settings_overlay().handle_startup_brightness_changed(event_slider_value(e));
         }},
        {"on_startup_brightness_commit",
         [](lv_event_t* e) {
             get_led_settings_overlay().handle_startup_brightness_commit(event_slider_value(e));
         }},
        {"on_auto_state_changed",
         [](lv_event_t* e) {
             get_led_settings_overlay().handle_auto_state_changed(event_checked(e));
         }},
        {"on_add_macro_device",
         [](lv_event_t*) { get_led_settings_overlay().handle_add_macro_device(); }},
        {"led_auto_color_swatch_cb",
         [](lv_event_t* e) {
             get_led_settings_overlay().handle_color_swatch_clicked(
                 lv_event_get_current_target_obj(e), helix::ui::event_user_int(e).value_or(-1));
         }},
    });
}

// ============================================================================
// LIFECYCLE
// ============================================================================

void LedSettingsOverlay::on_activate() {
    OverlayBase::on_activate();

    populate_led_chips();
    init_led_on_at_start_toggle();
    init_auto_state_toggle();
    populate_auto_state_rows();
    populate_macro_devices();
}

// ============================================================================
// INTERNAL METHODS
// ============================================================================

void LedSettingsOverlay::init_led_on_at_start_toggle() {
    if (!overlay_root_)
        return;

    auto& ctrl = helix::led::LedController::instance();

    // The toggle row binds this subject, and the slider row hides on it
    lv_subject_set_int(&led_on_at_start_subject_, ctrl.get_led_on_at_start() ? 1 : 0);

    lv_obj_t* brightness_row = find_required(overlay_root_, "row_startup_brightness", get_name());
    if (brightness_row) {
        lv_obj_t* slider = helix::ui::find_required(brightness_row, "slider", get_name());
        if (slider) {
            lv_slider_set_value(slider, ctrl.get_startup_brightness(), LV_ANIM_OFF);
        }
        lv_obj_t* value_label = helix::ui::find_required(brightness_row, "value_label", get_name());
        if (value_label) {
            lv_label_set_text_fmt(value_label, "%d%%", ctrl.get_startup_brightness());
        }
    }
}

void LedSettingsOverlay::init_auto_state_toggle() {
    // The toggle row binds this subject, and the rows container hides on it
    lv_subject_set_int(&auto_state_enabled_subject_,
                       helix::led::LedAutoState::instance().is_enabled() ? 1 : 0);
    lv_subject_set_int(&print_macros_drive_leds_subject_,
                       get_printer_state().get_discovery().print_macros_drive_leds() ? 1 : 0);
}

void LedSettingsOverlay::populate_macro_devices() {
    if (!overlay_root_)
        return;

    // SAFETY: Defer the clean+rebuild. This function is called from many event
    // callbacks (dropdown change, remove/add/edit/save buttons) where the event-
    // firing widget is a child of the container being cleaned (issue #80).
    lifetime_.defer("LedSettingsOverlay::populate_macro_devices", [this]() {
        if (cleanup_called())
            return;
        populate_macro_devices_impl();
    });
}

void LedSettingsOverlay::populate_macro_devices_impl() {
    if (!overlay_root_)
        return;

    lv_obj_t* container = find_required(overlay_root_, "macro_devices_container", get_name());
    if (!container)
        return;

    helix::ui::safe_clean_children(container);

    auto& led_ctrl = helix::led::LedController::instance();
    const auto& macros = led_ctrl.configured_macros();
    const auto& discovered = led_ctrl.discovered_macros();

    if (macros.empty()) {
        // Empty state message
        const char* attrs[] = {
            "label",     lv_tr("No macro devices configured"),
            "label_tag", "No macro devices configured",
            "icon",      "code_braces",
            "value",     lv_tr("Tap + to add"),
            nullptr,
        };
        lv_xml_create(container, "setting_info_row", attrs);

        if (discovered.empty()) {
            // Warn that no macros were detected on the printer
            auto* note = lv_label_create(container);
            lv_label_set_text(note, lv_tr("No LED macros detected on your printer. "
                                          "Add Klipper macros for LED control first."));
            lv_obj_set_width(note, lv_pct(100));
            lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_color(note, theme_manager_get_color("text_subtle"), 0);
            int32_t note_pad_hor = theme_manager_get_spacing("space_xl");
            lv_obj_set_style_pad_left(note, note_pad_hor, 0);
            lv_obj_set_style_pad_right(note, note_pad_hor, 0);
        }

        spdlog::debug("[{}] No macro devices to display", get_name());
        return;
    }

    auto text_color = theme_manager_get_color("text");
    auto text_muted = theme_manager_get_color("text_subtle");

    for (int i = 0; i < static_cast<int>(macros.size()); i++) {
        const auto& macro = macros[i];
        bool is_editing = (i == editing_macro_index_);

        // --- Card container ---
        auto* card =
            static_cast<lv_obj_t*>(lv_xml_create(container, "setting_macro_card", nullptr));
        // Guard the parent: lv_obj_create(nullptr) creates a SCREEN, so a failed
        // card create would silently spawn a stray screen nothing owns or deletes.
        if (!card) {
            spdlog::error("[{}] Failed to build macro card for device {} from XML", get_name(), i);
            continue;
        }

        // --- Header row (collapsed view) ---
        auto* header_row = lv_obj_create(card);
        lv_obj_set_width(header_row, lv_pct(100));
        lv_obj_set_height(header_row, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(header_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(header_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(header_row, 0, 0);
        lv_obj_set_style_pad_gap(header_row, theme_manager_get_spacing("space_sm"), 0);
        lv_obj_set_style_bg_opa(header_row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(header_row, 0, 0);
        lv_obj_remove_flag(header_row, LV_OBJ_FLAG_SCROLLABLE);

        // Device name
        auto* name_label = lv_label_create(header_row);
        lv_label_set_text(name_label, macro.display_name.empty() ? lv_tr("(unnamed)")
                                                                 : macro.display_name.c_str());
        lv_obj_set_style_text_color(name_label, text_color, 0);

        // Type badge
        std::string type_str;
        switch (macro.type) {
        case helix::led::MacroLedType::ON_OFF:
            type_str = lv_tr("On/Off");
            break;
        case helix::led::MacroLedType::TOGGLE:
            type_str = lv_tr("Toggle");
            break;
        case helix::led::MacroLedType::PRESET:
            type_str = lv_tr("Preset");
            break;
        }
        auto* badge = lv_label_create(header_row);
        lv_label_set_text(badge, type_str.c_str());
        lv_obj_set_style_text_color(badge, text_muted, 0);

        // Flex spacer
        auto* spacer = lv_obj_create(header_row);
        lv_obj_set_flex_grow(spacer, 1);
        lv_obj_set_height(spacer, 1);
        lv_obj_set_style_bg_opa(spacer, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(spacer, 0, 0);
        lv_obj_set_style_pad_all(spacer, 0, 0);
        lv_obj_remove_flag(spacer, LV_OBJ_FLAG_SCROLLABLE);

        // Icon-only edit/delete buttons share the larger touch target. Read once
        // per row; the token is flat today but reading it keeps these in step if
        // it ever grows a breakpoint ladder.
        int32_t icon_btn_size = theme_manager_get_spacing("icon_button_size_lg");
        if (icon_btn_size <= 0)
            icon_btn_size = 36;

        // Edit button
        auto* edit_btn = lv_button_create(header_row);
        lv_obj_set_name(edit_btn, fmt::format("macro_edit_btn_{}", i).c_str());
        lv_obj_set_size(edit_btn, icon_btn_size, icon_btn_size);
        lv_obj_set_style_bg_opa(edit_btn, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(edit_btn, 0, 0);
        const char* edit_icon_attrs[] = {"src",     "pencil",   "size", "sm",
                                         "variant", "tertiary", nullptr};
        lv_xml_create(edit_btn, "icon", edit_icon_attrs);

        // The index rides on the event callback, not on lv_obj user_data, so
        // the button's base widget is free to claim that slot (L069).
        auto* edit_idx = new int(i);
        lv_obj_add_event_cb(
            edit_btn,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] edit_macro_device");
                auto* idx = static_cast<int*>(lv_event_get_user_data(e));
                if (idx) {
                    get_led_settings_overlay().handle_edit_macro_device(*idx);
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_CLICKED, edit_idx);
        lv_obj_add_event_cb(
            edit_btn, [](lv_event_t* e) { delete static_cast<int*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, edit_idx);

        // Delete button
        auto* del_btn = lv_button_create(header_row);
        lv_obj_set_name(del_btn, fmt::format("macro_delete_btn_{}", i).c_str());
        lv_obj_set_size(del_btn, icon_btn_size, icon_btn_size);
        lv_obj_set_style_bg_opa(del_btn, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(del_btn, 0, 0);
        const char* del_icon_attrs[] = {"src",     "delete",    "size", "sm",
                                        "variant", "secondary", nullptr};
        lv_xml_create(del_btn, "icon", del_icon_attrs);

        auto* del_idx = new int(i);
        lv_obj_add_event_cb(
            del_btn,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] delete_macro_device");
                auto* idx = static_cast<int*>(lv_event_get_user_data(e));
                if (idx) {
                    get_led_settings_overlay().handle_delete_macro_device(*idx);
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_CLICKED, del_idx);
        lv_obj_add_event_cb(
            del_btn, [](lv_event_t* e) { delete static_cast<int*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, del_idx);

        // --- Macro summary line (shown when NOT editing) ---
        if (!is_editing) {
            const std::string summary = helix::led::macro_device_note(macro);

            auto* summary_label = lv_label_create(card);
            lv_label_set_text(summary_label, summary.c_str());
            lv_label_set_long_mode(summary_label, LV_LABEL_LONG_WRAP);
            lv_obj_set_width(summary_label, lv_pct(100));
            lv_obj_set_style_text_color(summary_label, text_muted, 0);
        }

        // --- Edit controls (shown when editing) ---
        if (is_editing) {
            auto* edit_container = lv_obj_create(card);
            lv_obj_set_width(edit_container, lv_pct(100));
            lv_obj_set_height(edit_container, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(edit_container, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_all(edit_container, 0, 0);
            lv_obj_set_style_pad_gap(edit_container, theme_manager_get_spacing("space_sm"), 0);
            lv_obj_set_style_bg_opa(edit_container, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(edit_container, 0, 0);
            lv_obj_remove_flag(edit_container, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_name(edit_container, fmt::format("macro_edit_{}", i).c_str());

            rebuild_macro_edit_controls(edit_container, i);
        }
    }

    spdlog::debug("[{}] Macro devices populated ({} devices, editing={})", get_name(),
                  macros.size(), editing_macro_index_);
}

void LedSettingsOverlay::rebuild_macro_edit_controls(lv_obj_t* container, int index) {
    if (!container)
        return;

    helix::ui::safe_clean_children(container);

    auto& led_ctrl = helix::led::LedController::instance();
    const auto& macros = led_ctrl.configured_macros();
    if (index < 0 || index >= static_cast<int>(macros.size()))
        return;

    const auto& macro = macros[index];
    const auto& discovered = led_ctrl.discovered_macros();

    auto primary_color = theme_manager_get_color("primary");

    // --- Name input ---
    const char* name_attrs[] = {"label", lv_tr("Name:"), "placeholder", lv_tr("Device name"),
                                nullptr};
    auto* name_row =
        static_cast<lv_obj_t*>(lv_xml_create(container, "setting_form_input", name_attrs));
    auto* name_ta = helix::ui::find_required(name_row, "input", get_name());
    if (!name_ta) {
        return;
    }
    lv_obj_set_name(name_ta, "macro_name_input");
    lv_textarea_set_text(name_ta, macro.display_name.c_str());

    // --- Type dropdown ---
    const char* type_attrs[] = {"label", lv_tr("Type:"), nullptr};
    auto* type_row =
        static_cast<lv_obj_t*>(lv_xml_create(container, "setting_form_dropdown", type_attrs));
    auto* type_dd = helix::ui::find_required(type_row, "dropdown", get_name());
    if (!type_dd) {
        return;
    }
    std::string type_options = std::string(lv_tr("On/Off (state-aware)")) + "\n" +
                               lv_tr("Toggle (fire-and-forget)") + "\n" + lv_tr("Preset");
    lv_dropdown_set_options(type_dd, type_options.c_str());
    lv_obj_set_name(type_dd, "macro_type_dropdown");

    // Set current type
    switch (macro.type) {
    case helix::led::MacroLedType::ON_OFF:
        lv_dropdown_set_selected(type_dd, 0);
        break;
    case helix::led::MacroLedType::TOGGLE:
        lv_dropdown_set_selected(type_dd, 1);
        break;
    case helix::led::MacroLedType::PRESET:
        lv_dropdown_set_selected(type_dd, 2);
        break;
    }

    // Type help text (form rebuilds on type change, so static text is fine)
    auto* type_help = lv_label_create(container);
    lv_obj_set_width(type_help, lv_pct(100));
    lv_label_set_long_mode(type_help, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_color(type_help, theme_manager_get_color("text_subtle"), 0);
    int32_t help_pad_hor = theme_manager_get_spacing("space_xl");
    lv_obj_set_style_pad_left(type_help, help_pad_hor, 0);
    lv_obj_set_style_pad_right(type_help, help_pad_hor, 0);
    switch (macro.type) {
    case helix::led::MacroLedType::ON_OFF:
        lv_label_set_text(type_help,
                          lv_tr("Separate on/off macros. HelixScreen tracks the state."));
        break;
    case helix::led::MacroLedType::TOGGLE:
        lv_label_set_text(type_help, lv_tr("Single toggle macro. State is not tracked."));
        break;
    case helix::led::MacroLedType::PRESET:
        // The old wording said "(long-press)", which opens widget options on the
        // home screen, not this panel. It also left users to discover on their
        // own that a preset device is not a light and so has no selection chip.
        lv_label_set_text(
            type_help,
            lv_tr("Named actions in the LED Controls widget. Not shown under LED selection."));
        break;
    }

    // When type changes, rebuild the edit controls
    auto* type_idx = new int(index);
    lv_obj_set_user_data(type_dd, type_idx);
    lv_obj_add_event_cb(
        type_dd,
        [](lv_event_t* e) {
            LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] macro_type_changed");
            auto* dd = static_cast<lv_obj_t*>(lv_event_get_target(e));
            auto* idx = static_cast<int*>(lv_obj_get_user_data(dd));
            if (idx) {
                auto& overlay = get_led_settings_overlay();
                auto& ctrl = helix::led::LedController::instance();
                auto updated = ctrl.configured_macros();
                if (*idx >= 0 && *idx < static_cast<int>(updated.size())) {
                    int sel = lv_dropdown_get_selected(dd);
                    switch (sel) {
                    case 0:
                        updated[*idx].type = helix::led::MacroLedType::ON_OFF;
                        break;
                    case 1:
                        updated[*idx].type = helix::led::MacroLedType::TOGGLE;
                        break;
                    case 2:
                        updated[*idx].type = helix::led::MacroLedType::PRESET;
                        break;
                    }
                    ctrl.set_configured_macros(updated);
                    // Rebuild cards to update macro field visibility
                    overlay.populate_macro_devices();
                }
            }
            LVGL_SAFE_EVENT_CB_END();
        },
        LV_EVENT_VALUE_CHANGED, type_idx);
    lv_obj_add_event_cb(
        type_dd, [](lv_event_t* e) { delete static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_DELETE, type_idx);

    // Build macro dropdown options from discovered macros, plus a trailing
    // "Custom..." row. Detection is keyword-based and will never cover every
    // naming scheme, so every field needs a way to name a macro it missed.
    std::string macro_options;
    for (const auto& m : discovered) {
        macro_options += m;
        macro_options += "\n";
    }
    macro_options += lv_tr("Custom...");

    // Build a dropdown + free-text pair for one macro field. The text box is
    // prefilled when the stored macro is not one the detector currently offers,
    // which is what stops Save from silently rewriting it to the first row.
    auto build_macro_field = [&](const char* label, const std::string& stored, const char* dd_name,
                                 const char* text_name) {
        const char* attrs[] = {"label", label, "placeholder", lv_tr("or type a macro name"),
                               nullptr};
        auto* row =
            static_cast<lv_obj_t*>(lv_xml_create(container, "setting_form_macro_field", attrs));
        auto* dd = helix::ui::find_required(row, "dropdown", get_name());
        auto* ta = helix::ui::find_required(row, "input", get_name());
        if (!dd || !ta) {
            return false;
        }
        const auto view = helix::led::macro_field_view(stored, discovered);
        lv_dropdown_set_options(dd, macro_options.c_str());
        lv_obj_set_name(dd, dd_name);
        lv_dropdown_set_selected(dd, static_cast<uint32_t>(view.dropdown_index));
        lv_obj_set_name(ta, text_name);
        lv_textarea_set_text(ta, view.typed.c_str());
        return true;
    };

    if (discovered.empty()) {
        // Not fatal any more -- the fields below still take a typed macro name.
        auto* no_macros = lv_label_create(container);
        lv_label_set_text(no_macros, lv_tr("No LED macros detected. Type a macro name below."));
        lv_label_set_long_mode(no_macros, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(no_macros, lv_pct(100));
        lv_obj_set_style_text_color(no_macros, theme_manager_get_color("text_subtle"), 0);
    }

    {
        // --- Type-specific macro fields ---
        switch (macro.type) {
        case helix::led::MacroLedType::ON_OFF: {
            if (!build_macro_field(lv_tr("On:"), macro.on_macro, "macro_on_dropdown",
                                   "macro_on_text")) {
                return;
            }
            if (!build_macro_field(lv_tr("Off:"), macro.off_macro, "macro_off_dropdown",
                                   "macro_off_text")) {
                return;
            }
            break;
        }
        case helix::led::MacroLedType::TOGGLE: {
            if (!build_macro_field(lv_tr("Toggle:"), macro.toggle_macro, "macro_toggle_dropdown",
                                   "macro_toggle_text")) {
                return;
            }
            break;
        }
        case helix::led::MacroLedType::PRESET: {
            // Preset rows: each with a macro dropdown + remove button
            for (int p = 0; p < static_cast<int>(macro.presets.size()); p++) {
                const auto& preset_macro = macro.presets[p];

                auto* preset_row = lv_obj_create(container);
                lv_obj_set_width(preset_row, lv_pct(100));
                lv_obj_set_height(preset_row, LV_SIZE_CONTENT);
                lv_obj_set_flex_flow(preset_row, LV_FLEX_FLOW_ROW);
                lv_obj_set_flex_align(preset_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                                      LV_FLEX_ALIGN_CENTER);
                lv_obj_set_style_pad_all(preset_row, 0, 0);
                lv_obj_set_style_pad_gap(preset_row, theme_manager_get_spacing("space_xxs"), 0);
                lv_obj_set_style_bg_opa(preset_row, LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_width(preset_row, 0, 0);
                lv_obj_remove_flag(preset_row, LV_OBJ_FLAG_SCROLLABLE);
                lv_obj_set_name(preset_row,
                                fmt::format("macro_preset_row_{}_{}", index, p).c_str());

                // Preset macro dropdown + free-text box, same pairing as the
                // on/off/toggle fields so an undetected preset survives a Save.
                const auto pview = helix::led::macro_field_view(preset_macro, discovered);
                auto* pmacro_dd = lv_dropdown_create(preset_row);
                lv_dropdown_set_options(pmacro_dd, macro_options.c_str());
                lv_obj_set_width(pmacro_dd, lv_pct(35));
                lv_obj_set_style_border_width(pmacro_dd, 0, 0);
                lv_obj_set_name(pmacro_dd, fmt::format("preset_macro_{}_{}", index, p).c_str());
                lv_dropdown_set_selected(pmacro_dd, static_cast<uint32_t>(pview.dropdown_index));

                auto* pmacro_ta = lv_textarea_create(preset_row);
                lv_textarea_set_one_line(pmacro_ta, true);
                lv_textarea_set_placeholder_text(pmacro_ta, lv_tr("or type a macro name"));
                lv_obj_set_flex_grow(pmacro_ta, 1);
                lv_obj_set_name(pmacro_ta, fmt::format("preset_text_{}_{}", index, p).c_str());
                lv_textarea_set_text(pmacro_ta, pview.typed.c_str());

                // Remove preset button
                auto* remove_btn = lv_button_create(preset_row);
                lv_obj_set_name(remove_btn, fmt::format("preset_remove_{}_{}", index, p).c_str());
                lv_obj_set_size(remove_btn, 32, 32);
                lv_obj_set_style_bg_opa(remove_btn, LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_width(remove_btn, 0, 0);
                const char* rm_icon_attrs[] = {"src",     "close",     "size", "xs",
                                               "variant", "secondary", nullptr};
                lv_xml_create(remove_btn, "icon", rm_icon_attrs);

                struct PresetRemoveData {
                    int device_idx;
                    int preset_idx;
                };
                auto* rm_data = new PresetRemoveData{index, p};
                lv_obj_set_user_data(remove_btn, rm_data);
                lv_obj_add_event_cb(
                    remove_btn,
                    [](lv_event_t* e) {
                        LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] remove_preset");
                        auto* data = static_cast<PresetRemoveData*>(lv_obj_get_user_data(
                            static_cast<lv_obj_t*>(lv_event_get_current_target(e))));
                        if (data) {
                            auto& ctrl = helix::led::LedController::instance();
                            auto updated = ctrl.configured_macros();
                            if (data->device_idx >= 0 &&
                                data->device_idx < static_cast<int>(updated.size())) {
                                auto& presets = updated[data->device_idx].presets;
                                if (data->preset_idx >= 0 &&
                                    data->preset_idx < static_cast<int>(presets.size())) {
                                    presets.erase(presets.begin() + data->preset_idx);
                                    ctrl.set_configured_macros(updated);
                                    ctrl.save_config();

                                    // Rebuild macro backend so overlay sees the change
                                    ctrl.rebuild_macro_backend();

                                    get_led_settings_overlay().populate_macro_devices();
                                }
                            }
                        }
                        LVGL_SAFE_EVENT_CB_END();
                    },
                    LV_EVENT_CLICKED, rm_data);
                lv_obj_add_event_cb(
                    remove_btn,
                    [](lv_event_t* e) {
                        delete static_cast<PresetRemoveData*>(lv_event_get_user_data(e));
                    },
                    LV_EVENT_DELETE, rm_data);
            }

            // "Add Preset" button
            auto* add_preset_btn = lv_button_create(container);
            lv_obj_set_name(add_preset_btn, fmt::format("macro_add_preset_{}", index).c_str());
            lv_obj_set_width(add_preset_btn, lv_pct(100));
            lv_obj_set_height(add_preset_btn, LV_SIZE_CONTENT);
            lv_obj_set_style_bg_opa(add_preset_btn, LV_OPA_10, 0);
            lv_obj_set_style_border_width(add_preset_btn, 1, 0);
            lv_obj_set_style_border_color(add_preset_btn, theme_manager_get_color("border"), 0);
            lv_obj_set_style_radius(add_preset_btn, 6, 0);
            lv_obj_set_style_pad_all(add_preset_btn, theme_manager_get_spacing("space_sm"), 0);

            auto* add_preset_lbl = lv_label_create(add_preset_btn);
            lv_label_set_text(add_preset_lbl, lv_tr("+ Add Preset"));
            lv_obj_set_style_text_color(add_preset_lbl, primary_color, 0);
            lv_obj_center(add_preset_lbl);

            auto* ap_idx = new int(index);
            lv_obj_set_user_data(add_preset_btn, ap_idx);
            lv_obj_add_event_cb(
                add_preset_btn,
                [](lv_event_t* e) {
                    LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] add_preset");
                    auto* idx = static_cast<int*>(lv_obj_get_user_data(
                        static_cast<lv_obj_t*>(lv_event_get_current_target(e))));
                    if (idx) {
                        auto& ctrl = helix::led::LedController::instance();
                        auto updated = ctrl.configured_macros();
                        if (*idx >= 0 && *idx < static_cast<int>(updated.size())) {
                            updated[*idx].presets.emplace_back("");
                            ctrl.set_configured_macros(updated);
                            get_led_settings_overlay().populate_macro_devices();
                        }
                    }
                    LVGL_SAFE_EVENT_CB_END();
                },
                LV_EVENT_CLICKED, ap_idx);
            lv_obj_add_event_cb(
                add_preset_btn,
                [](lv_event_t* e) { delete static_cast<int*>(lv_event_get_user_data(e)); },
                LV_EVENT_DELETE, ap_idx);
            break;
        }
        }
    }

    // --- Save button ---
    auto* save_row = lv_obj_create(container);
    lv_obj_set_width(save_row, lv_pct(100));
    lv_obj_set_height(save_row, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(save_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(save_row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(save_row, 0, 0);
    lv_obj_set_style_bg_opa(save_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(save_row, 0, 0);
    lv_obj_remove_flag(save_row, LV_OBJ_FLAG_SCROLLABLE);

    auto* save_btn = lv_button_create(save_row);
    // Named so `helix-screen ctl` can drive the save path end to end.
    lv_obj_set_name(save_btn, fmt::format("macro_save_{}", index).c_str());
    lv_obj_set_size(save_btn, LV_SIZE_CONTENT, 36);
    lv_obj_set_style_bg_color(save_btn, primary_color, 0);
    lv_obj_set_style_bg_opa(save_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(save_btn, 6, 0);
    int32_t save_pad_hor = theme_manager_get_spacing("space_lg");
    lv_obj_set_style_pad_left(save_btn, save_pad_hor, 0);
    lv_obj_set_style_pad_right(save_btn, save_pad_hor, 0);

    auto* save_lbl = lv_label_create(save_btn);
    lv_label_set_text(save_lbl, lv_tr("Save"));
    lv_obj_set_style_text_color(
        save_lbl,
        theme_manager_get_contrast_adjusted_text(theme_manager_get_color("text"), primary_color),
        0);
    lv_obj_center(save_lbl);

    auto* save_idx = new int(index);
    lv_obj_set_user_data(save_btn, save_idx);
    lv_obj_add_event_cb(
        save_btn,
        [](lv_event_t* e) {
            LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] save_macro_device");
            auto* idx = static_cast<int*>(
                lv_obj_get_user_data(static_cast<lv_obj_t*>(lv_event_get_current_target(e))));
            if (idx) {
                get_led_settings_overlay().handle_save_macro_device(*idx);
            }
            LVGL_SAFE_EVENT_CB_END();
        },
        LV_EVENT_CLICKED, save_idx);
    lv_obj_add_event_cb(
        save_btn, [](lv_event_t* e) { delete static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_DELETE, save_idx);
}

// ============================================================================
// MACRO DEVICE HANDLERS
// ============================================================================

void LedSettingsOverlay::discard_unsaved_macro_entry() {
    if (editing_macro_index_ < 0)
        return;

    auto& ctrl = helix::led::LedController::instance();
    auto macros = ctrl.configured_macros();

    if (editing_macro_index_ >= static_cast<int>(macros.size()))
        return;

    const auto& entry = macros[editing_macro_index_];
    if (entry.display_name.empty()) {
        spdlog::info("[{}] Discarding unsaved empty macro at index {}", get_name(),
                     editing_macro_index_);
        macros.erase(macros.begin() + editing_macro_index_);
        ctrl.set_configured_macros(macros);
        editing_macro_index_ = -1;
    }
}

void LedSettingsOverlay::handle_add_macro_device() {
    spdlog::info("[{}] Adding new macro device", get_name());

    // Drafts now survive in the controller's list, so a second + press while one
    // is still blank would stack another "(unnamed)" card behind it.
    discard_unsaved_macro_entry();

    auto& ctrl = helix::led::LedController::instance();
    auto updated = ctrl.configured_macros();

    helix::led::LedMacroInfo new_device;
    new_device.display_name = "";
    new_device.type = helix::led::MacroLedType::ON_OFF;
    updated.push_back(new_device);

    // Only update in-memory list — don't persist to disk until user clicks Save.
    // This prevents "ghost" empty entries from surviving app restarts.
    ctrl.set_configured_macros(updated);

    // Open in edit mode
    editing_macro_index_ = static_cast<int>(updated.size()) - 1;
    populate_macro_devices();
}

void LedSettingsOverlay::handle_edit_macro_device(int index) {
    spdlog::info("[{}] Editing macro device {}", get_name(), index);

    // If we were editing a different entry, discard it if it was never saved (empty name)
    discard_unsaved_macro_entry();

    if (editing_macro_index_ == index) {
        // Toggle off
        editing_macro_index_ = -1;
    } else {
        editing_macro_index_ = index;
    }
    populate_macro_devices();
}

void LedSettingsOverlay::handle_delete_macro_device(int index) {
    auto& ctrl = helix::led::LedController::instance();
    auto updated = ctrl.configured_macros();

    if (index < 0 || index >= static_cast<int>(updated.size())) {
        spdlog::warn("[{}] Delete macro device: invalid index {}", get_name(), index);
        return;
    }

    std::string deleted_name = updated[index].display_name;
    spdlog::info("[{}] Deleting macro device {}: '{}'", get_name(), index, deleted_name);

    updated.erase(updated.begin() + index);
    ctrl.set_configured_macros(updated);

    // Drop the deleted macro from Automatic LED Control's targets.
    std::string macro_strip_id = "macro:" + deleted_name;
    auto& auto_state = helix::led::LedAutoState::instance();
    auto strips = auto_state.strips();
    auto it = std::find(strips.begin(), strips.end(), macro_strip_id);
    if (it != strips.end()) {
        strips.erase(it);
        auto_state.set_strips(strips);
        auto_state.save_config();
    }

    ctrl.save_config();

    // Rebuild macro backend with remaining macros
    ctrl.rebuild_macro_backend();

    // Reset editing state
    editing_macro_index_ = -1;
    populate_macro_devices();
}

void LedSettingsOverlay::handle_save_macro_device(int index) {
    auto& ctrl = helix::led::LedController::instance();
    auto updated = ctrl.configured_macros();
    const auto& discovered = ctrl.discovered_macros();

    if (index < 0 || index >= static_cast<int>(updated.size())) {
        spdlog::warn("[{}] Save macro device: invalid index {}", get_name(), index);
        return;
    }

    if (!overlay_root_)
        return;

    // Find the edit container for this device
    std::string edit_name = fmt::format("macro_edit_{}", index);
    lv_obj_t* edit_container = lv_obj_find_by_name(overlay_root_, edit_name.c_str());
    if (!edit_container) {
        spdlog::warn("[{}] Cannot find edit container for device {}", get_name(), index);
        return;
    }

    // Read name from textarea
    lv_obj_t* name_ta = lv_obj_find_by_name(edit_container, "macro_name_input");
    if (name_ta) {
        updated[index].display_name = lv_textarea_get_text(name_ta);
    }

    // Read type from dropdown
    lv_obj_t* type_dd = lv_obj_find_by_name(edit_container, "macro_type_dropdown");
    if (type_dd) {
        int sel = lv_dropdown_get_selected(type_dd);
        switch (sel) {
        case 0:
            updated[index].type = helix::led::MacroLedType::ON_OFF;
            break;
        case 1:
            updated[index].type = helix::led::MacroLedType::TOGGLE;
            break;
        case 2:
            updated[index].type = helix::led::MacroLedType::PRESET;
            break;
        }
    }

    // Resolve one field from its dropdown + free-text pair. Typed text wins, so
    // a macro the detector never offered is still storable.
    auto read_field = [&discovered, edit_container](const char* dd_name,
                                                    const char* text_name) -> std::string {
        lv_obj_t* dd = lv_obj_find_by_name(edit_container, dd_name);
        lv_obj_t* ta = lv_obj_find_by_name(edit_container, text_name);
        const std::string typed = ta ? lv_textarea_get_text(ta) : "";
        const int sel = dd ? static_cast<int>(lv_dropdown_get_selected(dd)) : -1;
        return helix::led::resolve_macro_field(typed, sel, discovered);
    };

    // Read type-specific fields
    switch (updated[index].type) {
    case helix::led::MacroLedType::ON_OFF: {
        updated[index].on_macro = read_field("macro_on_dropdown", "macro_on_text");
        updated[index].off_macro = read_field("macro_off_dropdown", "macro_off_text");
        updated[index].toggle_macro.clear();
        updated[index].presets.clear();
        break;
    }
    case helix::led::MacroLedType::TOGGLE: {
        updated[index].toggle_macro = read_field("macro_toggle_dropdown", "macro_toggle_text");
        updated[index].on_macro.clear();
        updated[index].off_macro.clear();
        updated[index].presets.clear();
        break;
    }
    case helix::led::MacroLedType::PRESET: {
        updated[index].on_macro.clear();
        updated[index].off_macro.clear();
        updated[index].toggle_macro.clear();
        updated[index].presets.clear();

        // Read preset rows
        for (int p = 0; p < 50; p++) { // reasonable upper bound
            std::string pmacro_key = fmt::format("preset_macro_{}_{}", index, p);
            if (!lv_obj_find_by_name(overlay_root_, pmacro_key.c_str()))
                break;

            std::string ptext_key = fmt::format("preset_text_{}_{}", index, p);
            updated[index].presets.emplace_back(read_field(pmacro_key.c_str(), ptext_key.c_str()));
        }
        break;
    }
    }

    // --- Validation ---
    // Trim and check for empty name
    std::string display_name = updated[index].display_name;
    // Trim whitespace
    auto start = display_name.find_first_not_of(" \t\n\r");
    auto end = display_name.find_last_not_of(" \t\n\r");
    display_name = (start == std::string::npos) ? "" : display_name.substr(start, end - start + 1);
    updated[index].display_name = display_name;

    if (display_name.empty()) {
        ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Device name is required"));
        return;
    }

    // Check for duplicate on/off macros
    if (updated[index].type == helix::led::MacroLedType::ON_OFF &&
        updated[index].on_macro == updated[index].off_macro && !updated[index].on_macro.empty()) {
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      lv_tr("On and Off macros must be different"));
        return;
    }

    spdlog::info("[{}] Saved macro device {}: '{}' type={}", get_name(), index,
                 updated[index].display_name, static_cast<int>(updated[index].type));

    ctrl.set_configured_macros(updated);
    ctrl.save_config();

    // Rebuild macro backend
    ctrl.rebuild_macro_backend();

    // Exit edit mode
    editing_macro_index_ = -1;
    populate_macro_devices();
}

// ============================================================================
// LED CHIP SELECTION
// ============================================================================

void LedSettingsOverlay::populate_led_chips() {
    if (!overlay_root_)
        return;

    // SAFETY: Defer the clean+rebuild. Called from handle_led_chip_toggle() where
    // the clicked chip is a child of chip_container being cleaned (issue #80).
    lifetime_.defer("LedSettingsOverlay::populate_led_chips", [this]() {
        if (cleanup_called())
            return;
        populate_led_chips_impl();
    });
}

void LedSettingsOverlay::populate_led_chips_impl() {
    if (!overlay_root_)
        return;

    lv_obj_t* row = find_required(overlay_root_, "row_auto_state_strips", get_name());
    if (!row)
        return;

    lv_obj_t* chip_container = helix::ui::find_required(row, "chip_container", get_name());
    if (!chip_container || !lv_obj_is_valid(chip_container)) {
        spdlog::warn("[{}] Applies-to chip row found but chip_container invalid/missing",
                     get_name());
        return;
    }

    helix::ui::safe_clean_children(chip_container);

    // Chip list spans all backends (native + WLED + macros); selection is
    // Automatic LED Control's current targets.
    auto& led_ctrl = helix::led::LedController::instance();
    const auto targets = helix::led::LedAutoState::instance().targets();

    size_t selected_count = 0;
    for (const auto& strip : led_ctrl.all_selectable_strips()) {
        bool selected = std::find(targets.begin(), targets.end(), strip.id) != targets.end();
        selected_count += selected ? 1 : 0;
        std::string display_name = helix::led::device_display_name(strip);

        helix::ui::create_led_chip(
            chip_container, strip.id, display_name, selected,
            [this](const std::string& led_name) { handle_led_chip_clicked(led_name); });
    }

    spdlog::debug("[{}] Applies-to chips populated ({} selected)", get_name(), selected_count);
}

void LedSettingsOverlay::handle_led_chip_clicked(const std::string& led_name) {
    auto& as = helix::led::LedAutoState::instance();
    // The saved list, not targets(): a strip not discovered yet stays selected.
    as.set_strips(
        helix::led::toggle_target(as.strips().empty() ? as.targets() : as.strips(), led_name));
    as.save_config();
    as.evaluate();

    populate_led_chips();
    populate_auto_state_rows();
}

// ============================================================================
// EVENT HANDLERS
// ============================================================================

void LedSettingsOverlay::handle_led_on_at_start_changed(bool enabled) {
    spdlog::info("[{}] LED on at start toggled: {}", get_name(), enabled ? "ON" : "OFF");
    helix::led::LedController::instance().set_led_on_at_start(enabled);
    helix::led::LedController::instance().save_config();

    // Drive visibility of the startup brightness slider
    lv_subject_set_int(&led_on_at_start_subject_, enabled ? 1 : 0);
}

void LedSettingsOverlay::handle_startup_brightness_commit(int value) {
    spdlog::info("[{}] Startup brightness committed: {}%", get_name(), value);
    helix::led::LedController::instance().set_startup_brightness(value);
    helix::led::LedController::instance().save_config();
}

void LedSettingsOverlay::handle_startup_brightness_changed(int value) {
    // Per drag tick: in-memory value + readout only. save_config() writes
    // settings.json (double fsync + rolling backup) and belongs on release,
    // which handle_startup_brightness_commit() handles.
    spdlog::debug("[{}] Startup brightness preview: {}%", get_name(), value);
    helix::led::LedController::instance().set_startup_brightness(value);

    // Update the value label
    lv_obj_t* brightness_row = find_required(overlay_root_, "row_startup_brightness", get_name());
    if (lv_obj_t* value_label =
            helix::ui::find_required(brightness_row, "value_label", get_name())) {
        lv_label_set_text_fmt(value_label, "%d%%", value);
    }
}

void LedSettingsOverlay::handle_auto_state_changed(bool enabled) {
    spdlog::info("[{}] Auto state toggled: {}", get_name(), enabled ? "ON" : "OFF");
    helix::led::LedAutoState::instance().set_enabled(enabled);
    helix::led::LedAutoState::instance().save_config();

    // Update visibility subject so the rows container shows/hides
    lv_subject_set_int(&auto_state_enabled_subject_, enabled ? 1 : 0);

    // Populate rows when enabling (they may not exist yet)
    if (enabled) {
        populate_auto_state_rows();
    }
}

// ============================================================================
// AUTO-STATE MAPPING EDITOR
// ============================================================================

/// State row definition table
struct StateRowInfo {
    const char* key;
    const char* display_name;
    const char* icon;
};

static constexpr StateRowInfo kStateRows[] = {
    {"idle", "Idle", "sleep"},
    {"heating", "Heating", "fire"},
    {"printing", "Printing", "printer_3d"},
    {"paused", "Paused", "pause"},
    {"error", "Error", "alert_circle"},
    {"complete", "Complete", "check_circle"},
};

static constexpr size_t kStateRowCount = sizeof(kStateRows) / sizeof(kStateRows[0]);

static std::optional<size_t> state_row_index(const std::string& key) {
    for (size_t i = 0; i < kStateRowCount; ++i) {
        if (key == kStateRows[i].key) {
            return i;
        }
    }
    return std::nullopt;
}

/// The index of @p color among the LED colour presets, or -1.
static int preset_index_of(uint32_t color) {
    const auto& presets = helix::led::LedController::instance().color_presets();
    const auto it = std::find(presets.begin(), presets.end(), color);
    return it == presets.end() ? -1 : static_cast<int>(it - presets.begin());
}

void LedSettingsOverlay::publish_auto_color_presets() {
    const auto& presets = helix::led::LedController::instance().color_presets();
    auto_preset_color_pool_.ensure_size(presets.size());
    for (size_t i = 0; i < presets.size(); ++i) {
        auto_preset_color_pool_.set_color(i, presets[i]);
    }
    auto_color_selected_pool_.ensure_size(kStateRowCount);
    lv_subject_set_int(&auto_preset_count_, static_cast<int>(presets.size()));
}

void LedSettingsOverlay::handle_color_swatch_clicked(lv_obj_t* swatch, int preset_index) {
    const auto& presets = helix::led::LedController::instance().color_presets();
    if (preset_index < 0 || preset_index >= static_cast<int>(presets.size())) {
        return;
    }
    // The swatches sit inside their row's ctx_<state> container.
    for (lv_obj_t* obj = swatch; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        const char* name = lv_obj_get_name(obj);
        if (name != nullptr && std::strncmp(name, "ctx_", 4) == 0) {
            handle_color_selected(name + 4, presets[static_cast<size_t>(preset_index)]);
            return;
        }
    }
    spdlog::warn("[{}] Color swatch {} is in no auto-state row", get_name(), preset_index);
}

helix::led::LedStateAction LedSettingsOverlay::shown_action(const std::string& state_key) const {
    const auto* mapping = helix::led::LedAutoState::instance().get_mapping(state_key);
    helix::led::LedStateAction action = mapping ? *mapping : helix::led::LedStateAction{};
    if (action.action_type == "color" &&
        std::find(action_type_options_.begin(), action_type_options_.end(), "color") ==
            action_type_options_.end()) {
        action.action_type = "brightness";
    }
    return action;
}

void LedSettingsOverlay::populate_auto_state_rows() {
    if (!overlay_root_)
        return;

    lv_obj_t* container = find_required(overlay_root_, "auto_state_rows_container", get_name());
    if (!container)
        return;

    // Clear existing rows
    helix::ui::safe_clean_children(container);

    auto& auto_state = helix::led::LedAutoState::instance();
    publish_auto_color_presets();

    // Build capability-filtered action type options (shared across all rows)
    action_type_options_.clear();
    action_type_options_.push_back("off");
    action_type_options_.push_back("brightness");

    auto& ctrl = helix::led::LedController::instance();
    const auto targets = auto_state.targets();
    bool has_color = false;
    bool has_wled = false;
    for (const auto& strip_id : targets) {
        const auto* s = helix::led::find_strip(ctrl.native().strips(), strip_id);
        if (s != nullptr && s->supports_color) {
            has_color = true;
        }
        if (ctrl.backend_for_strip(strip_id) == helix::led::LedBackendType::WLED) {
            has_wled = true;
        }
    }
    if (has_color)
        action_type_options_.push_back("color");
    if (ctrl.effects().is_available())
        action_type_options_.push_back("effect");
    if (has_wled)
        action_type_options_.push_back("wled_preset");
    if (ctrl.macro().is_available())
        action_type_options_.push_back("macro");

    // Build dropdown options string
    std::string options_str;
    for (size_t i = 0; i < action_type_options_.size(); i++) {
        if (i > 0)
            options_str += "\n";
        const auto& opt = action_type_options_[i];
        if (opt == "off")
            options_str += lv_tr("Off");
        else if (opt == "brightness")
            options_str += lv_tr("Brightness");
        else if (opt == "color")
            options_str += lv_tr("Color");
        else if (opt == "effect")
            options_str += lv_tr("Effect");
        else if (opt == "wled_preset")
            options_str += lv_tr("WLED Preset");
        else if (opt == "macro")
            options_str += lv_tr("Macro");
    }

    for (const auto& state : kStateRows) {
        std::string key = state.key;

        // Get current action for this state
        const helix::led::LedStateAction action = shown_action(key);

        // --- Main row: icon + label + dropdown (always visible) ---
        const char* row_attrs[] = {"label", lv_tr(state.display_name), "icon", state.icon, nullptr};
        auto* row =
            static_cast<lv_obj_t*>(lv_xml_create(container, "setting_state_row", row_attrs));
        auto* dropdown = helix::ui::find_required(row, "dropdown", get_name());
        if (!dropdown) {
            continue;
        }
        lv_dropdown_set_options(dropdown, options_str.c_str());

        // Set dropdown to current action type
        for (size_t i = 0; i < action_type_options_.size(); i++) {
            if (action_type_options_[i] == action.action_type) {
                lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(i));
                break;
            }
        }

        // Store key + options for callbacks
        struct DropdownData {
            std::string state_key;
            std::vector<std::string> options;
        };
        auto* dd_data = new DropdownData{key, action_type_options_};
        lv_obj_set_user_data(dropdown, dd_data);

        lv_obj_add_event_cb(
            dropdown,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] action_type_changed");
                auto* dd = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* data = static_cast<DropdownData*>(lv_obj_get_user_data(dd));
                if (data) {
                    int idx = lv_dropdown_get_selected(dd);
                    get_led_settings_overlay().handle_action_type_changed(data->state_key, idx);
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_VALUE_CHANGED, dd_data);

        lv_obj_add_event_cb(
            dropdown,
            [](lv_event_t* e) { delete static_cast<DropdownData*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, dd_data);

        // --- Detail row (shown/hidden based on action type) ---
        bool needs_detail = (action.action_type != "off" && !action.action_type.empty());

        auto* detail =
            static_cast<lv_obj_t*>(lv_xml_create(container, "setting_detail_panel", nullptr));
        auto* ctx_container = helix::ui::find_required(detail, "controls", get_name());
        if (!ctx_container) {
            continue;
        }
        lv_obj_set_name(detail, fmt::format("detail_{}", key).c_str());
        lv_obj_set_name(ctx_container, fmt::format("ctx_{}", key).c_str());

        if (!needs_detail) {
            lv_obj_add_flag(detail, LV_OBJ_FLAG_HIDDEN); // XML_HIDDEN_OK: row child, not a root
        }

        // Populate contextual controls for current action type
        rebuild_contextual_controls(key, ctx_container);
    }

    spdlog::debug("[{}] Auto-state rows populated ({} states)", get_name(), kStateRowCount);
}

namespace {
/// A padded frame for an auto-state slider, so its knob is not clipped at either end.
lv_obj_t* create_slider_frame(lv_obj_t* container) {
    return static_cast<lv_obj_t*>(lv_xml_create(container, "led_slider_frame", nullptr));
}
} // namespace

void LedSettingsOverlay::rebuild_contextual_controls(const std::string& state_key,
                                                     lv_obj_t* container) {
    if (!container)
        return;

    helix::ui::safe_clean_children(container);

    const helix::led::LedStateAction action = shown_action(state_key);

    if (action.action_type == "off" || action.action_type.empty()) {
        // No controls needed for "Off"
        return;
    }

    if (action.action_type == "brightness") {
        // Brightness slider
        lv_obj_t* slider = lv_slider_create(create_slider_frame(container));
        lv_obj_set_width(slider, lv_pct(100));
        lv_slider_set_range(slider, 0, 100);
        lv_slider_set_value(slider, action.brightness, LV_ANIM_OFF);

        auto* slider_key = new std::string(state_key);
        lv_obj_set_user_data(slider, slider_key);

        lv_obj_add_event_cb(
            slider,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] brightness_changed");
                auto* s = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* data = static_cast<std::string*>(lv_obj_get_user_data(s));
                if (data) {
                    int value = lv_slider_get_value(s);
                    get_led_settings_overlay().handle_brightness_changed(*data, value);
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_VALUE_CHANGED, slider_key);

        lv_obj_add_event_cb(
            slider,
            [](lv_event_t* e) { delete static_cast<std::string*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, slider_key);

        return;
    }

    if (action.action_type == "color") {
        const auto row = state_row_index(state_key);
        if (row) {
            auto_color_selected_pool_.set_int(*row, preset_index_of(action.color));
            const std::string selected = fmt::format("led_auto_color_sel_{}", *row);
            const char* attrs[] = {"selected_subject", selected.c_str(), nullptr};
            lv_xml_create(container, "led_auto_color_swatches", attrs);
        }

        // Brightness slider below color swatches
        lv_obj_t* slider = lv_slider_create(create_slider_frame(container));
        lv_obj_set_width(slider, lv_pct(100));
        lv_slider_set_range(slider, 0, 100);
        lv_slider_set_value(slider, action.brightness, LV_ANIM_OFF);

        auto* slider_key = new std::string(state_key);
        lv_obj_set_user_data(slider, slider_key);

        lv_obj_add_event_cb(
            slider,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] color_brightness_changed");
                auto* s = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* data = static_cast<std::string*>(lv_obj_get_user_data(s));
                if (data) {
                    int value = lv_slider_get_value(s);
                    get_led_settings_overlay().handle_brightness_changed(*data, value);
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_VALUE_CHANGED, slider_key);

        lv_obj_add_event_cb(
            slider,
            [](lv_event_t* e) { delete static_cast<std::string*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, slider_key);

        return;
    }

    if (action.action_type == "effect") {
        auto& ctrl = helix::led::LedController::instance();
        const auto& effects = ctrl.effects().effects();

        if (effects.empty()) {
            lv_obj_t* label = lv_label_create(container);
            lv_label_set_text(label, lv_tr("No effects available"));
            lv_obj_set_style_text_color(label, theme_manager_get_color("text_subtle"), 0);
            return;
        }

        // Build dropdown options
        lv_obj_t* dropdown = lv_dropdown_create(container);
        std::string opts;
        int selected_idx = 0;
        for (size_t i = 0; i < effects.size(); i++) {
            if (i > 0)
                opts += "\n";
            opts += effects[i].display_name;
            if (effects[i].name == action.effect_name) {
                selected_idx = static_cast<int>(i);
            }
        }
        lv_dropdown_set_options(dropdown, opts.c_str());
        lv_dropdown_set_selected(dropdown, selected_idx);
        lv_obj_set_width(dropdown, lv_pct(100));
        lv_obj_set_style_border_width(dropdown, 0, 0);

        auto* dd_key = new std::string(state_key);
        lv_obj_set_user_data(dropdown, dd_key);

        lv_obj_add_event_cb(
            dropdown,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] effect_selected");
                auto* dd = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* data = static_cast<std::string*>(lv_obj_get_user_data(dd));
                if (data) {
                    int idx = lv_dropdown_get_selected(dd);
                    auto& ctrl = helix::led::LedController::instance();
                    const auto& effs = ctrl.effects().effects();
                    if (idx >= 0 && idx < static_cast<int>(effs.size())) {
                        get_led_settings_overlay().handle_effect_selected(*data, effs[idx].name);
                    }
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_VALUE_CHANGED, dd_key);

        lv_obj_add_event_cb(
            dropdown,
            [](lv_event_t* e) { delete static_cast<std::string*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, dd_key);

        return;
    }

    if (action.action_type == "wled_preset") {
        // Simple spinbox / text for preset ID
        lv_obj_t* label = lv_label_create(container);
        lv_label_set_text(label, fmt::format(lv_tr("Preset ID: {}"), action.wled_preset).c_str());
        lv_obj_set_style_text_color(label, theme_manager_get_color("text"), 0);

        lv_obj_t* slider = lv_slider_create(create_slider_frame(container));
        lv_obj_set_width(slider, lv_pct(100));
        lv_slider_set_range(slider, 1, 50);
        lv_slider_set_value(slider, action.wled_preset > 0 ? action.wled_preset : 1, LV_ANIM_OFF);

        struct WledSliderData {
            std::string key;
            lv_obj_t* label;
        };
        auto* ws_data = new WledSliderData{state_key, label};
        lv_obj_set_user_data(slider, ws_data);

        lv_obj_add_event_cb(
            slider,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] wled_preset_changed");
                auto* s = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* data = static_cast<WledSliderData*>(lv_obj_get_user_data(s));
                if (data) {
                    int value = lv_slider_get_value(s);
                    lv_label_set_text(data->label,
                                      fmt::format(lv_tr("Preset ID: {}"), value).c_str());
                    get_led_settings_overlay().handle_wled_preset_selected(data->key, value);
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_VALUE_CHANGED, ws_data);

        lv_obj_add_event_cb(
            slider,
            [](lv_event_t* e) { delete static_cast<WledSliderData*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, ws_data);

        return;
    }

    if (action.action_type == "macro") {
        auto& ctrl = helix::led::LedController::instance();
        const auto& macros = ctrl.macro().macros();

        if (macros.empty()) {
            lv_obj_t* label = lv_label_create(container);
            lv_label_set_text(label, lv_tr("No macros available"));
            lv_obj_set_style_text_color(label, theme_manager_get_color("text_subtle"), 0);
            return;
        }

        lv_obj_t* dropdown = lv_dropdown_create(container);
        std::string opts;
        int selected_idx = 0;
        for (size_t i = 0; i < macros.size(); i++) {
            if (i > 0)
                opts += "\n";
            opts += macros[i].display_name;
            if (macros[i].on_macro == action.macro_gcode ||
                macros[i].toggle_macro == action.macro_gcode) {
                selected_idx = static_cast<int>(i);
            }
        }
        lv_dropdown_set_options(dropdown, opts.c_str());
        lv_dropdown_set_selected(dropdown, selected_idx);
        lv_obj_set_width(dropdown, lv_pct(100));
        lv_obj_set_style_border_width(dropdown, 0, 0);

        auto* dd_key = new std::string(state_key);
        lv_obj_set_user_data(dropdown, dd_key);

        lv_obj_add_event_cb(
            dropdown,
            [](lv_event_t* e) {
                LVGL_SAFE_EVENT_CB_BEGIN("[LedSettingsOverlay] macro_selected");
                auto* dd = static_cast<lv_obj_t*>(lv_event_get_target(e));
                auto* data = static_cast<std::string*>(lv_obj_get_user_data(dd));
                if (data) {
                    int idx = lv_dropdown_get_selected(dd);
                    auto& ctrl = helix::led::LedController::instance();
                    const auto& ms = ctrl.macro().macros();
                    if (idx >= 0 && idx < static_cast<int>(ms.size())) {
                        // Use on_macro or toggle_macro as the gcode identifier
                        std::string gcode =
                            ms[idx].on_macro.empty() ? ms[idx].toggle_macro : ms[idx].on_macro;
                        get_led_settings_overlay().handle_macro_selected(*data, gcode);
                    }
                }
                LVGL_SAFE_EVENT_CB_END();
            },
            LV_EVENT_VALUE_CHANGED, dd_key);

        lv_obj_add_event_cb(
            dropdown,
            [](lv_event_t* e) { delete static_cast<std::string*>(lv_event_get_user_data(e)); },
            LV_EVENT_DELETE, dd_key);

        return;
    }
}

void LedSettingsOverlay::handle_action_type_changed(const std::string& state_key,
                                                    int dropdown_index) {
    // Use the stored action_type_options_ to map dropdown index to type string
    if (dropdown_index < 0 || dropdown_index >= static_cast<int>(action_type_options_.size())) {
        return;
    }

    std::string new_type = action_type_options_[dropdown_index];
    spdlog::info("[{}] Action type changed for '{}': {}", get_name(), state_key, new_type);

    // Build new action with sensible defaults
    helix::led::LedStateAction action;
    action.action_type = new_type;

    if (new_type == "brightness") {
        action.brightness = 100;
    } else if (new_type == "color") {
        action.color = 0xFFFFFF;
        action.brightness = 100;
    } else if (new_type == "effect") {
        auto& ctrl = helix::led::LedController::instance();
        const auto& effects = ctrl.effects().effects();
        if (!effects.empty()) {
            action.effect_name = effects[0].name;
        }
    } else if (new_type == "wled_preset") {
        action.wled_preset = 1;
    } else if (new_type == "macro") {
        auto& ctrl = helix::led::LedController::instance();
        const auto& macros = ctrl.macro().macros();
        if (!macros.empty()) {
            action.macro_gcode =
                macros[0].on_macro.empty() ? macros[0].toggle_macro : macros[0].on_macro;
        }
    }

    helix::led::LedAutoState::instance().set_mapping(state_key, action);
    save_and_evaluate(state_key);

    // Show or hide the detail row based on new action type
    std::string detail_name = fmt::format("detail_{}", state_key);
    lv_obj_t* detail = lv_obj_find_by_name(overlay_root_, detail_name.c_str());
    if (detail) {
        if (new_type == "off") {
            lv_obj_add_flag(detail, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(detail, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // SAFETY: Defer rebuild — the dropdown that fired this VALUE_CHANGED event is a
    // child of the container that rebuild_contextual_controls() will clean (issue #80).
    lifetime_.defer("LedSettingsOverlay::action_type_rebuild", [this, state_key]() {
        if (!overlay_root_)
            return;
        std::string ctx_name = fmt::format("ctx_{}", state_key);
        lv_obj_t* ctx = lv_obj_find_by_name(overlay_root_, ctx_name.c_str());
        rebuild_contextual_controls(state_key, ctx);
    });
}

void LedSettingsOverlay::handle_brightness_changed(const std::string& state_key, int value) {
    auto& auto_state = helix::led::LedAutoState::instance();
    const auto* existing = auto_state.get_mapping(state_key);
    helix::led::LedStateAction action;
    if (existing) {
        action = *existing;
    }
    action.brightness = value;
    auto_state.set_mapping(state_key, action);
    save_and_evaluate(state_key);
}

void LedSettingsOverlay::handle_color_selected(const std::string& state_key, uint32_t color) {
    spdlog::info("[{}] Color selected for '{}': 0x{:06X}", get_name(), state_key, color);

    auto& auto_state = helix::led::LedAutoState::instance();
    const auto* existing = auto_state.get_mapping(state_key);
    helix::led::LedStateAction action;
    if (existing) {
        action = *existing;
    }
    action.action_type = "color";
    action.color = color;
    auto_state.set_mapping(state_key, action);
    save_and_evaluate(state_key);

    const auto row = state_row_index(state_key);
    if (row && *row < auto_color_selected_pool_.size()) {
        auto_color_selected_pool_.set_int(*row, preset_index_of(color));
    }
}

void LedSettingsOverlay::handle_effect_selected(const std::string& state_key,
                                                const std::string& name) {
    spdlog::info("[{}] Effect selected for '{}': {}", get_name(), state_key, name);

    auto& auto_state = helix::led::LedAutoState::instance();
    helix::led::LedStateAction action;
    action.action_type = "effect";
    action.effect_name = name;
    auto_state.set_mapping(state_key, action);
    save_and_evaluate(state_key);
}

void LedSettingsOverlay::handle_wled_preset_selected(const std::string& state_key, int preset_id) {
    spdlog::info("[{}] WLED preset selected for '{}': {}", get_name(), state_key, preset_id);

    auto& auto_state = helix::led::LedAutoState::instance();
    helix::led::LedStateAction action;
    action.action_type = "wled_preset";
    action.wled_preset = preset_id;
    auto_state.set_mapping(state_key, action);
    save_and_evaluate(state_key);
}

void LedSettingsOverlay::handle_macro_selected(const std::string& state_key,
                                               const std::string& gcode) {
    spdlog::info("[{}] Macro selected for '{}': {}", get_name(), state_key, gcode);

    auto& auto_state = helix::led::LedAutoState::instance();
    helix::led::LedStateAction action;
    action.action_type = "macro";
    action.macro_gcode = gcode;
    auto_state.set_mapping(state_key, action);
    save_and_evaluate(state_key);
}

void LedSettingsOverlay::save_and_evaluate(const std::string& state_key) {
    (void)state_key; // Used for logging context only
    helix::led::LedAutoState::instance().save_config();
    helix::led::LedAutoState::instance().evaluate();
}

} // namespace helix::settings
