// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_config_restart_offer.h"

#include "ui_emergency_stop.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "lvgl/lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <utility>

namespace helix::ui {

namespace {

/// The restart offer on screen, or null. It is the one modal this file opens.
lv_obj_t* s_offer = nullptr;
std::function<void()> s_restart_action;

/// Watches the print lifecycle, so an offer made while idle closes when a job
/// takes the machine.
struct OfferWatch {
    ObserverGuard guard;
};
OfferWatch s_watch;

bool job_holds_machine_now() {
    return job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

void close_offer() {
    if (s_offer != nullptr) {
        lv_obj_t* dialog = std::exchange(s_offer, nullptr);
        Modal::hide(dialog);
    }
}

/// Watches from this offer on; a watch left by an earlier offer is replaced,
/// so it never outlives the subjects it was made against.
void watch_lifecycle() {
    auto& printer = get_printer_state();
    s_watch.guard = observe<int>(
        printer.print_state().get_print_lifecycle_subject(), &s_watch,
        [](OfferWatch*, int) {
            if (job_holds_machine_now()) {
                close_offer();
            }
        },
        printer.get_subjects_lifetime());
}

void restart_klipper() {
    if (s_restart_action) {
        s_restart_action();
    } else {
        EmergencyStopOverlay::instance().restart_klipper();
    }
}

/// The restart is machine-moving, so it keeps its own confirmation, separate
/// from the change's, and never runs over a job.
void offer_klipper_restart() {
    watch_lifecycle();
    close_offer();
    ConfirmOptions options;
    options.on_dismiss = [] { s_offer = nullptr; };
    s_offer = modal_confirm(
        lv_tr("Restart Klipper?"),
        lv_tr("The change takes effect after Klipper restarts. This will restart Klipper. "
              "Any active operations will be interrupted."),
        ModalSeverity::Warning, lv_tr("Restart"),
        [] {
            s_offer = nullptr;
            if (job_holds_machine_now()) {
                ToastManager::instance().show(ToastSeverity::WARNING,
                                              lv_tr("A print is running. Restart Klipper "
                                                    "after it ends."),
                                              6000);
                return;
            }
            restart_klipper();
        },
        options);
}

} // namespace

void reset_config_restart_offer_for_test() {
    close_offer();
    s_offer = nullptr;
    s_restart_action = nullptr;
    s_watch.guard = ObserverGuard();
}

void set_config_edit_restart_action(std::function<void()> action) {
    s_restart_action = std::move(action);
}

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
