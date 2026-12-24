// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_keyboard_manager.h"

#include "ui_breakpoint.h"
#include "ui_effects.h"
#include "ui_event_safety.h"
#include "ui_fonts.h"
#include "ui_key_nav.h"
#include "ui_keycap_style.h"
#include "ui_nav_manager.h"
#include "ui_text_edit_menu.h"
#include "ui_text_input.h"
#include "ui_utils.h"

#include "config.h"
#include "core/observer_factory.h"
#include "display_settings_manager.h"
#include "keyboard_layout_provider.h"
#include "platform_capabilities.h"
#include "theme_manager.h"

// For lv_buttonmatrix_t::button_areas — the real per-button rects LVGL laid out.
// There is no public getter; see buttonmatrix_button_area() below.
#include "lvgl/src/widgets/buttonmatrix/lv_buttonmatrix_private.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>

#ifdef __ANDROID__
#include <SDL.h>
#endif

using namespace helix;

namespace {

/**
 * @brief Absolute screen rect of one button in a button matrix.
 *
 * `button_areas[]` is stored relative to the widget origin — lv_buttonmatrix.c
 * copies the entry and then adds the object's coords before drawing — so translate
 * it the same way here.
 *
 * @param obj     Button matrix (or keyboard, which derives from it)
 * @param btn_id  Button index, counting real buttons only (NOT map indices, which
 *                include "\n" row separators)
 * @param out     Receives the absolute rect
 * @return false if the matrix has no laid-out buttons or btn_id is out of range
 */
bool buttonmatrix_button_area(lv_obj_t* obj, uint32_t btn_id, lv_area_t* out) {
    auto* btnm = reinterpret_cast<lv_buttonmatrix_t*>(obj);
    if (!btnm || !btnm->button_areas || btn_id >= btnm->btn_cnt) {
        return false;
    }
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    *out = btnm->button_areas[btn_id];
    lv_area_move(out, coords.x1, coords.y1);
    return true;
}

} // namespace

// Macro for keyboard button control flags
#define LV_KB_BTN(width) static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | (width))

// Animation timing constants
static constexpr int32_t kKeyboardSlideDurationMs = 200;
static constexpr int32_t kKeyboardExitDurationMs = 150;

// STATIC DATA

// Alternative character mapping table (Gboard-style layout)
const KeyboardManager::AltCharMapping KeyboardManager::alt_char_map_[] = {
    // Top row (Q-P) -> numbers 1-0
    {'Q', "1"},
    {'q', "1"},
    {'W', "2"},
    {'w', "2"},
    {'E', "3"},
    {'e', "3"},
    {'R', "4"},
    {'r', "4"},
    {'T', "5"},
    {'t', "5"},
    {'Y', "6"},
    {'y', "6"},
    {'U', "7"},
    {'u', "7"},
    {'I', "8"},
    {'i', "8"},
    {'O', "9"},
    {'o', "9"},
    {'P', "0"},
    {'p', "0"},
    // Middle row (A-L) -> symbols
    {'A', "@"},
    {'a', "@"},
    {'S', "#"},
    {'s', "#"},
    {'D', "$"},
    {'d', "$"},
    {'F', "_"},
    {'f', "_"},
    {'G', "&"},
    {'g', "&"},
    {'H', "-"},
    {'h', "-"},
    {'J', "+"},
    {'j', "+"},
    {'K', "("},
    {'k', "("},
    {'L', ")"},
    {'l', ")"},
    // Bottom row (Z-M) -> symbols
    {'Z', "*"},
    {'z', "*"},
    {'X', "\""},
    {'x', "\""},
    {'C', "'"},
    {'c', "'"},
    {'V', ":"},
    {'v', ":"},
    {'B', ";"},
    {'b', ";"},
    {'N', "!"},
    {'n', "!"},
    {'M', "?"},
    {'m', "?"},
    // Bottom-row punctuation. Unlike the letters these carry a multi-character set:
    // hold for the first, slide onto the popover for the rest. Every character here
    // is otherwise unreachable from the alpha layer entirely — '=' in particular is
    // constant in Klipper macros (PROFILE=default, Z=0.1) and otherwise needs two
    // layer switches (?123 then #+=) to reach.
    //
    // Order is the initial default only; promote_alternative() reorders it in place
    // as the user picks, so element 0 tracks their last choice for the session.
    {',', "=<>"},
    {'.', "/[]"},
    {0, nullptr} // Sentinel
};

// Improved numeric keyboard with PERIOD
static const char* const kb_map_num_improved[] = {
    "1",   "2", "3", ICON_KEYBOARD_CLOSE, "\n",
    "4",   "5", "6", ICON_CHECK,          "\n",
    "7",   "8", "9", ICON_BACKSPACE,      "\n",
    "+/-", "0", ".", ICON_CHEVRON_LEFT,   ICON_CHEVRON_RIGHT,
    ""};

static const lv_buttonmatrix_ctrl_t kb_ctrl_num_improved[] = {
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_KEYBOARD_CTRL_BUTTON_FLAGS | 2),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_KEYBOARD_CTRL_BUTTON_FLAGS | 2),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(2),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_POPOVER | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_CHECKED | 1),
    static_cast<lv_buttonmatrix_ctrl_t>(LV_BUTTONMATRIX_CTRL_CHECKED | 1)};

// SINGLETON INSTANCE

KeyboardManager& KeyboardManager::instance() {
    static KeyboardManager instance;
    return instance;
}

// HELPER METHODS

const char* KeyboardManager::find_alternatives(char base_char) const {
    // A user-reordered list wins over the shipped order for this session.
    auto it = alt_order_.find(base_char);
    if (it != alt_order_.end()) {
        return it->second.c_str();
    }
    for (size_t i = 0; alt_char_map_[i].alternatives != nullptr; i++) {
        if (alt_char_map_[i].base_char == base_char) {
            return alt_char_map_[i].alternatives;
        }
    }
    return nullptr;
}

void KeyboardManager::promote_alternative(char base_char, char chosen) {
    if (base_char == 0 || chosen == 0) {
        return;
    }

    // Seed this key's mutable order from the shipped table on first promotion.
    auto it = alt_order_.find(base_char);
    std::string order;
    if (it != alt_order_.end()) {
        order = it->second;
    } else {
        const char* shipped = nullptr;
        for (size_t i = 0; alt_char_map_[i].alternatives != nullptr; i++) {
            if (alt_char_map_[i].base_char == base_char) {
                shipped = alt_char_map_[i].alternatives;
                break;
            }
        }
        if (!shipped) {
            return; // Key has no alternates at all.
        }
        order = shipped;
    }

    const size_t pos = order.find(chosen);
    if (pos == std::string::npos || pos == 0) {
        return; // Not one of this key's alternates, or already the default.
    }

    order.erase(pos, 1);
    order.insert(order.begin(), chosen);
    alt_order_[base_char] = std::move(order);

    // The on-key hint draws element 0, so it now shows a different character —
    // repaint so the key reflects the new default immediately rather than at the
    // next unrelated invalidation.
    if (keyboard_ != nullptr) {
        lv_obj_invalidate(keyboard_);
    }

    spdlog::info("[KeyboardManager] '{}' default alternate is now '{}'", log_char(base_char),
                 log_char(chosen));
}

bool KeyboardManager::point_in_area(const lv_area_t* area, const lv_point_t* point) const {
    return (point->x >= area->x1 && point->x <= area->x2 && point->y >= area->y1 &&
            point->y <= area->y2);
}

void KeyboardManager::overlay_cleanup() {
    // Every caller runs inside input-event dispatch: longpress_reset() fires from
    // the keyboard's LV_EVENT_RELEASED handler, and hide() (which calls it) runs
    // from keyboard READY/CANCEL and textarea DEFOCUSED handlers. A synchronous
    // safe_delete() here deletes a widget while LVGL is mid-dispatch, which can
    // corrupt the global event linked list and detonate later at an unrelated
    // malloc (#776/#983 signature). Defer the delete so it lands via
    // lv_obj_delete_async(), outside the current dispatch. safe_delete_deferred()
    // hides immediately and nulls overlay_ synchronously, so show_overlay() can
    // safely assign a fresh overlay right after.
    helix::ui::safe_delete_deferred(overlay_);
}

void KeyboardManager::longpress_reset() {
    overlay_cleanup();
    alternatives_ = nullptr;
    pressed_char_ = 0;
    pressed_btn_id_ = 0;
}

