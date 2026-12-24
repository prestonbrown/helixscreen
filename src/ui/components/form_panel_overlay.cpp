// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "form_panel_overlay.h"

#include "ui_modal.h"
#include "ui_nav.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

void FormPanelOverlay::before_show() {
    leaving_ = false;
    saving_ = false;
    ++open_generation_;
    discard_dialog_ = nullptr;
}

void FormPanelOverlay::on_deactivating(DeactivateReason reason) {
    // Behind the screensaver the question stays; any other way off the screen ends it.
    if (reason != DeactivateReason::Suspended && discard_dialog_) {
        Modal::hide(discard_dialog_.get());
        discard_dialog_ = nullptr;
    }
}

bool FormPanelOverlay::hold_user_back() {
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
        [this] {
            discard_dialog_ = nullptr;
            leave();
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
    helix::nav::go_back();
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
