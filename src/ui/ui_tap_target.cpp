// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_tap_target.h"

#include "lvgl/src/misc/lv_event_private.h" // frozen: no public getter for a callback's filter

#include <algorithm>
#include <iterator>

namespace helix::ui {
namespace {

/// Event codes that make an object react to a tap.
bool is_tap_event(uint32_t filter, TapReaction reaction) {
    const auto code = static_cast<lv_event_code_t>(filter & ~LV_EVENT_PREPROCESS);
    switch (code) {
    case LV_EVENT_ALL:
    case LV_EVENT_PRESSED:
    case LV_EVENT_RELEASED:
        return reaction == TapReaction::Any;
    case LV_EVENT_CLICKED:
    case LV_EVENT_SHORT_CLICKED:
    case LV_EVENT_SINGLE_CLICKED:
    case LV_EVENT_LONG_PRESSED:
        return true;
    default:
        return false;
    }
}

} // namespace

bool is_input_widget(const lv_obj_t* obj) {
    static const lv_obj_class_t* const kInputClasses[] = {
        &lv_button_class, &lv_checkbox_class, &lv_switch_class,   &lv_slider_class,
        &lv_arc_class,    &lv_textarea_class, &lv_dropdown_class, &lv_buttonmatrix_class,
#if LV_USE_ROLLER
        &lv_roller_class,
#endif
    };
    return std::any_of(std::begin(kInputClasses), std::end(kInputClasses),
                       [obj](const lv_obj_class_t* c) { return lv_obj_has_class(obj, c); });
}

bool handles_tap(lv_obj_t* obj, TapReaction reaction) {
    if (is_input_widget(obj) || lv_obj_is_checkable(obj)) {
        return true;
    }
    const uint32_t n = lv_obj_get_event_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        const lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc != nullptr && is_tap_event(dsc->filter, reaction)) {
            return true;
        }
    }
    return false;
}

} // namespace helix::ui