void KeyboardManager::show_overlay(const lv_area_t* key_area, const char* alternatives) {
    if (!alternatives || !alternatives[0]) {
        spdlog::debug("[KeyboardManager] No alternatives to display");
        return;
    }

    overlay_cleanup();

    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        spdlog::warn("[KeyboardManager] show_overlay: no active screen");
        return;
    }

    size_t alt_count = strlen(alternatives);
    // Size the cells from the popup's font so they stay usable at micro
    // (CC1 480x272) and scale up cleanly on larger panels.
    const lv_font_t* overlay_font = theme_manager_get_font("font_heading");
    if (!overlay_font)
        overlay_font = &noto_sans_20;
    const int32_t font_h = theme_manager_get_font_height(overlay_font);
    const int32_t char_width = static_cast<int32_t>(font_h * 2);
    const int32_t char_height = static_cast<int32_t>(font_h * 2.5f);
    const int32_t padding = font_h / 3;
    int32_t overlay_width = (static_cast<int32_t>(alt_count) * char_width) + (padding * 2);
    int32_t overlay_height = char_height;

    const std::string width_str = std::to_string(overlay_width);
    const std::string height_str = std::to_string(overlay_height);
    const std::string pad_str = std::to_string(padding);
    const char* popup_attrs[] = {"width", width_str.c_str(), "height", height_str.c_str(),
                                 "pad",   pad_str.c_str(),   nullptr};
    overlay_ = static_cast<lv_obj_t*>(lv_xml_create(screen, "keyboard_alt_popup", popup_attrs));
    if (!overlay_) {
        spdlog::error("[KeyboardManager] show_overlay: failed to create overlay");
        return;
    }

    for (size_t i = 0; i < alt_count; i++) {
        char char_str[2] = {alternatives[i], '\0'};
        const char* cell_attrs[] = {"text", char_str, nullptr};
        auto* cell =
            static_cast<lv_obj_t*>(lv_xml_create(overlay_, "keyboard_alt_cell", cell_attrs));
        if (cell) {
            lv_obj_set_user_data(cell, (void*)(uintptr_t)alternatives[i]);
        }
    }

    int32_t key_center_x = (key_area->x1 + key_area->x2) / 2;
    int32_t overlay_x = key_center_x - (overlay_width / 2);
    int32_t overlay_y = key_area->y1 - overlay_height - 10;

    int32_t screen_width = lv_obj_get_width(screen);

    if (overlay_x < 0) {
        overlay_x = 0;
    } else if (overlay_x + overlay_width > screen_width) {
        overlay_x = screen_width - overlay_width;
    }

    if (overlay_y < 0) {
        overlay_y = key_area->y2 + 10;
    }

    lv_obj_set_pos(overlay_, overlay_x, overlay_y);
    lv_obj_move_to_index(overlay_, -1);
    lv_obj_update_layout(overlay_);

    spdlog::info("[KeyboardManager] Showing overlay with {} alternatives at ({}, {})", alt_count,
                 overlay_x, overlay_y);
}

void KeyboardManager::apply_keyboard_mode() {
    if (keyboard_ == nullptr) {
        return;
    }

    spdlog::trace("[KeyboardManager] apply_keyboard_mode() called, mode={}", (int)mode_);

    keyboard_layout_mode_t layout_mode;
    const char* mode_name = "";

    switch (mode_) {
    case MODE_ALPHA_LC:
        layout_mode = KEYBOARD_LAYOUT_ALPHA_LC;
        mode_name = "alpha lowercase";
        break;
    case MODE_ALPHA_UC:
        layout_mode = KEYBOARD_LAYOUT_ALPHA_UC;
        mode_name = caps_lock_ ? "alpha uppercase (CAPS LOCK)" : "alpha uppercase (one-shot)";
        break;
    case MODE_NUMBERS_SYMBOLS:
        layout_mode = KEYBOARD_LAYOUT_NUMBERS_SYMBOLS;
        mode_name = "numbers/symbols";
        break;
    case MODE_ALT_SYMBOLS:
        layout_mode = KEYBOARD_LAYOUT_ALT_SYMBOLS;
        mode_name = "alternative symbols (#+= mode)";
        break;
    default:
        layout_mode = KEYBOARD_LAYOUT_ALPHA_LC;
        mode_name = "alpha lowercase (fallback)";
        break;
    }

    keyboard_layout_apply(keyboard_, layout_mode, caps_lock_);

    spdlog::debug("[KeyboardManager] Switched to {}", mode_name);
    lv_obj_invalidate(keyboard_);
}

// EVENT CALLBACKS

void KeyboardManager::textarea_focus_event_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("textarea_focus_event_cb");

    auto& mgr = KeyboardManager::instance();
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t* textarea = lv_event_get_target_obj(e);

    // A key or remote moving focus onto a field only highlights it; OK raises the keyboard
    // (KeyNavigator), and its move into the keyboard leaves the keyboard up.
    lv_obj_t* key_target = helix::ui::KeyNavigator::instance().moving_focus_to();
    if (code == LV_EVENT_FOCUSED && key_target == textarea) {
        return;
    }
    if (code == LV_EVENT_DEFOCUSED && key_target != nullptr && key_target == mgr.get_instance()) {
        return;
    }

    if (code == LV_EVENT_FOCUSED) {
        // Suppress keyboard when focus is a side effect of scrolling — LVGL fires
        // FOCUSED on whatever the finger lands on, even during a swipe gesture.
        // The device that raised the focus, so a second pointer's scroll state
        // cannot suppress a keyboard the user legitimately asked for.
        lv_indev_t* indev = lv_event_get_indev(e);
        if (!indev) {
            indev = lv_indev_active();
        }
        if (indev && lv_indev_get_scroll_obj(indev)) {
            spdlog::debug("[KeyboardManager] Suppressed keyboard — input device is scrolling");
            return;
        }
        spdlog::debug("[KeyboardManager] Textarea focused: {}", (void*)textarea);
        mgr.context_textarea_ = textarea;
        mgr.show(textarea);
    } else if (code == LV_EVENT_DEFOCUSED) {
        spdlog::debug("[KeyboardManager] Textarea defocused: {}", (void*)textarea);
        mgr.context_textarea_ = nullptr;
        mgr.hide();
    } else if (code == LV_EVENT_CLICKED) {
        // Closing the keyboard leaves the field focused, and LVGL sends no FOCUSED for a
        // tap on the object that has focus, so the tap itself has to raise it. hide()
        // unlinks the field at once; is_visible() stays true while the keyboard slides out.
        // A keypad's click is OK released after its press closed the keyboard: KeyNavigator
        // owns OK on a field. `ctl click` has no device.
        lv_indev_t* indev = lv_event_get_indev(e);
        if (indev != nullptr && lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD) {
            return;
        }
        if (!mgr.is_visible() || lv_keyboard_get_textarea(mgr.keyboard_) != textarea) {
            spdlog::debug("[KeyboardManager] Focused textarea tapped: {}", (void*)textarea);
            mgr.show(textarea);
        }
    }

    LVGL_SAFE_EVENT_CB_END();
}

void KeyboardManager::textarea_delete_event_cb(lv_event_t* e) {
    auto& mgr = KeyboardManager::instance();
    lv_obj_t* textarea = lv_event_get_target_obj(e);

    if (mgr.context_textarea_.names_dying(textarea)) {
        spdlog::debug("[KeyboardManager] Textarea deleted while focused: {}", (void*)textarea);
        mgr.context_textarea_ = nullptr;
        mgr.hide();
    }
    mgr.reveal_targets_.erase(textarea);
    mgr.scroll_containers_.erase(textarea);
}

