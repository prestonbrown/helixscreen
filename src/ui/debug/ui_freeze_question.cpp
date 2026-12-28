// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_freeze_question.h"

#include "ui_debug_bundle_modal.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "app_globals.h"
#include "freeze_report.h"
#include "klippy_state.h"
#include "lock_manager.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/diag_upload_gate.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

namespace helix::ui::freeze_question {

namespace {

constexpr uint32_t kPollMs = 5000;

bool s_quiet_before = false;

Conditions app_conditions() {
    Conditions c;
    auto& printer = get_printer_state();
    c.klippy_ready = lv_subject_get_int(printer.network_state().get_klippy_state_subject()) ==
                     static_cast<int>(KlippyState::READY);
    c.printing = job_holds_machine(printer.print_state().get_print_lifecycle());
    c.screen_busy = is_wizard_active() || LockManager::instance().is_locked() ||
                    helix::nav::has_open_overlays() || !ModalStack::instance().empty();
    return c;
}

void ask() {
    ConfirmOptions options;
    options.cancel_text = lv_tr("Not now");
    // The freeze counts as asked about from the moment the question shows, so closing
    // the dialog any other way is the same as Not now.
    options.on_dismiss = [] { spdlog::info("[FreezeQuestion] Closed without an answer"); };
    options.on_cancel = [] { spdlog::info("[FreezeQuestion] Not now"); };
    modal_confirm(
        lv_tr("Your screen froze"), lv_tr("Send a debug bundle to help find out why?"),
        ModalSeverity::Info, lv_tr("Send"), [] { DebugBundleModal::show_owned(/*send=*/true); },
        options);
}

} // namespace

bool poll(const Conditions& now) {
    const bool quiet = now.klippy_ready && !now.printing && !now.screen_busy;
    if (!quiet || !s_quiet_before) {
        s_quiet_before = quiet;
        return false;
    }
    s_quiet_before = false;
    // Struck off first: a freeze that cannot be struck off would be asked about at
    // every start.
    if (freeze_report::mark_asked()) {
        ask();
    }
    return true;
}

void start() {
    if (!freeze_report::unasked() || !diag::uploads_enabled()) {
        return;
    }
    s_quiet_before = false;
    lv_timer_create(
        [](lv_timer_t* timer) {
            if (poll(app_conditions())) {
                lv_timer_delete(timer);
            }
        },
        kPollMs, nullptr);
}

} // namespace helix::ui::freeze_question
