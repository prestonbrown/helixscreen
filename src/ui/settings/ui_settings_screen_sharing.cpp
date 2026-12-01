// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_settings_screen_sharing.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "remote_screen_settings_manager.h"
#include "screen_secrets.h"

#include <spdlog/spdlog.h>

namespace helix::settings {

namespace {

/// Refuses, and republishes on, when the tap came from a browser: a paired browser
/// must never drop the code for everyone. True when the request may go on.
bool dropping_pairing_tap_is_local() {
    auto& settings = RemoteScreenSettingsManager::instance();
    if (!settings.input_is_remote()) {
        return true;
    }
    spdlog::warn("[ScreenSharing] Turning the pairing code off from a browser refused");
    settings.set_pairing_required(true);
    ToastManager::instance().show(ToastSeverity::WARNING,
                                  lv_tr("Turn the pairing code off on the printer's own screen."));
    return false;
}

void on_pairing_required_requested(bool required) {
    auto& settings = RemoteScreenSettingsManager::instance();
    if (required) {
        settings.set_pairing_required(true);
        return;
    }
    if (!dropping_pairing_tap_is_local()) {
        return;
    }
    // The toggle shows off until the user answers; every way out but Confirm puts it back.
    auto keep_pairing = [] { RemoteScreenSettingsManager::instance().set_pairing_required(true); };
    helix::ui::ConfirmOptions options;
    options.on_cancel = keep_pairing;
    options.on_dismiss = keep_pairing;
    helix::ui::modal_confirm(
        lv_tr("Turn Off Pairing Code?"),
        lv_tr("Anyone who can reach this printer on your network will be able to control its "
              "screen from a web browser, without entering a code."),
        ModalSeverity::Warning, lv_tr("Turn Off Code"),
        [] {
            // ConfirmationModal runs this synchronously inside the button's click, while
            // lv_indev_active() is still the device that pressed it. Deferred, the check
            // would see no indev and take a browser's press for a local one.
            if (dropping_pairing_tap_is_local()) {
                RemoteScreenSettingsManager::instance().set_pairing_required(false);
            }
        },
        options);
}

} // namespace

lv_obj_t* ScreenSharingSettingsOverlay::create(lv_obj_t* parent) {
    lv_obj_t* root = OverlayBase::create(parent);
    if (root) {
        // The screen server hides the shared screen while the code row is on the
        // display. Without the row, the whole page counts as the secret.
        lv_obj_t* row = lv_obj_find_by_name(root, "row_remote_pair_code");
        helix::ui::mark_screen_secret(row ? row : root);
    }
    return root;
}

void ScreenSharingSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_remote_screen_changed",
         [](lv_event_t* e) {
             RemoteScreenSettingsManager::instance().set_enabled(helix::ui::event_checked(e));
         }},
        {"on_remote_webcam_changed",
         [](lv_event_t* e) {
             RemoteScreenSettingsManager::instance().set_webcam(helix::ui::event_checked(e));
         }},
        {"on_remote_control_changed",
         [](lv_event_t* e) {
             RemoteScreenSettingsManager::instance().set_control(helix::ui::event_checked(e));
         }},
        {"on_remote_pairing_required_changed",
         [](lv_event_t* e) { on_pairing_required_requested(helix::ui::event_checked(e)); }},
        {"on_remote_forget_clicked",
         [](lv_event_t*) {
             helix::ui::modal_confirm(
                 lv_tr("Forget Paired Browsers?"),
                 lv_tr("Every browser that can control this screen will need the new pairing "
                       "code."),
                 ModalSeverity::Warning, lv_tr("Forget"),
                 [] { RemoteScreenSettingsManager::instance().forget_paired_browsers(); });
         }},
    });
}

} // namespace helix::settings
