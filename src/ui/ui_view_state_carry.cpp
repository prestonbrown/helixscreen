// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_view_state_carry.h"

#include "ui_key_nav.h"

#include <cstring>
#include <unordered_map>

namespace helix::ui {

namespace {

/// Every named widget under @p root, root included. A name held by more than
/// one widget maps to nullptr.
using NameIndex = std::unordered_map<std::string, lv_obj_t*>;

void index_names(lv_obj_t* obj, NameIndex& index) {
    if (const char* name = lv_obj_get_name(obj); name != nullptr && name[0] != '\0') {
        auto [it, inserted] = index.emplace(name, obj);
        if (!inserted) {
            it->second = nullptr;
        }
    }
    const uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; ++i) {
        index_names(lv_obj_get_child(obj, i), index);
    }
}

NameIndex unique_names(lv_obj_t* root) {
    NameIndex index;
    if (root != nullptr) {
        index_names(root, index);
    }
    return index;
}

lv_obj_t* find(const NameIndex& index, const std::string& name) {
    const auto it = index.find(name);
    return it == index.end() ? nullptr : it->second;
}

bool is_textarea(const lv_obj_t* obj) {
    return lv_obj_check_type(obj, &lv_textarea_class);
}

/// Ends an event's dispatch before the field's own handlers and its parents see it.
void swallow_event(lv_event_t* e) {
    lv_event_stop_processing(e);
}

} // namespace

ViewStateCarry ViewStateCarry::capture(lv_obj_t* root) {
    ViewStateCarry carry;
    const NameIndex index = unique_names(root);
    for (const auto& [name, obj] : index) {
        if (obj == nullptr) {
            continue;
        }
        const int32_t x = lv_obj_get_scroll_x(obj);
        const int32_t y = lv_obj_get_scroll_y(obj);
        if (x != 0 || y != 0) {
            carry.scrolls_.push_back({name, x, y});
        }
        if (is_textarea(obj)) {
            carry.texts_.push_back({name, lv_textarea_get_text(obj)});
        }
    }
    if (lv_obj_t* focused = KeyNavigator::instance().remembered_focus(root)) {
        const char* name = lv_obj_get_name(focused);
        if (name != nullptr && find(index, name) == focused) {
            carry.focus_ = name;
        }
    }
    return carry;
}

void ViewStateCarry::restore(lv_obj_t* root) const {
    if (root == nullptr) {
        return;
    }
    const NameIndex index = unique_names(root);
    for (const Text& t : texts_) {
        lv_obj_t* field = find(index, t.name);
        if (field != nullptr && is_textarea(field) &&
            std::strcmp(lv_textarea_get_text(field), t.text.c_str()) != 0) {
            // The text was already acted on (a search ran on it): putting it back
            // is no new edit, so its VALUE_CHANGED reaches no handler.
            // DECLARATIVE_OK: a one-shot preprocess filter around a restore
            lv_obj_add_event_cb(
                field, swallow_event,
                static_cast<lv_event_code_t>(LV_EVENT_VALUE_CHANGED | LV_EVENT_PREPROCESS),
                nullptr);
            // DECLARATIVE_OK: puts back text the user typed into the field this tree replaced
            lv_textarea_set_text(field, t.text.c_str());
            lv_obj_remove_event_cb(field, swallow_event);
        }
    }
    if (!scrolls_.empty()) {
        // The scroll range exists only once the new tree is laid out.
        lv_obj_update_layout(root);
        for (const Scroll& s : scrolls_) {
            if (lv_obj_t* obj = find(index, s.name)) {
                lv_obj_scroll_to(obj, s.x, s.y, LV_ANIM_OFF);
            }
        }
    }
    if (!focus_.empty()) {
        if (lv_obj_t* target = find(index, focus_)) {
            KeyNavigator::instance().remember_focus(root, target);
        }
    }
}

} // namespace helix::ui
