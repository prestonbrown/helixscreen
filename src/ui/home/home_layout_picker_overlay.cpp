// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "home_layout_picker_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_nav.h"

#include "helix_features.h"

#if HELIX_HAS_LAYOUT_TEMPLATES

#include <spdlog/spdlog.h>

namespace helix::ui {

void HomeLayoutPickerOverlay::register_callbacks() {
    register_xml_callbacks({{"on_home_layout_chosen", [](lv_event_t* e) {
                                 auto* self = from_event<HomeLayoutPickerOverlay>(e);
                                 if (const auto choice = event_user_int(e); self && choice) {
                                     self->choose(*choice);
                                 }
                             }}});
}

bool HomeLayoutPickerOverlay::prepare(Handlers handlers) {
    if (is_visible()) {
        return false;
    }
    handlers_ = std::move(handlers);
    return true;
}

void HomeLayoutPickerOverlay::before_show() {
    lv_obj_t* root = get_root();
    if (handlers_.build_maps) {
        handlers_.build_maps(root);
    }
    if (lv_obj_t* cards = lv_obj_find_by_name(root, "layout_cards")) {
        // The cards have their width only once the panel is laid out, and they
        // change it with the screen's orientation.
        lv_obj_add_event_cb(cards, size_maps_cb, LV_EVENT_SIZE_CHANGED, this);
    }
    if (handlers_.size_maps) {
        handlers_.size_maps(root);
    }
}

void HomeLayoutPickerOverlay::size_maps_cb(lv_event_t* e) {
    auto* self = static_cast<HomeLayoutPickerOverlay*>(lv_event_get_user_data(e));
    if (self && self->handlers_.size_maps) {
        self->handlers_.size_maps(self->get_root());
    }
}

void HomeLayoutPickerOverlay::choose(int choice) {
    if (!handlers_.on_chosen) {
        return; // answered already: a second tap while the panel slides out
    }
    // Taken first, so a second tap answers nothing. The answer runs after the pop, with
    // the home screen active again: what it starts is not undone by Home's on_activate().
    auto answer = std::move(handlers_.on_chosen);
    handlers_ = {};
    helix::nav::go_back_then("HomeLayoutPickerOverlay::answer",
                             [answer = std::move(answer), choice]() { answer(choice); });
}

void HomeLayoutPickerOverlay::on_dismissed() {
    // Back, or any close that answered nothing, leaves the layout as it was.
    handlers_ = {};
}

} // namespace helix::ui

#endif // HELIX_HAS_LAYOUT_TEMPLATES
