// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_print_latch.h"

#include "../catch_amalgamated.hpp"

using helix::ui::ClockPrintPhase;
using helix::ui::PrintEndLatch;
using helix::ui::PrintLatchInput;

namespace {

/// Steps `latch` one minute at a time for `minutes`, with no user input throughout.
ClockPrintPhase idle_minutes(PrintEndLatch& latch, PrintLatchInput& in, int minutes) {
    ClockPrintPhase seen = ClockPrintPhase::NONE;
    for (int i = 0; i < minutes; i++) {
        in.now_ms += 60000;
        in.inactive_ms += 60000;
        seen = latch.step(in);
    }
    return seen;
}

/// Steps `latch` after `ms` more with no input.
ClockPrintPhase after(PrintEndLatch& latch, PrintLatchInput& in, uint32_t ms) {
    in.now_ms += ms;
    in.inactive_ms += ms;
    return latch.step(in);
}

/// A latch that has watched a print run, with `in` left reporting it running.
PrintEndLatch running_latch(PrintLatchInput& in) {
    PrintEndLatch latch;
    in.host = {ClockPrintPhase::PRINTING, 600, 64};
    in.printer_epoch = 1;
    in.now_ms = 1000;
    in.inactive_ms = 0;
    latch.step(in);
    idle_minutes(latch, in, 5);
    return latch;
}

} // namespace

TEST_CASE("an end nobody acknowledges lets go after the hold, across the clock wrapping",
          "[screensaver][screensaver_print_latch]") {
    PrintLatchInput in;
    PrintEndLatch latch = running_latch(in);
    in.now_ms = UINT32_MAX - 60000;
    in.host.phase = ClockPrintPhase::COMPLETE;
    after(latch, in, 16);
    // The printer keeps reporting complete throughout, as Klipper does until the next print.
    CHECK(after(latch, in, helix::ui::kPrintEndHoldMs - 1) == ClockPrintPhase::COMPLETE);
    CHECK(after(latch, in, 1) == ClockPrintPhase::NONE);
    CHECK(latch.latched() == ClockPrintPhase::NONE);
    CHECK(idle_minutes(latch, in, 60) == ClockPrintPhase::NONE);
}

#endif // HELIX_ENABLE_SCREENSAVER
