// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_config_restart_offer.h"

#include "ui_emergency_stop.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "lvgl/lvgl.h"

namespace helix::ui {

namespace {

/// The restart is machine-moving, so it keeps its own confirmation, separate
/// from the change's.
void offer_klipper_restart() {
    modal_confirm(
        lv_tr("Restart Klipper?"),
        lv_tr("The change takes effect after Klipper restarts. This will restart Klipper. "
              "Any active operations will be interrupted."),
        ModalSeverity::Warning, lv_tr("Restart"),
        [] { EmergencyStopOverlay::instance().restart_klipper(); });
}

} // namespace

void announce_config_edit(const std::string& message, bool restart_required, bool offer_restart) {
    if (!message.empty()) {
        ToastManager::instance().show(
            restart_required ? ToastSeverity::WARNING : ToastSeverity::INFO, message.c_str(), 8000);
    }
    if (offer_restart) {
        offer_klipper_restart();
    }
}

} // namespace helix::ui
