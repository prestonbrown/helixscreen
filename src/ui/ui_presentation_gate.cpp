// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_presentation_gate.h"

#include "ui_busy_overlay.h"
#include "ui_lock_screen.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "abort_manager.h"
#include "action_prompt_manager.h"
#include "app_globals.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

namespace helix::ui {

bool app_blocked(const AppCovers& c) {
    return c.app_modal || c.external_cover || c.lock_screen || c.aborting || c.busy;
}

AppCovers current_app_covers() {
    const auto& stack = ModalStack::instance();
    const auto abort_state = AbortManager::instance().get_state();
    AppCovers c;
    c.app_modal = stack.has_visible_untagged() || helix::nav::top_overlay_fault_title() != nullptr;
    c.external_cover = stack.has_external_cover();
    c.lock_screen = LockScreenOverlay::instance().is_visible();
    c.aborting =
        abort_state != AbortManager::State::IDLE && abort_state != AbortManager::State::COMPLETE;
    c.busy = BusyOverlay::is_visible();
    return c;
}

bool dialogs_hold_off_touch_calibration() {
    return ActionPromptManager::is_showing() ||
           (!ModalStack::instance().empty() &&
            job_holds_machine(get_printer_state().print_state().get_print_lifecycle()));
}

} // namespace helix::ui
