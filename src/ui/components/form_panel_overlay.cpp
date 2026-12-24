// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "form_panel_overlay.h"

#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

void FormPanelOverlay::before_show() {
    leaving_ = false;
    saving_ = false;
    ++open_generation_;
    discard_dialog_ = nullptr;
    keep_header_above_keyboard();
}

void FormPanelOverlay::keep_header_above_keyboard() {
    lv_obj_t* content = get_root() ? lv_obj_find_by_name(get_root(), "overlay_content") : nullptr;
    if (!content) {
        return;
    }
    // Typing scrolls the form, never the page: the header with Save stays on screen.
    const std::function<void(lv_obj_t*)> visit = [&](lv_obj_t* node) {
        if (lv_obj_check_type(node, &lv_textarea_class)) {
            KeyboardManager::instance().set_scroll_container(node, content);
        }
        for (uint32_t i = 0; i < lv_obj_get_child_count(node); ++i) {
            visit(lv_obj_get_child(node, static_cast<int32_t>(i)));
        }
    };
    visit(content);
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
