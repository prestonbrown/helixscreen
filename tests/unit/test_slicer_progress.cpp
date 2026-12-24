// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_slicer_progress.cpp
 * @brief Slicer-preferred print progress (#122)
 */

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "printer_print_state.h"

#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using json = nlohmann::json;

namespace {

json progress(double file, double slicer) {
    return {{"virtual_sdcard", {{"progress", file}}}, {"display_status", {{"progress", slicer}}}};
}
json file_only(double p) {
    return {{"virtual_sdcard", {{"progress", p}}}};
}
json slicer_only(double p) {
    return {{"display_status", {{"progress", p}}}};
}
json print_state_is(const char* state) {
    return {{"print_stats", {{"state", state}}}};
}

PrinterState& fresh_printing_state() {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.update_from_status(print_state_is("printing"));
    return state;
}

int percent(PrinterState& state) {
    return lv_subject_get_int(state.print_state().get_print_progress_subject());
}

} // namespace

// display_status.progress (M73, time-weighted) is preferred over virtual_sdcard's
// file position once it has been non-zero in this print.
TEST_CASE_METHOD(HelixTestFixture, "Slicer progress: which source drives the percent",
                 "[print][progress][slicer]") {
    struct Step {
        json status;
        int want; // -1: not checked
    };
    struct Row {
        const char* name;
        std::vector<Step> steps;
    };
    const Row rows[] = {
        {"slicer beats file", {{progress(0.5, 0.3), 30}}},
        {"activates on the first non-zero value",
         {{progress(0.1, 0.0), 10}, {progress(0.15, 0.08), 8}}},
        {"file updates do not override an active slicer",
         {{progress(0.2, 0.15), 15}, {file_only(0.6), 15}, {slicer_only(0.25), 25}}},
        {"no display_status", {{file_only(0.45), 45}}},
        // Klipper sends the byte position as display_status until an M73 arrives.
        {"display_status stays at 0", {{progress(0.1, 0.1), 10}, {progress(0.35, 0.0), 35}}},
        {"a lapsed M73 holds until the next one",
         {{progress(0.6, 0.5), 50}, {progress(0.65, 0.65), 50}, {progress(0.66, 0.51), 51}}},
        {"a new print starts on the file again",
         {{progress(0.3, 0.2), 20},
          {print_state_is("complete"), -1},
          {print_state_is("standby"), -1},
          {print_state_is("printing"), -1},
          {file_only(0.4), 40}}},
        {"no going back once complete",
         {{progress(0.95, 0.98), 98}, {print_state_is("complete"), -1}, {slicer_only(0.0), 98}}},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        PrinterState& state = fresh_printing_state();
        for (const Step& step : r.steps) {
            state.update_from_status(step.status);
            if (step.want >= 0) {
                CHECK(percent(state) == step.want);
            }
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture, "Slicer progress: time left follows the source in use",
                 "[print][progress][slicer][eta]") {
    struct Row {
        const char* name;
        json status;
        int time_left;
    };
    // remaining = print_duration * (100 - percent) / percent, from 600 s printed
    const Row rows[] = {
        // Slicer at 50%; the file's 80% would say 150.
        {"slicer", progress(0.8, 0.5), 600},
        // Read at full resolution: 600 * 0.195 / 0.805. The whole percent would say 150.
        {"file", file_only(0.805), 145},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        PrinterState& state = fresh_printing_state();
        state.update_from_status(r.status);
        state.update_from_status(
            json{{"print_stats", {{"print_duration", 600.0}, {"total_duration", 620.0}}}});
        CHECK(lv_subject_get_int(state.print_state().get_print_time_left_subject()) == r.time_left);
    }
}

// Klipper expires the M73 value behind display_status.progress and puts
// virtual_sdcard's byte position into the same field, which a pause is long enough
// to do. Nothing arriving while paused is a new position, whichever source it is.
TEST_CASE_METHOD(HelixTestFixture, "Paused progress holds the bar until the print resumes",
                 "[print][progress][slicer][paused]") {
    for (const auto source : {slicer_only, file_only}) {
        PrinterState& state = fresh_printing_state();
        CAPTURE(source(0.0).dump());
        state.update_from_status(source(0.11));
        REQUIRE(percent(state) == 11);

        state.update_from_status(print_state_is("paused"));
        state.update_from_status(source(0.25));
        CHECK(percent(state) == 11);
        // The bar the user watches binds the display subject.
        CHECK(lv_subject_get_int(state.print_state().get_print_progress_display_subject()) == 11);

        state.update_from_status(print_state_is("printing"));
        // An M117 update carries display_status with no progress field: it must not
        // publish the reading that arrived while paused.
        state.update_from_status(json{{"display_status", {{"message", "Resuming"}}}});
        CHECK(percent(state) == 11);
        state.update_from_status(source(0.12));
        CHECK(percent(state) == 12);
    }
}