void KeyboardManager::longpress_event_handler(lv_event_t* e) {
    // HOLD_DECLINES_OK: the alternates popover picks its character on the release,
    // so a hold here never ends the press.
    LVGL_SAFE_EVENT_CB_BEGIN("longpress_event_handler");

    auto& mgr = KeyboardManager::instance();
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t* keyboard = lv_event_get_target_obj(e);

    if (keyboard == nullptr) {
        spdlog::warn("[KeyboardManager] longpress_event_handler: keyboard target is NULL");
        return;
    }

    // Per-keystroke chatter stays at trace: the ring buffer that backs the debug
    // bundle's log_tail keeps everything from debug up, so anything logged here
    // at debug evicts the diagnostic window one keypress at a time. Bundle
    // 5HLV7EAJ arrived with 1776 of its 2000 lines spent on this handler and a
    // total span of 3m50s — the reported fault had long since scrolled out.
    spdlog::trace("[KeyboardManager] EVENT RECEIVED: code={}", (int)code);

    if (code == LV_EVENT_PRESSED) {
        uint32_t btn_id = lv_buttonmatrix_get_selected_button(keyboard);
        const char* btn_text = lv_buttonmatrix_get_button_text(keyboard, btn_id);

        if (btn_text && (strcmp(btn_text, "XYZ") == 0 || strcmp(btn_text, "?123") == 0)) {
            return;
        }

        bool is_non_printing =
            lv_buttonmatrix_has_button_ctrl(keyboard, btn_id, LV_BUTTONMATRIX_CTRL_CUSTOM_1);

        if (is_non_printing) {
            return;
        }

        mgr.longpress_state_ = LP_PRESSED;
        mgr.pressed_btn_id_ = btn_id;
        mgr.pressed_char_ = (btn_text && btn_text[0]) ? btn_text[0] : 0;

        // The device that delivered THIS event, not "whichever device is active".
        // Those differ once more than one pointer indev exists — a touchscreen plus a
        // USB mouse (which HelixScreen supports), or the ctl synthetic pointer — and
        // lv_indev_active() can then hand back the other device, making press_point_
        // the mouse's idle position instead of where the finger actually landed.
        lv_indev_t* indev = lv_event_get_indev(e);
        if (!indev) {
            indev = lv_indev_active();
        }
        if (indev) {
            lv_indev_get_point(indev, &mgr.press_point_);
        }

        if (btn_text && btn_text[0] && !btn_text[1]) {
            mgr.alternatives_ = mgr.find_alternatives(btn_text[0]);
            if (mgr.alternatives_) {
                spdlog::trace("[KeyboardManager] PRESSED '{}' - has alternatives: '{}'",
                              mgr.log_char(btn_text[0]), mgr.alternatives_);
            }
        }

    } else if (code == LV_EVENT_LONG_PRESSED) {
        if (mgr.longpress_state_ == LP_PRESSED && mgr.alternatives_ != nullptr) {
            mgr.longpress_state_ = LP_LONG_DETECTED;

            // The real key rect, not a fixed box around the touch point. This is both
            // the popover anchor and the "released back on the key" hit test below, so
            // a fixed box is the wrong size for the overlay on large screens and
            // swallows neighboring keys on small ones.
            lv_area_t btn_area;
            if (!buttonmatrix_button_area(keyboard, mgr.pressed_btn_id_, &btn_area)) {
                // No real rect for this key, so abandon the long-press rather than
                // invent one. A fixed box around press_point_ would turn "unknown" into
                // "wrong": if press_point_ did not match the button (a second pointer
                // device, a stale sample), the box would land on a different key, the
                // popover would draw over it, and the release would be judged outside,
                // silently canceling. Staying in LP_PRESSED instead lets the release
                // fall through to the normal VALUE_CHANGED path, so the key types its
                // primary character. Losing the alternate is a far better failure than
                // typing nothing.
                spdlog::warn("[KeyboardManager] No button rect for id {} — long-press skipped",
                             mgr.pressed_btn_id_);
                mgr.longpress_state_ = LP_PRESSED;
                // Return inside the SAFE_EVENT_CB try block; the single _END at the
                // bottom closes it. Calling _END here would double-close the try.
                return;
            }

            mgr.pressed_key_area_ = btn_area;
            mgr.show_overlay(&btn_area, mgr.alternatives_);

            // Nothing is inserted yet. Insertion happens on RELEASE so that sliding
            // onto an exposed alternative selects it, and sliding away cancels.
            // Inserting here would make the overlay decorative: the character would
            // be committed before the user could aim at it, and sliding away to
            // cancel would still leave it in the field.
            spdlog::info("[KeyboardManager] LONG_PRESSED '{}' - overlay shown, awaiting release",
                         mgr.pressed_char_ ? mgr.log_char(mgr.pressed_char_) : '?');
        }

    } else if (code == LV_EVENT_RELEASED) {
        spdlog::trace("[KeyboardManager] RELEASED event - state={}, overlay={}, textarea={}",
                      (int)mgr.longpress_state_, (void*)mgr.overlay_, (void*)mgr.context_textarea_);

        if (mgr.longpress_state_ == LP_LONG_DETECTED && mgr.overlay_ != nullptr) {
            // Slide-to-select mode: check release position to pick a character
            // Same reasoning as the press: read the release position from the device
            // that delivered this event, not from whichever happens to be active.
            lv_indev_t* indev = lv_event_get_indev(e);
            if (!indev) {
                indev = lv_indev_active();
            }
            lv_point_t release_point;

            spdlog::info("[KeyboardManager] Long-press mode active, checking release position");

            // What a release with no sliding commits. Insertion happens on
            // release rather than on long-press, so this must also cover the
            // no-indev path below — otherwise the keystroke is silently dropped.
            const char in_place_char =
                (mgr.auto_insert_alt_ && mgr.alternatives_ && mgr.alternatives_[0])
                    ? mgr.alternatives_[0]
                    : mgr.pressed_char_;

            if (indev) {
                lv_indev_get_point(indev, &release_point);
                spdlog::info("[KeyboardManager] Release point: ({}, {})", release_point.x,
                             release_point.y);

                lv_area_t overlay_area;
                lv_obj_get_coords(mgr.overlay_, &overlay_area);

                bool release_in_overlay = mgr.point_in_area(&overlay_area, &release_point);
                spdlog::info("[KeyboardManager] Release in overlay area: {}", release_in_overlay);

                uint32_t child_count = lv_obj_get_child_count(mgr.overlay_);
                char selected_char = 0;

                if (release_in_overlay && child_count > 0) {
                    int32_t min_dist = INT32_MAX;
                    for (uint32_t i = 0; i < child_count; i++) {
                        lv_obj_t* label = lv_obj_get_child(mgr.overlay_, static_cast<int32_t>(i));
                        lv_area_t label_area;
                        lv_obj_get_coords(label, &label_area);
                        char label_char = (char)(uintptr_t)lv_obj_get_user_data(label);

                        int32_t label_center_x = (label_area.x1 + label_area.x2) / 2;
                        int32_t dist = abs(release_point.x - label_center_x);

                        if (dist < min_dist) {
                            min_dist = dist;
                            selected_char = label_char;
                        }
                    }
                    spdlog::info("[KeyboardManager] Selected nearest label '{}' (dist={})",
                                 mgr.log_char(selected_char), min_dist);
                }

                if (selected_char != 0 && mgr.context_textarea_ != nullptr) {
                    char str[2] = {selected_char, '\0'};
                    lv_textarea_add_text(mgr.context_textarea_, str);
                    spdlog::info("[KeyboardManager] Inserted alternative character: '{}'",
                                 mgr.log_char(selected_char));
                    // Deliberately picked off the popover, so make it this key's new
                    // default. Must come after every read of mgr.alternatives_ above:
                    // promoting rewrites the backing string and invalidates the
                    // c_str() that alternatives_ points at.
                    const char base = mgr.pressed_char_;
                    mgr.alternatives_ = nullptr;
                    mgr.promote_alternative(base, selected_char);
                } else if (mgr.point_in_area(&mgr.pressed_key_area_, &release_point)) {
                    // Held and released without sliding. A long-press is a deliberate
                    // request for the alternate, so honour it rather than falling back
                    // to the primary — this is the one-gesture path (hold 'f' -> '_')
                    // that users rely on.
                    // With auto_insert_alt_ off, the release lands on the primary
                    // instead and the alternate requires sliding onto the popover.
                    if (in_place_char != 0 && mgr.context_textarea_ != nullptr) {
                        char str[2] = {in_place_char, '\0'};
                        lv_textarea_add_text(mgr.context_textarea_, str);
                        spdlog::info("[KeyboardManager] Release on key - inserted '{}'",
                                     mgr.log_char(in_place_char));
                    }
                } else {
                    spdlog::info("[KeyboardManager] Released outside - cancelled");
                }
            } else if (in_place_char != 0 && mgr.context_textarea_ != nullptr) {
                // No active indev to locate the release: treat it as a release in
                // place rather than dropping the keystroke.
                char str[2] = {in_place_char, '\0'};
                lv_textarea_add_text(mgr.context_textarea_, str);
                spdlog::warn("[KeyboardManager] No indev at release - inserted '{}' in place",
                             mgr.log_char(in_place_char));
            }

            spdlog::info("[KeyboardManager] Cleaning up overlay");
            mgr.longpress_reset();
            mgr.longpress_state_ = LP_IDLE;

        } else if (mgr.longpress_state_ == LP_PRESSED) {
            spdlog::trace("[KeyboardManager] Short press - normal input");
            mgr.longpress_reset();
            mgr.longpress_state_ = LP_IDLE;
        }
    }

    LVGL_SAFE_EVENT_CB_END();
}

