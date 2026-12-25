// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "form_panel_overlay.h"

#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_utils.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <vector>

namespace helix::ui {

namespace {

/// The text fields under @p node, in the order they are laid out.
void collect_fields(lv_obj_t* node, std::vector<lv_obj_t*>& out) {
    if (lv_obj_check_type(node, &lv_textarea_class)) {
        out.push_back(node);
        return;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(node); ++i) {
        collect_fields(lv_obj_get_child(node, static_cast<int32_t>(i)), out);
    }
}

/// Enter on a one-line field. A field left without a successor closes the keyboard,
/// which the keyboard does by itself when no other field took it over.
void enter_pressed_cb(lv_event_t* e) {
    std::vector<lv_obj_t*> fields;
    collect_fields(static_cast<lv_obj_t*>(lv_event_get_user_data(e)), fields);
    auto it = std::find(fields.begin(), fields.end(), lv_event_get_target_obj(e));
    it = std::find_if(it == fields.end() ? it : it + 1, fields.end(), [](lv_obj_t* f) {
        return is_shown(f) && !lv_obj_has_state(f, LV_STATE_DISABLED);
    });
    if (it != fields.end()) {
        lv_group_focus_obj(*it);
        KeyboardManager::instance().show(*it);
    }
}

} // namespace

void wire_form_fields(lv_obj_t* content, lv_obj_t* reveal) {
    if (!content) {
        return;
    }
    std::vector<lv_obj_t*> fields;
    collect_fields(content, fields);
    for (lv_obj_t* field : fields) {
        if (reveal) {
            KeyboardManager::instance().set_reveal_target(field, reveal);
        } else {
            KeyboardManager::instance().set_scroll_container(field, content);
        }
        lv_obj_remove_event_cb(field, enter_pressed_cb);
        // DECLARATIVE_OK: one rule for every field of every form, which knows its form.
        lv_obj_add_event_cb(field, enter_pressed_cb, LV_EVENT_READY, content);
    }
}

void FormPanelOverlay::before_show() {
    leaving_ = false;
    saving_ = false;
    ++open_generation_;
    discard_dialog_ = nullptr;
    wire_form_fields(get_root() ? lv_obj_find_by_name(get_root(), "overlay_content") : nullptr);
}

void FormPanelOverlay::on_deactivating(DeactivateReason reason) {
    // Behind the screensaver the question stays; any other way off the screen ends it.
    if (reason != DeactivateReason::Suspended && discard_dialog_) {
        Modal::hide(discard_dialog_.get());
        discard_dialog_ = nullptr;
    }
}

bool FormPanelOverlay::hold_user_back() {
    return ask_to_discard([this] { leave(); });
}

bool FormPanelOverlay::hold_user_navigation(int panel_id) {
    return ask_to_discard([this, panel_id] {
        leaving_ = true;
        // A declined switch leaves the form open and asking.
        if (!helix::nav::request_panel(static_cast<PanelId>(panel_id))) {
            leaving_ = false;
        }
    });
}

bool FormPanelOverlay::ask_to_discard(std::function<void()> discard) {
    if (leaving_ || !form_dirty()) {
        return false;
    }
    if (discard_dialog_) {
        return true; // the question is already up
    }
    ConfirmOptions options;
    options.owner_token = lifetime_.token();
    options.on_dismiss = [this] { discard_dialog_ = nullptr; };
    options.on_cancel = [this] { discard_dialog_ = nullptr; };
    discard_dialog_ = modal_confirm(
        lv_tr("Discard Changes?"), lv_tr("You have unsaved changes. Discard them?"),
        ModalSeverity::Warning, lv_tr("Discard"),
        [this, discard = std::move(discard)] {
            discard_dialog_ = nullptr;
            discard();
        },
        options);
    if (!discard_dialog_) {
        spdlog::error("[{}] Could not show the discard question", get_name());
        return false;
    }
    return true;
}

void FormPanelOverlay::leave() {
    leaving_ = true;
    close();
}

bool FormPanelOverlay::begin_save() {
    if (saving_) {
        return false;
    }
    saving_ = true;
    return true;
}

void FormPanelOverlay::end_save() {
    saving_ = false;
}

} // namespace helix::ui
