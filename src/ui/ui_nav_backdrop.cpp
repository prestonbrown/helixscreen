// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_backdrop.h"

#include "ui_effects.h"
#include "ui_utils.h"

#include "backdrop_blur.h"
#include "theme_manager.h"

namespace helix::ui {

std::string active_palette_key() {
    const helix::ThemeData& theme = theme_manager_get_active_theme();
    const helix::ModePalette& palette = theme_manager_is_dark_mode() ? theme.dark : theme.light;
    std::string key;
    for (size_t i = 0; i < helix::ModePalette::color_names().size(); i++)
        key += palette.at(i);
    return key;
}

void OverlayBackdrop::adopt(lv_obj_t* screen, lv_event_cb_t click_cb) {
    // Translucent over the live screen: the navbar beside an overlay keeps
    // tracking what it shows, and no frame is held for it.
    primary_ = create_dim_layer(screen, 40);
    if (!primary_)
        return;

    bring_to_front(primary_);
    // PRESSED latches keyboard visibility before LVGL's click-focus
    // hides it; CLICKED consumes the tap for the keyboard dismiss.
    // DECLARATIVE_OK: the dim layer is created in C++, it has no XML layer.
    lv_obj_add_event_cb(primary_, click_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(primary_, click_cb, LV_EVENT_CLICKED, nullptr);
}

bool OverlayBackdrop::holds(const lv_obj_t* obj) const {
    if (obj == nullptr) {
        return false;
    }
    if (primary_.get() == obj) {
        return true;
    }
    for (const auto& [overlay, backdrop] : nested_) {
        if (backdrop.get() == obj) {
            return true;
        }
    }
    return false;
}

void OverlayBackdrop::release_primary() {
    if (primary_) {
        safe_delete_deferred(primary_);
        primary_ = nullptr;
    }
}

void OverlayBackdrop::delete_primary_now() {
    if (primary_) {
        lv_obj_delete(primary_);
        primary_ = nullptr;
    }
}

void OverlayBackdrop::retire(lv_obj_t* overlay) {
    auto it = nested_.find(overlay);
    if (it != nested_.end()) {
        safe_delete_deferred(it->second);
        nested_.erase(it);
    }
}

void OverlayBackdrop::retire_all() {
    for (auto& [_, backdrop] : nested_) {
        safe_delete_deferred(backdrop);
    }
    nested_.clear();
}

void OverlayBackdrop::scrub(lv_obj_t* overlay) {
    nested_.erase(overlay);
}

void OverlayBackdrop::rekey(lv_obj_t* old_overlay, lv_obj_t* new_overlay) {
    auto it = nested_.find(old_overlay);
    if (it != nested_.end()) {
        lv_obj_t* backdrop = it->second;
        nested_.erase(it);
        nested_[new_overlay] = backdrop;
    }
}

bool OverlayBackdrop::take_keyboard_dismiss() {
    if (!press_keyboard_visible_) {
        return false;
    }
    press_keyboard_visible_ = false;
    return true;
}

void OverlayBackdrop::reset() {
    nested_.clear();
    delete_primary_now();
}

} // namespace helix::ui