void KeyboardManager::keyboard_event_cb(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("keyboard_event_cb");

    auto& mgr = KeyboardManager::instance();
    lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t* keyboard = lv_event_get_target_obj(e);

    if (keyboard == nullptr) {
        spdlog::warn("[KeyboardManager] keyboard_event_cb: keyboard target is NULL");
        return;
    }

    if (code == LV_EVENT_READY) {
        spdlog::debug("[KeyboardManager] Enter pressed");
    } else if (code == LV_EVENT_CANCEL) {
        spdlog::debug("[KeyboardManager] Close pressed - hiding keyboard");
        mgr.hide();
    } else if (code == LV_EVENT_VALUE_CHANGED) {
        if (mgr.longpress_state_ == LP_LONG_DETECTED || mgr.longpress_state_ == LP_ALT_SELECTED) {
            spdlog::trace("[KeyboardManager] Ignoring VALUE_CHANGED during long-press mode");
            return;
        }

        uint32_t btn_id = lv_buttonmatrix_get_selected_button(keyboard);
        const char* btn_text = lv_buttonmatrix_get_button_text(keyboard, btn_id);

        bool is_non_printing =
            lv_buttonmatrix_has_button_ctrl(keyboard, btn_id, LV_BUTTONMATRIX_CTRL_CUSTOM_1);

        spdlog::trace(
            "[KeyboardManager] VALUE_CHANGED: btn_id={}, btn_text='{}', is_non_printing={}", btn_id,
            btn_text ? btn_text : "NULL", is_non_printing);

        if (is_non_printing) {
            if (btn_text && strcmp(btn_text, "?123") == 0) {
                mgr.mode_ = MODE_NUMBERS_SYMBOLS;
                mgr.shift_just_pressed_ = false;
                mgr.one_shot_shift_ = false;
                mgr.caps_lock_ = false;
                mgr.apply_keyboard_mode();
                spdlog::debug("[KeyboardManager] Mode switch: ?123 -> numbers/symbols");

            } else if (btn_text && strcmp(btn_text, "XYZ") == 0) {
                mgr.mode_ = MODE_ALPHA_LC;
                mgr.shift_just_pressed_ = false;
                mgr.one_shot_shift_ = false;
                mgr.caps_lock_ = false;
                mgr.apply_keyboard_mode();
                spdlog::debug("[KeyboardManager] Mode switch: AB -> alpha lowercase");

            } else if (btn_text && strcmp(btn_text, "#+=") == 0) {
                mgr.mode_ = MODE_ALT_SYMBOLS;
                mgr.apply_keyboard_mode();
                spdlog::debug("[KeyboardManager] Mode switch: #+= -> alternative symbols");

            } else if (btn_text && strcmp(btn_text, "123") == 0) {
                mgr.mode_ = MODE_NUMBERS_SYMBOLS;
                mgr.apply_keyboard_mode();
                spdlog::debug("[KeyboardManager] Mode switch: 123 -> numbers/symbols");

            } else if (btn_text && (strcmp(btn_text, ICON_KEYBOARD_SHIFT) == 0 ||
                                    strcmp(btn_text, ICON_KEYBOARD_CAPS) == 0)) {
                if (mgr.shift_just_pressed_ && !mgr.caps_lock_) {
                    mgr.caps_lock_ = true;
                    mgr.one_shot_shift_ = false;
                    mgr.shift_just_pressed_ = false;
                    mgr.mode_ = MODE_ALPHA_UC;
                    spdlog::debug("[KeyboardManager] Shift: Caps Lock ON");
                } else if (mgr.caps_lock_) {
                    mgr.caps_lock_ = false;
                    mgr.one_shot_shift_ = false;
                    mgr.shift_just_pressed_ = false;
                    mgr.mode_ = MODE_ALPHA_LC;
                    spdlog::debug("[KeyboardManager] Shift: Caps Lock OFF -> lowercase");
                } else {
                    mgr.one_shot_shift_ = true;
                    mgr.shift_just_pressed_ = true;
                    mgr.caps_lock_ = false;
                    mgr.mode_ = MODE_ALPHA_UC;
                    spdlog::debug("[KeyboardManager] Shift: One-shot uppercase");
                }
                mgr.apply_keyboard_mode();

            } else if (btn_text && strcmp(btn_text, ICON_KEYBOARD_RETURN) == 0) {
                if (mgr.context_textarea_) {
                    if (!lv_textarea_get_one_line(mgr.context_textarea_)) {
                        lv_textarea_add_char(mgr.context_textarea_, '\n');
                        spdlog::debug("[KeyboardManager] Enter: newline inserted (multiline)");
                        return;
                    }
                    // Single-line: fire READY so forms can handle Enter-to-next-field.
                    // Save current textarea — if a handler switches to another field via
                    // show(), context_textarea_ will change and we should NOT hide.
                    lv_obj_t* ta_before = mgr.context_textarea_;
                    lv_obj_send_event(ta_before, LV_EVENT_READY, nullptr);
                    if (mgr.context_textarea_ != ta_before) {
                        spdlog::debug("[KeyboardManager] Enter: advanced to next field");
                        return;
                    }
                }
                mgr.hide();

            } else if (btn_text && strcmp(btn_text, ICON_KEYBOARD_CLOSE) == 0) {
                spdlog::debug("[KeyboardManager] Close button pressed");
                mgr.hide();

            } else if (btn_text && strcmp(btn_text, ICON_BACKSPACE) == 0) {
                if (mgr.context_textarea_) {
                    lv_textarea_delete_char(mgr.context_textarea_);
                }
                spdlog::trace("[KeyboardManager] Backspace");
            }
        } else {
            if (mgr.context_textarea_ && btn_text) {
                if (strcmp(btn_text, keyboard_layout_get_spacebar_text()) == 0) {
                    lv_textarea_add_char(mgr.context_textarea_, ' ');
                    spdlog::trace("[KeyboardManager] Space");
                } else {
                    lv_textarea_add_text(mgr.context_textarea_, btn_text);
                }
            }

            mgr.shift_just_pressed_ = false;

            if (mgr.one_shot_shift_ && mgr.mode_ == MODE_ALPHA_UC) {
                mgr.one_shot_shift_ = false;
                mgr.mode_ = MODE_ALPHA_LC;
                mgr.apply_keyboard_mode();
                spdlog::debug("[KeyboardManager] One-shot shift: Reverting to lowercase");
            }
        }
    }

    LVGL_SAFE_EVENT_CB_END();
}

namespace {

/// Largest share of a key's height an alternate-character hint may occupy. Above
/// roughly a third the glyph starts crowding the key's own centred letter on small
/// panels; well below it the hint looks lost on a large one.
constexpr float kHintMaxKeyFraction = 0.32f;

/// Pick the largest theme font whose glyph fits comfortably on a key of this size.
///
/// Candidates are ordered small→large; the last one that fits wins. Returns nullptr
/// when even the smallest is too big, in which case the caller draws no hint rather
/// than one that overlaps the key's letter.
const lv_font_t* pick_hint_font(int32_t btn_h, int32_t btn_w) {
    static const char* const kCandidates[] = {"font_xs", "font_small", "font_body", "font_heading"};

    const int32_t max_h = static_cast<int32_t>(static_cast<float>(btn_h) * kHintMaxKeyFraction);
    const lv_font_t* chosen = nullptr;
    const lv_font_t* smallest = nullptr;

    for (const char* token : kCandidates) {
        const lv_font_t* font = theme_manager_get_font(token);
        if (!font) {
            continue;
        }
        const int32_t h = theme_manager_get_font_height(font);
        if (h <= 0) {
            continue;
        }
        // Width check too: row-4 punctuation keys are half the width of a letter
        // key, so a font can pass on height and still not fit horizontally.
        const int32_t w = static_cast<int32_t>(static_cast<float>(h) * 0.9f);
        if (w * 3 > btn_w) { // leave the key's own glyph at least two-thirds
            continue;
        }
        if (!smallest) {
            smallest = font; // candidates are ordered small→large
        }
        if (h <= max_h) {
            chosen = font; // keep going: we want the LARGEST that still fits
        }
    }

    // Prefer proportional sizing, but fall back to the smallest font that fits at
    // all. On a micro panel even font_xs exceeds a third of the row height, and
    // returning nothing there erases every hint on the keyboard — strictly worse
    // than a snug one, since an invisible hint teaches the user nothing.
    // compute_hint_area() still refuses anything that cannot physically fit.
    return chosen ? chosen : smallest;
}

} // namespace

bool KeyboardManager::compute_hint_area(const lv_area_t& btn, int32_t hint_w, int32_t hint_h,
                                        lv_area_t* out) {
    if (!out || hint_w <= 0 || hint_h <= 0) {
        return false;
    }

    const int32_t btn_w = lv_area_get_width(&btn);
    const int32_t btn_h = lv_area_get_height(&btn);

    // Gap scales with the KEY, not the glyph. On a cramped micro key the hint has to
    // hug the corner to stay clear of the key's own centred letter; on a large key a
    // wider gap reads as deliberate rather than crammed. Deriving it from the glyph
    // instead gives every size roughly the same relative gap, which is exactly wrong:
    // the small keys are the ones short of room.
    int32_t inset = btn_h / 20;
    if (inset < 1) {
        inset = 1;
    }
    if (hint_w + 2 * inset > btn_w || hint_h + 2 * inset > btn_h) {
        inset = 1;
    }
    if (hint_w + 2 * inset > btn_w || hint_h + 2 * inset > btn_h) {
        return false; // Key too small for this glyph at any inset.
    }

    // Top-right corner of the key itself, so placement follows the real layout at
    // every breakpoint and for every key width.
    // lv_area_t edges are inclusive, so a w-wide box spans x1 .. x1 + w - 1.
    out->x2 = btn.x2 - inset;
    out->x1 = out->x2 - hint_w + 1;
    out->y1 = btn.y1 + inset;
    out->y2 = out->y1 + hint_h - 1;
    return true;
}

