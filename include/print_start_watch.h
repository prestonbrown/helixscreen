// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A print start can end without an answer: a lost reply keeps the job until the printer
// reports it (PrinterPrintState::hold_unanswered_start), and no error reaches the screen
// that sent it. This watch is how such a screen learns the print never started.

#include "core/observer_factory.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <utility>

namespace helix::ui {

/// Watch from before a start is sent: @p on_unstarted runs when the Preparing job that
/// follows retires without the printer having confirmed it. It may drop the returned
/// guard. A start that goes around the Preparing job never calls it. Main thread.
// NAMESPACE_OK: beside observe(), which it wraps
template <typename Owner, typename Handler>
[[nodiscard]] ObserverGuard watch_print_start(PrinterState& state, Owner* owner,
                                              Handler on_unstarted) {
    return observe<int>(
        state.print_state().get_preparing_epoch_subject(), owner,
        [&print = state.print_state(), on_unstarted = std::move(on_unstarted),
         armed = false](Owner*, int epoch) mutable {
            if (epoch != 0) {
                armed = true;
            } else if (armed && print.last_preparing_exit() != PreparingExit::Confirmed) {
                armed = false;
                auto unstarted = on_unstarted; // outlives a dropped guard
                unstarted();
            }
        },
        state.get_subjects_lifetime());
}

} // namespace helix::ui
