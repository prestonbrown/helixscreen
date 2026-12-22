// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// print_progress_display / print_progress_text are the pair the print-status bar and its
// percentage label bind to; the two must never show different numbers.

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

// Read the pair back the way XML bindings do.
int display_pct(PrinterState& ps) {
    return lv_subject_get_int(ps.print_state().get_print_progress_display_subject());
}
std::string display_text(PrinterState& ps) {
    return lv_subject_get_string(ps.print_state().get_print_progress_text_subject());
}

// Feed a Moonraker status payload through the real parser.
void push_status(PrinterState& ps, const std::string& state, double progress) {
    nlohmann::json status;
    status["print_stats"]["state"] = state;
    status["virtual_sdcard"]["progress"] = progress;
    ps.update_from_status(status);
}

struct ProgressFixture : public HelixTestFixture {
    ProgressFixture() : ps(get_printer_state()) {
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
    }
    PrinterState& ps;
};

} // namespace

TEST_CASE_METHOD(ProgressFixture, "progress display follows a print and holds 100% after it",
                 "[print_status][progress]") {
    auto check = [this](int pct) {
        CHECK(display_pct(ps) == pct);
        CHECK(display_text(ps) == std::to_string(pct) + "%");
    };
    push_status(ps, "printing", 0.47);
    check(47);
    push_status(ps, "printing", 0.98);
    push_status(ps, "complete", 0.98);
    check(100);
    // Moonraker zeroes the file progress with STANDBY. The raw subject follows it, which the
    // time-estimate seeding relies on; the display pair does not.
    push_status(ps, "standby", 0.0);
    check(100);
    CHECK(lv_subject_get_int(ps.print_state().get_print_progress_subject()) == 0);
    push_status(ps, "printing", 0.05);
    check(5);
}

TEST_CASE_METHOD(ProgressFixture, "cancelled print holds its progress rather than jumping to 100",
                 "[print_status][progress]") {
    push_status(ps, "printing", 0.32);
    push_status(ps, "cancelled", 0.32);
    push_status(ps, "standby", 0.0);

    REQUIRE(display_pct(ps) == 32);
    REQUIRE(display_text(ps) == "32%");
}