void KeyboardManager::keyboard_draw_alternative_chars(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("keyboard_draw_alternative_chars");

    auto& mgr = KeyboardManager::instance();
    lv_obj_t* keyboard = lv_event_get_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);

    if (keyboard == nullptr)
        return;

    const char* const* map = lv_buttonmatrix_get_map(keyboard);
    if (!map)
        return;

    const char* gray_color_str = lv_xml_get_const(
        NULL, theme_manager_is_dark_mode() ? "text_muted_dark" : "text_muted_light");
    lv_color_t gray_color = gray_color_str ? theme_manager_parse_hex_color(gray_color_str)
                                           : theme_manager_get_color("text_muted");

    // Walks the map, which interleaves "\n" row separators with real buttons.
    // button_areas[] is indexed by real buttons only, so track that separately.
    uint32_t btn_i = 0;

    for (uint32_t i = 0; map[i][0] != '\0'; i++) {
        if (strcmp(map[i], "\n") == 0) {
            continue; // Row separator: no button, no index consumed.
        }

        const uint32_t this_btn = btn_i++;
        const char* btn_text = map[i];

        if (btn_text && btn_text[0] && !btn_text[1] && (unsigned char)btn_text[0] < 128) {
            const char* alternatives = mgr.find_alternatives(btn_text[0]);

            if (alternatives && alternatives[0]) {
                // Ask the widget where it actually drew this key.
                //
                // Re-deriving the geometry by hand (unit_width = kb_width/40, a
                // per-unit width table) disagrees with LVGL's real layout: integer
                // truncation compounds across a row, padding/row-gap/border are
                // ignored, and every key width needs its own entry. The error scales
                // with resolution, so hints drift off their keys at some breakpoints
                // and onto neighbours at others.
                lv_area_t btn_area;
                if (!buttonmatrix_button_area(keyboard, this_btn, &btn_area)) {
                    continue;
                }

                // Size the hint against the KEY, not against a fixed token. Keys range
                // from roughly 48x34 at micro to 128x96 at xlarge, so any single font
                // choice is wrong at one end: font_xs is illegible on a large panel,
                // while font_small crowds the key's own centred letter on a small one.
                // Picking the largest font that stays within kHintMaxKeyFraction of
                // the key height keeps the glyph visually proportional everywhere.
                const lv_font_t* hint_font =
                    pick_hint_font(lv_area_get_height(&btn_area), lv_area_get_width(&btn_area));
                if (!hint_font) {
                    continue; // No font small enough to sit on this key.
                }
                const int32_t hint_h = theme_manager_get_font_height(hint_font);
                const int32_t hint_w = static_cast<int32_t>(hint_h * 0.9f);

                // Containment is enforced in compute_hint_area(); a false return means
                // the glyph cannot fit this key, so draw nothing rather than spill onto
                // a neighbour.
                lv_area_t alt_area;
                if (!KeyboardManager::compute_hint_area(btn_area, hint_w, hint_h, &alt_area)) {
                    continue;
                }

                lv_draw_label_dsc_t label_dsc;
                lv_draw_label_dsc_init(&label_dsc);
                label_dsc.font = hint_font;
                label_dsc.color = gray_color;
                // Muted enough to stay secondary to the key's own letter, opaque
                // enough to read without leaning in. LV_OPA_60 is too faint.
                label_dsc.opa = LV_OPA_80;

                char alt_str[2] = {alternatives[0], '\0'};
                label_dsc.text = alt_str;
                label_dsc.text_local = true;
                label_dsc.align = LV_TEXT_ALIGN_CENTER;

                lv_draw_label(layer, &label_dsc, &alt_area);
            }
        }
    }

    LVGL_SAFE_EVENT_CB_END();
}

// KEYBOARD MANAGER IMPLEMENTATION

namespace {
// Keyboard slide-up / screen-shift animations, gated once for all four call
// sites in show()/hide(). Hard-off on ESP32 regardless of the user setting:
// each animation frame moves the keyboard (near-half-screen invalidation) or
// every screen child (full-screen invalidation), and the software-rendered
// 32Hz pipeline pays 100ms-2s per such frame — the "animation" degrades into
// a multi-second input-dropping stall. Desktop keeps the setting's behavior.
bool keyboard_animations_enabled() {
#if defined(ESP_PLATFORM)
    return false;
#else
    return DisplaySettingsManager::instance().get_animations_enabled();
#endif
}

// Where a page child is headed: a slide still in flight ends at its target, not
// at the position it has reached so far.
int32_t settled_y(lv_obj_t* child) {
    lv_anim_t* a = lv_anim_get(child, (lv_anim_exec_xcb_t)lv_obj_set_y);
    return a ? a->end_value : lv_obj_get_y(child);
}

// How far @p obj still has to move with its page before the page settles.
int32_t pending_page_slide(lv_obj_t* screen, lv_obj_t* obj) {
    while (obj && lv_obj_get_parent(obj) != screen) {
        obj = lv_obj_get_parent(obj);
    }
    if (!obj || helix::ui::is_screen_chrome(obj)) {
        return 0;
    }
    return settled_y(obj) - lv_obj_get_y(obj);
}

// Slides every page child of @p screen (the keyboard and screen chrome stay put)
// to the y @p target_of returns for it, replacing any slide still in flight.
void slide_page(lv_obj_t* screen, lv_obj_t* keyboard, lv_anim_path_cb_t path,
                const std::function<int32_t(lv_obj_t*)>& target_of) {
    const bool animated = keyboard_animations_enabled();
    const uint32_t child_count = lv_obj_get_child_count(screen);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t* child = lv_obj_get_child(screen, static_cast<int32_t>(i));
        // Screen chrome (the navbar E-stop) is placed against the keyboard, not
        // shifted with the page.
        if (child == keyboard || helix::ui::is_screen_chrome(child))
            continue;

        const int32_t target_y = target_of(child);
        lv_anim_delete(child, (lv_anim_exec_xcb_t)lv_obj_set_y);
        const int32_t current_y = lv_obj_get_y(child);
        if (current_y == target_y)
            continue;
        if (!animated) {
            lv_obj_set_y(child, target_y);
            continue;
        }

        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, child);
        lv_anim_set_values(&a, current_y, target_y);
        lv_anim_set_duration(&a, 200);
        lv_anim_set_exec_cb(&a, (lv_anim_exec_xcb_t)lv_obj_set_y);
        lv_anim_set_path_cb(&a, path);
        lv_anim_start(&a);
    }
}

// Which depth treatment the keys get, resolved once: neither the hardware tier
// nor the build config changes at runtime. Constrained hardware drops the
// per-key box shadow for a border rather than going flat, and ESP32 keeps the
// no-shadow-at-all tuning the rest of this file is built around.
// HELIX_KEY_DEPTH forces a branch, for a device that renders slower than its
// tier suggests and for checking every branch on one development machine.
helix::ui::KeycapDepth resolve_keycap_depth() {
    static const helix::ui::KeycapDepth depth = [] {
        const char* requested = getenv("HELIX_KEY_DEPTH");
        if (auto forced = helix::ui::parse_keycap_depth_override(requested)) {
            spdlog::info("[KeyboardManager] Key depth forced to {} by HELIX_KEY_DEPTH", requested);
            return *forced;
        }
#if defined(ESP_PLATFORM)
        constexpr bool platform_has_shadows = false;
#else
        constexpr bool platform_has_shadows = true;
#endif
        const auto caps = helix::PlatformCapabilities::detect();
        const auto resolved = helix::ui::decide_keycap_depth(caps.tier, platform_has_shadows);
        spdlog::debug("[KeyboardManager] Key depth = {} ({} tier)",
                      resolved == helix::ui::KeycapDepth::SKIRT    ? "skirt"
                      : resolved == helix::ui::KeycapDepth::EMBOSS ? "emboss"
                                                                   : "flat",
                      helix::platform_tier_to_string(caps.tier));
        return resolved;
    }();
    return depth;
}
} // namespace

