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

TEST_CASE("a print that ends while running latches its end and the progress it reached",
          "[screensaver][screensaver_print_latch]") {
    const ClockPrintPhase end =
        GENERATE(ClockPrintPhase::COMPLETE, ClockPrintPhase::FAILED, ClockPrintPhase::CANCELLED);
    PrintLatchInput in;
    PrintEndLatch latch = running_latch(in);
    CHECK(latch.latched() == ClockPrintPhase::NONE);

    in.host = {end, -1, 0};
    CHECK(after(latch, in, 16) == end);
    CHECK(latch.latched() == end);
    CHECK(latch.latched_progress_pct() == 64);
    CHECK(idle_minutes(latch, in, 9) == end);
}

TEST_CASE("running phases pass through the latch", "[screensaver][screensaver_print_latch]") {
    const ClockPrintPhase phase =
        GENERATE(ClockPrintPhase::PREPARING, ClockPrintPhase::PRINTING, ClockPrintPhase::PAUSED);
    PrintLatchInput in;
    in.host.phase = phase;
    PrintEndLatch latch;
    CHECK(latch.step(in) == phase);
    CHECK(latch.latched() == ClockPrintPhase::NONE);
}

TEST_CASE("an end the latch never saw running reads as no print",
          "[screensaver][screensaver_print_latch]") {
    const ClockPrintPhase end =
        GENERATE(ClockPrintPhase::COMPLETE, ClockPrintPhase::FAILED, ClockPrintPhase::CANCELLED);
    PrintLatchInput in;
    in.host.phase = end;
    in.inactive_ms = 3600000;
    PrintEndLatch latch;
    CHECK(latch.step(in) == ClockPrintPhase::NONE);
    CHECK(idle_minutes(latch, in, 10) == ClockPrintPhase::NONE);
    CHECK(latch.latched() == ClockPrintPhase::NONE);
}

TEST_CASE("input after the end acknowledges it, input before does not",
          "[screensaver][screensaver_print_latch]") {
    struct Row {
        const char* name;
        uint32_t end_ms;
        int idle_min;
        uint32_t advance_ms;
        uint32_t inactive_ms;
    };
    const Row rows[] = {
        // Five idle minutes since the end, ten since the last input: the input came before it.
        {"a touch after minutes idle", 16, 5, 1000, 0},
        {"a touch moments after the end", 250, 0, 250, 150},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintLatchInput in;
        PrintEndLatch latch = running_latch(in);
        in.host.phase = ClockPrintPhase::COMPLETE;
        after(latch, in, row.end_ms);
        idle_minutes(latch, in, row.idle_min);
        REQUIRE(latch.latched() == ClockPrintPhase::COMPLETE);

        in.now_ms += row.advance_ms;
        in.inactive_ms = row.inactive_ms;
        CHECK(latch.step(in) == ClockPrintPhase::NONE);
        CHECK(latch.latched() == ClockPrintPhase::NONE);
        // The printer still reports complete: it stays acknowledged.
        CHECK(idle_minutes(latch, in, 30) == ClockPrintPhase::NONE);
    }
}

TEST_CASE("a new print, a reconnect, a printer going idle and reset clear the latch",
          "[screensaver][screensaver_print_latch]") {
    PrintLatchInput in;
    PrintEndLatch latch = running_latch(in);
    in.host.phase = ClockPrintPhase::FAILED;
    after(latch, in, 16);
    REQUIRE(latch.latched() == ClockPrintPhase::FAILED);

    SECTION("a new print") {
        in.host.phase = ClockPrintPhase::PREPARING;
        CHECK(after(latch, in, 16) == ClockPrintPhase::PREPARING);
        CHECK(latch.latched() == ClockPrintPhase::NONE);
    }
    SECTION("a reconnect or another printer, still reporting the old end") {
        in.printer_epoch = 2;
        CHECK(after(latch, in, 16) == ClockPrintPhase::NONE);
        CHECK(latch.latched() == ClockPrintPhase::NONE);
    }
    SECTION("another printer that is printing") {
        in.printer_epoch = 2;
        in.host.phase = ClockPrintPhase::PRINTING;
        CHECK(after(latch, in, 16) == ClockPrintPhase::PRINTING);
    }
    SECTION("the printer going idle") {
        in.host.phase = ClockPrintPhase::NONE;
        CHECK(after(latch, in, 16) == ClockPrintPhase::NONE);
        in.host.phase = ClockPrintPhase::FAILED;
        CHECK(after(latch, in, 16) == ClockPrintPhase::NONE);
    }
    SECTION("reset") {
        latch.reset();
        CHECK(latch.latched() == ClockPrintPhase::NONE);
        CHECK(after(latch, in, 16) == ClockPrintPhase::NONE);
    }
}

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