void KeyboardManager::apply_key_styles() {
    if (keyboard_ == nullptr) {
        return;
    }

    lv_color_t keyboard_bg = theme_manager_get_color("screen_bg");
    lv_color_t key_bg = theme_manager_get_color("elevated_bg");
    // Special (shift-lock, mode-toggle) keys derive from the regular key color
    // by lightening in dark mode / darkening in light mode so they read as
    // distinct without a dedicated theme token.
    lv_color_t key_special_bg = theme_manager_is_dark_mode() ? lv_color_lighten(key_bg, LV_OPA_20)
                                                             : lv_color_darken(key_bg, LV_OPA_20);
    // Auto-pick text color for contrast against each key background so key
    // glyphs stay legible across themes and light/dark modes.
    lv_color_t key_text = theme_manager_get_contrast_color(key_bg);
    lv_color_t key_special_text = theme_manager_get_contrast_color(key_special_bg);

    lv_obj_set_style_bg_color(keyboard_, keyboard_bg, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(keyboard_, LV_OPA_COVER, LV_PART_MAIN);

    lv_obj_set_style_bg_color(keyboard_, key_bg, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(keyboard_, LV_OPA_COVER, LV_PART_ITEMS);
    lv_obj_set_style_radius(keyboard_, 8, LV_PART_ITEMS);

    // Depth. Both treatments are written every time, so switching themes (or
    // re-applying after one) clears whichever one is not in use rather than
    // leaving a stale rim behind.
    const helix::ui::KeycapStyle cap =
        helix::ui::make_keycap_style(resolve_keycap_depth(), key_bg, theme_manager_is_dark_mode(),
                                     theme_manager_get_active_theme().properties.shadow_intensity);
    const bool has_skirt = cap.skirt_opa > LV_OPA_TRANSP;

    // Skirt: the key's side wall, not a shadow it throws — hence a blur width of
    // 1 (lv_draw_rect.c skips the shadow only at width 0, so 1 renders a hard
    // edge) in a colour derived from the key itself. The offset stays inside the
    // matrix's row gap, which is also what invalidate_button_area() pads the
    // repaint by.
    lv_obj_set_style_shadow_width(keyboard_, has_skirt ? 1 : 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_opa(keyboard_, cap.skirt_opa, LV_PART_ITEMS);
    lv_obj_set_style_shadow_offset_x(keyboard_, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_offset_y(keyboard_, cap.skirt_offset_y, LV_PART_ITEMS);
    lv_obj_set_style_shadow_spread(keyboard_, 0, LV_PART_ITEMS);
    lv_obj_set_style_shadow_color(keyboard_, cap.skirt_color, LV_PART_ITEMS);

    // The key's own edge: the whole treatment on EMBOSS, and on a dark theme the
    // part of the skirt treatment that the background cannot swallow.
    lv_obj_set_style_border_width(keyboard_, cap.edge_width, LV_PART_ITEMS);
    lv_obj_set_style_border_color(keyboard_, cap.edge_color, LV_PART_ITEMS);
    lv_obj_set_style_border_opa(keyboard_, cap.edge_width > 0 ? LV_OPA_COVER : LV_OPA_TRANSP,
                                LV_PART_ITEMS);
    lv_obj_set_style_border_side(keyboard_, cap.edge_side, LV_PART_ITEMS);

#if !defined(ESP_PLATFORM)
    // Press feedback. The key cannot actually travel: lv_buttonmatrix lays out
    // its own button rects and hands them to lv_draw_rect, so translate_y on
    // LV_PART_ITEMS moves nothing. It sinks instead — the rim collapses, the
    // edge flips to the opposite corner so the light moves, and the face shades.
    // ESP32 has no pressed-state styles at all (they are removed in init() for
    // the full-matrix invalidation they cause), so this whole block is skipped.
    lv_obj_set_style_bg_color(keyboard_, cap.pressed_bg, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_offset_y(keyboard_, 0, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_opa(keyboard_, LV_OPA_TRANSP, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_border_side(keyboard_, cap.edge_side_pressed,
                                 LV_PART_ITEMS | LV_STATE_PRESSED);
#endif

    lv_obj_set_style_bg_color(keyboard_, key_special_bg, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(keyboard_, key_special_text, LV_PART_ITEMS | LV_STATE_CHECKED);

    // Special keys carry their own face colour, so their edge has to derive from
    // that face. Derived from the regular key instead, it lands on roughly the
    // value of the special face itself and the key reads flat next to its
    // neighbours.
    const helix::ui::KeycapStyle special_cap =
        helix::ui::make_keycap_style(cap.depth, key_special_bg, theme_manager_is_dark_mode(),
                                     theme_manager_get_active_theme().properties.shadow_intensity);
    lv_obj_set_style_shadow_color(keyboard_, special_cap.skirt_color,
                                  LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(keyboard_, special_cap.edge_color,
                                  LV_PART_ITEMS | LV_STATE_CHECKED);
#if !defined(ESP_PLATFORM)
    lv_obj_set_style_bg_color(keyboard_, special_cap.pressed_bg,
                              LV_PART_ITEMS | LV_STATE_CHECKED | LV_STATE_PRESSED);
#endif

    lv_obj_set_style_text_font(keyboard_, &keyboard_font_, LV_PART_ITEMS);
    lv_obj_set_style_text_color(keyboard_, key_text, LV_PART_ITEMS);
    lv_obj_set_style_text_opa(keyboard_, LV_OPA_COVER, LV_PART_ITEMS);

    lv_obj_set_style_bg_opa(keyboard_, LV_OPA_TRANSP, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_border_opa(keyboard_, LV_OPA_TRANSP, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_shadow_opa(keyboard_, LV_OPA_TRANSP, LV_PART_ITEMS | LV_STATE_DISABLED);
    lv_obj_set_style_text_opa(keyboard_, LV_OPA_TRANSP, LV_PART_ITEMS | LV_STATE_DISABLED);
}

void KeyboardManager::init(lv_obj_t* parent) {
    if (keyboard_ != nullptr) {
        spdlog::warn("[KeyboardManager] Already initialized, skipping");
        return;
    }

    spdlog::debug("[KeyboardManager] Initializing global keyboard");

    if (!keyboard_font_initialized_) {
        const lv_font_t* base_font = theme_manager_get_font("font_heading");
        if (!base_font)
            base_font = &noto_sans_20;
        const lv_font_t* icon_font = theme_manager_get_font("icon_font_sm");
        if (!icon_font)
            icon_font = &mdi_icons_24;
        memcpy(&keyboard_font_, base_font, sizeof(lv_font_t));
        keyboard_font_.fallback = icon_font;
        keyboard_font_initialized_ = true;
        spdlog::debug("[KeyboardManager] Created font with MDI fallback");
    }

    keyboard_ = lv_keyboard_create(parent);

    // Named so `helix-screen ctl` can address it — `geom on_screen_keyboard` is how
    // you get real key coordinates for driving the synthetic pointer at a specific
    // key. Created in C++ rather than XML, so nothing else would name it.
    lv_obj_set_name_static(keyboard_, "on_screen_keyboard");

    // Remove LVGL's built-in keyboard handler — our custom handler manages all keys.
    // The default handler doesn't recognize our custom icon keys (ICON_BACKSPACE, etc.)
    // and inserts their UTF-8 bytes as text, causing corruption when cursor is mid-string.
    lv_obj_remove_event_cb(keyboard_, lv_keyboard_def_event_cb);

    lv_keyboard_set_mode(keyboard_, LV_KEYBOARD_MODE_TEXT_LOWER);
#if defined(ESP_PLATFORM)
    // Popovers double each key's invalidated height (the preview bubble extends
    // a full key-height above the pressed key) and add a per-press draw pass —
    // measurable input-latency cost on the software-rendered 32Hz pipeline.
    lv_keyboard_set_popovers(keyboard_, false);
#else
    lv_keyboard_set_popovers(keyboard_, true);
#endif

#if defined(ESP_PLATFORM)
    // lv_theme_default installs an animated style transition on pressed states.
    // Style-transition ticks can't be localized to one button, so every frame
    // of that animation invalidates the ENTIRE keyboard widget — per tap, on
    // press AND release. On embedded software renderers a full-matrix repaint
    // is 100ms-2s, so the transition turns each keypress into a multi-second
    // stall that also starves the polled touch indev (type-ahead drops).
    // Pressed feedback stays (instant color swap) — only the fade goes.
    //
    // The override must be a VALID descriptor with an empty prop list — a
    // local style entry wins over the theme's, and zero props means zero
    // transition anims. Passing nullptr instead is a crash: update_obj_state
    // dereferences the descriptor without a NULL check (LoadProhibited on the
    // first key press, on-device).
    static const lv_style_prop_t kNoTransitionProps[] = {LV_STYLE_PROP_INV};
    static lv_style_transition_dsc_t s_no_transition;
    lv_style_transition_dsc_init(&s_no_transition, kNoTransitionProps, lv_anim_path_linear, 0, 0,
                                 nullptr);
    lv_obj_set_style_transition(keyboard_, &s_no_transition, LV_PART_MAIN);
    lv_obj_set_style_transition(keyboard_, &s_no_transition, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_transition(keyboard_, &s_no_transition, LV_PART_ITEMS);
    lv_obj_set_style_transition(keyboard_, &s_no_transition, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_transition(keyboard_, &s_no_transition, LV_PART_ITEMS | LV_STATE_CHECKED);

    // Even with transitions gone, LVGL's state compare is STRUCTURAL: any
    // style entry whose selector includes PRESSED makes lv_obj_add_state()
    // invalidate the ENTIRE widget on every press AND release — measured
    // ~400ms per full-matrix repaint on the S3, i.e. ~0.8s per tap, which
    // still drops type-ahead. lv_theme_default attaches exactly these
    // state-selector styles to lv_keyboard (lv_theme_default.c, keyboard
    // branch); removing them makes press/release a style no-op, so a tap
    // costs one small per-button invalidation instead of two full-matrix
    // passes. Tradeoff: keys don't flash on press — on this renderer the
    // instant character insert IS the feedback. Desktop keeps the flash.
    lv_obj_remove_style(keyboard_, nullptr, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_remove_style(keyboard_, nullptr, LV_PART_MAIN | LV_STATE_FOCUS_KEY);
    lv_obj_remove_style(keyboard_, nullptr, LV_PART_MAIN | LV_STATE_EDITED);
    lv_obj_remove_style(keyboard_, nullptr, LV_PART_ITEMS | LV_STATE_FOCUS_KEY);
    lv_obj_remove_style(keyboard_, nullptr, LV_PART_ITEMS | LV_STATE_EDITED);
#endif

    lv_keyboard_set_map(keyboard_, LV_KEYBOARD_MODE_NUMBER, kb_map_num_improved,
                        kb_ctrl_num_improved);

    spdlog::debug("[KeyboardManager] Using keyboard with long-press alternatives");
    mode_ = MODE_ALPHA_LC;
    apply_keyboard_mode();

    apply_key_styles();

    // The keyboard is created once at startup and never rebuilt, so without this
    // its keys keep the palette that was active when the app started. The bg
    // colour swap in theme_manager_apply_theme() reaches the key background but
    // not the derived skirt or press colours. theme_changed is a file-static
    // theme global, reseeded in place and never freed mid-process.
    theme_observer_ = helix::ui::observe<int>(
        theme_manager_get_changed_subject(), this,
        [](KeyboardManager* self, int) { self->apply_key_styles(); }, subject_never_freed());

    lv_obj_align(keyboard_, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_hidden(keyboard_, true);

    lv_obj_add_event_cb(keyboard_, keyboard_event_cb, LV_EVENT_READY, nullptr);
    lv_obj_add_event_cb(keyboard_, keyboard_event_cb, LV_EVENT_CANCEL, nullptr);
    lv_obj_add_event_cb(keyboard_, keyboard_event_cb, LV_EVENT_VALUE_CHANGED, nullptr);

    lv_obj_add_event_cb(keyboard_, longpress_event_handler, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(keyboard_, longpress_event_handler, LV_EVENT_LONG_PRESSED, nullptr);
    lv_obj_add_event_cb(keyboard_, longpress_event_handler, LV_EVENT_RELEASED, nullptr);

    lv_obj_add_event_cb(keyboard_, keyboard_draw_alternative_chars, LV_EVENT_DRAW_POST_END,
                        nullptr);

    initialized_ = true;
    spdlog::debug("[KeyboardManager] Initialization complete");
}

void KeyboardManager::register_textarea(lv_obj_t* textarea) {
    if (keyboard_ == nullptr) {
        spdlog::error("[KeyboardManager] Not initialized - call init() first");
        return;
    }

    if (textarea == nullptr) {
        spdlog::error("[KeyboardManager] Cannot register NULL textarea");
        return;
    }

    spdlog::debug("[KeyboardManager] Registering textarea: {}", (void*)textarea);

    lv_obj_add_event_cb(textarea, textarea_focus_event_cb, LV_EVENT_FOCUSED, nullptr);
    lv_obj_add_event_cb(textarea, textarea_focus_event_cb, LV_EVENT_DEFOCUSED, nullptr);
    lv_obj_add_event_cb(textarea, textarea_focus_event_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(textarea, textarea_delete_event_cb, LV_EVENT_DELETE, nullptr);
    // Holding a field offers Cut / Copy / Paste.
    lv_obj_add_event_cb(textarea, helix::ui::text_edit_long_press_cb, LV_EVENT_LONG_PRESSED,
                        nullptr);

    lv_group_t* default_group = lv_group_get_default();
    if (default_group) {
        lv_group_add_obj(default_group, textarea);
        spdlog::debug("[KeyboardManager] Added textarea to input group for physical keyboard");
    }
}

void KeyboardManager::set_reveal_target(lv_obj_t* textarea, lv_obj_t* target) {
    if (textarea == nullptr) {
        return;
    }
    if (target == nullptr) {
        reveal_targets_.erase(textarea);
        return;
    }
    reveal_targets_[textarea] = target;
}

void KeyboardManager::set_scroll_container(lv_obj_t* textarea, lv_obj_t* container) {
    if (textarea == nullptr) {
        return;
    }
    if (container == nullptr) {
        scroll_containers_.erase(textarea);
        return;
    }
    scroll_containers_[textarea] = container;
}

void KeyboardManager::restore_container_padding() {
    if (lv_obj_t* padded = padded_container_.get()) {
        lv_obj_set_style_pad_bottom(padded, padded_container_pad_, LV_PART_MAIN);
        // The room the keyboard's padding made is gone: a container scrolled into it
        // would keep its top cut off.
        lv_obj_update_layout(padded);
        lv_obj_readjust_scroll(padded, LV_ANIM_OFF);
    }
    padded_container_ = nullptr;
}

void KeyboardManager::unregister_textarea(lv_obj_t* textarea) {
    if (textarea == nullptr) {
        return;
    }

    spdlog::debug("[KeyboardManager] Unregistering textarea: {}", (void*)textarea);

    // The focus and tap hooks are what raise and lower the keyboard. The delete hook is left
    // in place: it is the manager's own bookkeeping, not part of the offer to type.
    lv_obj_remove_event_cb(textarea, textarea_focus_event_cb);
    lv_obj_remove_event_cb(textarea, helix::ui::text_edit_long_press_cb);

    // Out of the input group too, or a physical keyboard still routes here.
    lv_group_remove_obj(textarea);

    // Already showing for this field: take it away rather than leave it stranded over
    // whatever replaces it.
    if (context_textarea_ == textarea) {
        hide();
        context_textarea_ = nullptr;
    }
}

void KeyboardManager::register_textarea_ex(lv_obj_t* textarea, bool is_password) {
    // Assert the masking rather than merely recording it. is_password_context()
    // reads the widget's live state, so a caller declaring a password field this
    // way is guaranteed to get log redaction; a flag that were only logged would
    // make the whole overload look protective while doing nothing at all.
    if (is_password && textarea != nullptr) {
        lv_textarea_set_password_mode(textarea, true);
        helix::ui::mark_secret_field(textarea);
    }

    register_textarea(textarea);
}

void KeyboardManager::show(lv_obj_t* textarea) {
    if (keyboard_ == nullptr) {
        spdlog::error("[KeyboardManager] Not initialized - call init() first");
        return;
    }

    if (lv_obj_get_parent(keyboard_) == nullptr) {
        spdlog::debug("[KeyboardManager] Skipping show - keyboard is being cleaned up");
        return;
    }

#ifdef __ANDROID__
    if (DisplaySettingsManager::instance().get_use_system_keyboard()) {
        spdlog::info("[KeyboardManager] Using system keyboard for textarea: {}", (void*)textarea);
        context_textarea_ = textarea;
        // Link the textarea so SDL_TEXTINPUT events routed through LVGL's
        // SDL keyboard indev are delivered to the correct widget.
        if (textarea) {
            lv_keyboard_set_textarea(keyboard_, textarea);
        }
        SDL_StartTextInput();
        return;
    }
#endif

    // The hardware keyboard types into the focused textarea through the input
    // group; the on-screen keyboard would only cover it. Checked after the
    // Android system keyboard, which wins when both are on.
    if (DisplaySettingsManager::instance().soft_keyboard_suppressed()) {
        // A keyboard raised before suppression turned on must not stay up, linked
        // to the field it was raised for.
        if (is_visible()) {
            hide();
        }
        spdlog::debug("[KeyboardManager] Hardware keyboard attached - on-screen keyboard "
                      "suppressed for textarea: {}",
                      (void*)textarea);
        context_textarea_ = textarea;
        return;
    }

    lv_obj_t* screen = lv_screen_active();
    if (screen == nullptr) {
        spdlog::debug("[KeyboardManager] Skipping show - no active screen");
        return;
    }

    spdlog::info("[KeyboardManager] Showing keyboard for textarea: {}", (void*)textarea);

    context_textarea_ = textarea;

    lv_anim_delete(keyboard_, nullptr);
    // The layout below is measured where the keyboard comes to rest. Left part-way through a
    // slide, as a second show() in one event finds it, it would read as covering nothing.
    lv_obj_set_style_translate_y(keyboard_, 0, LV_PART_MAIN);

    KeyboardHint hint = ui_text_input_get_keyboard_hint(textarea);

    if (hint == KeyboardHint::NUMERIC) {
        mode_ = MODE_NUMBERS_SYMBOLS;
        spdlog::debug("[KeyboardManager] Using NUMERIC keyboard hint");
    } else {
        mode_ = MODE_ALPHA_LC;
    }
    apply_keyboard_mode();

    lv_keyboard_set_textarea(keyboard_, textarea);
    lv_obj_set_hidden(keyboard_, false);
    // Published before the layout pass below, so a view that changes shape for
    // the keyboard has done so by the time the page lift is measured.
    DisplaySettingsManager::instance().set_soft_keyboard_visible(true);
    lv_obj_move_to_index(keyboard_, -1);
    lv_obj_update_layout(screen);
    {
        // The keyboard covers the bottom of the navbar, where the E-stop sits:
        // move it up the navbar column to clear the keyboard's final top edge.
        lv_area_t kb_area;
        lv_obj_get_coords(keyboard_, &kb_area);
        NavigationManager::instance().set_navbar_estop_keyboard_top(kb_area.y1);
    }

    if (keyboard_animations_enabled()) {
        int32_t keyboard_height = lv_obj_get_height(keyboard_);
        lv_obj_set_style_translate_y(keyboard_, keyboard_height, LV_PART_MAIN);

        lv_anim_t slide_anim;
        lv_anim_init(&slide_anim);
        lv_anim_set_var(&slide_anim, keyboard_);
        lv_anim_set_values(&slide_anim, keyboard_height, 0);
        lv_anim_set_duration(&slide_anim, kKeyboardSlideDurationMs);
        lv_anim_set_path_cb(&slide_anim, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&slide_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_translate_y(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        lv_anim_start(&slide_anim);
    } else {
        lv_obj_set_style_translate_y(keyboard_, 0, LV_PART_MAIN);
    }

    if (!textarea) {
        return;
    }

    lv_area_t kb_coords, ta_coords;
    lv_obj_get_coords(keyboard_, &kb_coords);
    lv_obj_get_coords(textarea, &ta_coords);

    // Measured where the page is headed: focus moving between fields runs hide()
    // then show() in one event, so the page may be sliding back down from the
    // previous field's lift.
    const int32_t padding = 20;
    const int32_t desired_bottom = kb_coords.y1 - padding;

    // A field in a registered scroll container is brought above the keyboard by scrolling
    // that container, which leaves the page (and the header above the container) where it is.
    restore_container_padding();
    if (auto held = scroll_containers_.find(textarea);
        held != scroll_containers_.end() && held->second.get() != nullptr) {
        lv_obj_t* container = held->second.get();
        lv_area_t box;
        lv_obj_get_coords(container, &box);
        const int32_t covered = box.y2 - kb_coords.y1;
        if (covered > 0) {
            padded_container_ = container;
            padded_container_pad_ = lv_obj_get_style_pad_bottom(container, LV_PART_MAIN);
            lv_obj_set_style_pad_bottom(container, padded_container_pad_ + covered, LV_PART_MAIN);
            lv_obj_update_layout(container);
            lv_obj_get_coords(textarea, &ta_coords);
            // Up past the keyboard's top margin, but never past the container's top edge.
            const int32_t up = std::min(ta_coords.y2 - desired_bottom, ta_coords.y1 - box.y1);
            if (up > 0) {
                lv_obj_scroll_by(container, 0, -up, LV_ANIM_OFF);
                lv_obj_update_layout(container);
                lv_obj_get_coords(textarea, &ta_coords);
            }
        }
    }

    const int32_t ta_slide = pending_page_slide(screen, textarea);
    const int32_t ta_bottom = ta_coords.y2 + ta_slide;
    int32_t shift_up = ta_bottom - desired_bottom;

    auto reveal = reveal_targets_.find(textarea);
    if (reveal != reveal_targets_.end() && reveal->second && !lv_obj_is_hidden(reveal->second)) {
        lv_area_t target_coords;
        lv_obj_get_coords(reveal->second, &target_coords);
        const int32_t target_bottom = target_coords.y2 + pending_page_slide(screen, reveal->second);
        // The field being typed in stays on screen even when that leaves the target covered.
        const int32_t max_shift = ta_coords.y1 + ta_slide - padding;
        shift_up = std::max(shift_up, std::min(target_bottom - desired_bottom, max_shift));
    }

    if (shift_up > 0) {
        spdlog::debug("[KeyboardManager] Shifting screen UP by {} px", shift_up);
        slide_page(screen, keyboard_, lv_anim_path_ease_out,
                   [shift_up](lv_obj_t* child) { return settled_y(child) - shift_up; });
    }
}

void KeyboardManager::hide() {
    if (keyboard_ == nullptr) {
        spdlog::error("[KeyboardManager] Not initialized - call init() first");
        return;
    }

    if (lv_obj_get_parent(keyboard_) == nullptr) {
        spdlog::debug("[KeyboardManager] Skipping hide - keyboard is being cleaned up");
        return;
    }

    lv_obj_t* screen = lv_screen_active();
    if (screen == nullptr) {
        spdlog::debug("[KeyboardManager] Skipping hide - no active screen");
        return;
    }

    spdlog::debug("[KeyboardManager] Hiding keyboard");
    restore_container_padding();

#ifdef __ANDROID__
    if (DisplaySettingsManager::instance().get_use_system_keyboard()) {
        SDL_StopTextInput();
    }
#endif

    // A suppressed show never raised the keyboard or moved the screen.
    if (DisplaySettingsManager::instance().soft_keyboard_suppressed() && !is_visible()) {
        lv_keyboard_set_textarea(keyboard_, nullptr);
        return;
    }

    lv_anim_delete(keyboard_, nullptr);
    DisplaySettingsManager::instance().set_soft_keyboard_visible(false);

    longpress_reset();
    longpress_state_ = LP_IDLE;

    lv_keyboard_set_textarea(keyboard_, nullptr);
    helix::ui::KeyNavigator::instance().keyboard_closing(keyboard_, context_textarea_);
    NavigationManager::instance().set_navbar_estop_keyboard_top(-1);

    if (keyboard_animations_enabled()) {
        int32_t keyboard_height = lv_obj_get_height(keyboard_);

        lv_anim_t slide_anim;
        lv_anim_init(&slide_anim);
        lv_anim_set_var(&slide_anim, keyboard_);
        lv_anim_set_values(&slide_anim, 0, keyboard_height);
        lv_anim_set_duration(&slide_anim, kKeyboardExitDurationMs);
        lv_anim_set_path_cb(&slide_anim, lv_anim_path_ease_in);
        lv_anim_set_exec_cb(&slide_anim, [](void* obj, int32_t value) {
            lv_obj_set_style_translate_y(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
        });
        lv_anim_set_completed_cb(&slide_anim, [](lv_anim_t* anim) {
            lv_obj_t* kb = static_cast<lv_obj_t*>(anim->var);
            lv_obj_set_hidden(kb, true);
            lv_obj_set_style_translate_y(kb, 0, LV_PART_MAIN);
            helix::ui::KeyNavigator::instance().scope_changed();
        });
        lv_anim_start(&slide_anim);
    } else {
        lv_obj_set_hidden(keyboard_, true);
        helix::ui::KeyNavigator::instance().scope_changed();
    }

    spdlog::debug("[KeyboardManager] Restoring screen children to y=0");
    slide_page(screen, keyboard_, lv_anim_path_ease_in, [](lv_obj_t*) { return 0; });
}

bool KeyboardManager::is_visible() const {
    if (keyboard_ == nullptr) {
        return false;
    }
    return !lv_obj_is_hidden(keyboard_);
}

bool KeyboardManager::is_password_context() const {
    if (context_textarea_ == nullptr) {
        return false;
    }
    return lv_textarea_get_password_mode(context_textarea_);
}

char KeyboardManager::log_char(char c) const {
    return is_password_context() ? '*' : c;
}

lv_obj_t* KeyboardManager::get_instance() const {
    return keyboard_;
}

void KeyboardManager::set_mode(lv_keyboard_mode_t mode) {
    if (keyboard_ == nullptr) {
        spdlog::error("[KeyboardManager] Not initialized - call init() first");
        return;
    }

    spdlog::debug("[KeyboardManager] Setting mode: {}", (int)mode);
    lv_keyboard_set_mode(keyboard_, mode);
}

void KeyboardManager::reset() {
    spdlog::debug("[KeyboardManager] Resetting state for soft restart");

    // Its field is about to go with the tree.
    helix::ui::text_edit_menu_reset();

    // Delete keyboard widget (child of m_screen, survives app_layout teardown).
    // reset() runs from tear_down_printer_state(), whose callers may be inside an
    // input event or a queued callback, where several synchronous deletes are the
    // #776/[L081] event-list corruption pattern. Cancel anims first, then defer the
    // delete. safe_delete_deferred() nulls keyboard_ synchronously so init() can
    // rebuild immediately, and reparents + async-deletes it later.
    if (keyboard_) {
        lv_anim_delete(keyboard_, nullptr); // Cancel pending slide animations
        helix::ui::safe_delete_deferred(keyboard_);
    }
    keyboard_ = nullptr;

    // Drop the theme observer with the widget it restyles: its handler
    // dereferences keyboard_, and init() installs a fresh one on rebuild.
    theme_observer_.reset();

    context_textarea_ = nullptr; // Child of app_layout — deleted by lv_obj_delete(m_app_layout)
    reveal_targets_.clear();

    // Long-press overlay (also child of m_screen) — deferred delete for the same
    // reason (#776); safe_delete_deferred() nulls overlay_ and no-ops if already null.
    helix::ui::safe_delete_deferred(overlay_);

    longpress_state_ = LP_IDLE;
    pressed_btn_id_ = 0;
    pressed_char_ = 0;
    alternatives_ = nullptr;
    mode_ = MODE_ALPHA_LC;
    shift_just_pressed_ = false;
    one_shot_shift_ = false;
    caps_lock_ = false;
    initialized_ = false;
}

void KeyboardManager::set_position(lv_align_t align, int32_t x_ofs, int32_t y_ofs) {
    if (keyboard_ == nullptr) {
        spdlog::error("[KeyboardManager] Not initialized - call init() first");
        return;
    }

    spdlog::debug("[KeyboardManager] Setting position: align={}, x={}, y={}", (int)align, x_ofs,
                  y_ofs);
    lv_obj_align(keyboard_, align, x_ofs, y_ofs);
}
