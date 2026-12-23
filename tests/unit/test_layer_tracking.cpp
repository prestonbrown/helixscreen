// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_layer_tracking.cpp
 * @brief The current layer: print_stats.info, virtual_sdcard, the gcode response
 *        echo, and the height and progress estimates when nothing reports it
 */

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "gcode_response_lines.h"
#include "moonraker_manager.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;
using json = nlohmann::json;

namespace {

struct LayerFixture {
    PrinterState& state = get_printer_state();

    LayerFixture() {
        fresh();
    }
    void fresh() {
        lv_init_safe();
        PrinterStateTestAccess::reset(state);
        state.init_subjects(false);
    }
    void feed(const json& status) {
        state.update_from_status(status);
    }
    void print_stats(const json& fields) {
        feed({{"print_stats", fields}});
    }
    /// print_duration > 0 is past PRINT_START, which the estimates require.
    void start_printing(double print_duration = 120) {
        print_stats({{"state", "printing"}, {"print_duration", print_duration}});
    }
    void set_total(int total) {
        state.print_state().set_print_layer_total(total);
        UpdateQueue::instance().drain();
    }
    void set_heights(double layer, double first) {
        state.print_state().set_print_layer_heights(layer, first);
        UpdateQueue::instance().drain();
    }
    /// The gcode response path.
    void echo(int current) {
        state.print_state().set_print_layer_current(current);
        UpdateQueue::instance().drain();
    }
    void progress(double fraction) {
        feed({{"virtual_sdcard", {{"progress", fraction}}}});
    }
    int layer() {
        return lv_subject_get_int(state.print_state().get_print_layer_current_subject());
    }
    int total() {
        return lv_subject_get_int(state.print_state().get_print_layer_total_subject());
    }
    bool real() {
        return state.print_state().has_real_layer_data();
    }
    bool reports() {
        return state.print_state().printer_reports_layers();
    }
    bool preprint_done(double print_duration, bool seen_layer_zero) {
        return MoonrakerManager::should_complete_preprint(reports(), layer(), print_duration,
                                                          seen_layer_zero);
    }
};

} // namespace

TEST_CASE_METHOD(LayerFixture, "Layer tracking: status frames and gcode lines give the layer",
                 "[layer_tracking][print_stats][gcode]") {
    start_printing(0);
    print_stats({{"state", "printing"}});
    CHECK(layer() == 0); // no info key
    print_stats({{"info", {{"current_layer", 5}, {"total_layer", 110}}}});
    CHECK(layer() == 5);
    CHECK(total() == 110);
    print_stats({{"info", nullptr}});
    CHECK(layer() == 5);

    struct Row {
        const char* line;
        int current;
        int total;
    };
    const Row rows[] = {
        {"SET_PRINT_STATS_INFO CURRENT_LAYER=5", 5, -1},
        {"SET_PRINT_STATS_INFO CURRENT_LAYER=3 TOTAL_LAYER=110", 3, 110},
        {";LAYER:42", 42, -1},
        {";LAYER:0", 0, -1},
        {"ok", -1, -1},
        {"G1 X10 Y20 Z0.3", -1, -1},
        {"", -1, -1},
        {";L", -1, -1},
        {";LAYER", -1, -1},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const auto parsed = parse_layer_line(row.line);
        CHECK(parsed.current == row.current);
        CHECK(parsed.total == row.total);
    }
}

// The slicer's print_stats.info wins over virtual_sdcard, and both over the estimate.
TEST_CASE_METHOD(LayerFixture, "Layer tracking: which source sets the layer",
                 "[layer_tracking][virtual_sdcard][precedence]") {
    struct Row {
        const char* name;
        int preset_total;
        json status;
        int current;
        int total;
    };
    const Row rows[] = {
        {"sdcard layer over the estimate",
         296,
         {{"virtual_sdcard", {{"progress", 0.66}, {"layer", 158}, {"layer_count", 296}}}},
         158,
         296},
        {"info over sdcard",
         0,
         {{"print_stats", {{"info", {{"current_layer", 42}, {"total_layer", 200}}}}},
          {"virtual_sdcard", {{"progress", 0.21}, {"layer", 999}, {"layer_count", 9999}}}},
         42,
         200},
        {"sdcard fills the total info lacks",
         0,
         {{"print_stats", {{"info", {{"current_layer", 7}}}}},
          {"virtual_sdcard", {{"progress", 0.0}, {"layer", 99}, {"layer_count", 150}}}},
         7,
         150},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        fresh();
        start_printing();
        set_total(row.preset_total);
        feed(row.status);
        CHECK(layer() == row.current);
        CHECK(total() == row.total);
        CHECK(real());
    }

    // sdcard drives the layer once info goes quiet, and a later frame with
    // progress alone does not estimate over it.
    fresh();
    start_printing();
    print_stats({{"info", {{"current_layer", 10}, {"total_layer", 100}}}});
    feed({{"virtual_sdcard", {{"progress", 0.5}, {"layer", 50}}}});
    CHECK(layer() == 50);
    progress(0.8);
    CHECK(layer() == 50);
}

TEST_CASE_METHOD(LayerFixture,
                 "Layer tracking: progress estimates the layer until something reports",
                 "[layer_tracking][estimation]") {
    start_printing();
    progress(0.50);
    CHECK(layer() == 0); // no total to estimate from
    set_total(320);
    progress(0.50);
    REQUIRE(layer() == 160);
    CHECK_FALSE(real());

    SECTION("a print_stats layer ends the estimate") {
        print_stats({{"info", {{"current_layer", 142}}}});
        CHECK(real());
        progress(0.55);
        CHECK(layer() == 142);
    }
    SECTION("a lower echo ends it, and a frame behind the echo cannot raise it") {
        echo(142);
        CHECK(real());
        print_stats({{"info", {{"current_layer", 100}}}});
        CHECK(layer() == 142);
        progress(0.55);
        CHECK(layer() == 142);
    }
    SECTION("a finished print is not estimated") {
        print_stats({{"state", "complete"}});
        progress(0.99);
        CHECK(layer() == 160);
    }
}

// A frame generated before the latest gcode response can carry an older layer. A
// lower value also restarts the 3D viewer's sliced render.
TEST_CASE_METHOD(LayerFixture, "Layer tracking: a stale frame cannot pull an echoed layer back",
                 "[layer_tracking][bounce][reprint]") {
    start_printing(0);

    // With no echo, a printer's own decrease stands (sequential printing).
    print_stats({{"info", {{"current_layer", 40}}}});
    print_stats({{"info", {{"current_layer", 1}}}});
    CHECK(layer() == 1);

    echo(5);
    REQUIRE(layer() == 5);
    print_stats({{"info", {{"current_layer", 0}}}});
    print_stats({{"info", {{"current_layer", 3}}}});
    feed({{"virtual_sdcard", {{"progress", 0.5}, {"layer", 2}}}});
    CHECK(layer() == 5);
    print_stats({{"info", {{"current_layer", 7}}}});
    CHECK(layer() == 7);

    // The echo itself may go down: each object of a sequential print restarts.
    echo(40);
    echo(1);
    CHECK(layer() == 1);
    echo(40);

    // A new print starts the climb again from zero.
    print_stats({{"state", "complete"}});
    state.print_state().reset_print_start_state();
    UpdateQueue::instance().drain();
    state.print_state().set_print_start_state(PrintStartPhase::INITIALIZING, "Preparing Print...",
                                              0);
    UpdateQueue::instance().drain();
    CHECK(layer() == 0);
    CHECK_FALSE(real());
    print_stats({{"state", "printing"}, {"info", {{"current_layer", 0}}}});
    CHECK(layer() == 0);
    print_stats({{"info", {{"current_layer", 1}}}});
    CHECK(layer() == 1);
}

// Snapmaker U1: it sends total_layer at print start, then omits the unchanged
// current_layer=0 through minutes of pre-print while file progress creeps up. An
// estimated "layer 1" there ends "Preparing..." early.
TEST_CASE_METHOD(LayerFixture,
                 "Layer tracking: a layer-reporting printer never estimates during preprint",
                 "[layer_tracking][estimation][regression]") {
    CHECK_FALSE(reports());
    print_stats({{"state", "printing"}, {"info", {{"total_layer", 10}, {"current_layer", 0}}}});
    REQUIRE(reports());
    CHECK(real());
    print_stats({{"info", {{"current_layer", 10}}}});
    print_stats({{"state", "complete"}});

    // The next print: the per-print flag clears, the printer's capability does not.
    state.print_state().reset_print_start_state();
    UpdateQueue::instance().drain();
    lv_subject_set_int(state.print_state().get_print_active_subject(), 1);
    state.print_state().set_print_start_state(PrintStartPhase::INITIALIZING, "Preparing Print...",
                                              0);
    UpdateQueue::instance().drain();
    CHECK_FALSE(real());
    REQUIRE(reports());

    print_stats({{"state", "printing"}, {"info", {{"total_layer", 10}}}});
    for (double fraction : {0.02, 0.15}) {
        progress(fraction);
        CHECK(layer() == 0);
    }
    CHECK_FALSE(preprint_done(120, true));

    print_stats({{"info", {{"current_layer", 1}}}});
    CHECK(layer() == 1);
    CHECK(real());
    CHECK(preprint_done(120, true));
}

TEST_CASE("Layer tracking: never-reporting printer keeps sticky false (fallback preserved)",
          "[layer_tracking][print_stats][regression]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // A genuine non-reporter: state updates arrive with NO layer field anywhere.
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});
    state.update_from_status({{"virtual_sdcard", {{"progress", 0.10}}}});
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE_FALSE(state.print_state().printer_reports_layers());

    // With the sticky flag false, the print_duration fallback is preserved so
    // the printer still leaves Preparing on first extrusion.
    REQUIRE(MoonrakerManager::should_complete_preprint(
        /*printer_reports_layers=*/state.print_state().printer_reports_layers(),
        /*current_layer=*/0, /*print_duration=*/5, /*seen_layer_zero=*/false));
}

TEST_CASE("A pre-print step the printer reports holds the first-extrusion fallback",
          "[layer_tracking][print_stats]") {
    // A priming line extrudes before the print: on a printer that reports no
    // layers, print_duration goes positive while the firmware still says it
    // is priming.
    REQUIRE_FALSE(MoonrakerManager::should_complete_preprint(
        /*printer_reports_layers=*/false, /*current_layer=*/0, /*print_duration=*/2,
        /*seen_layer_zero=*/false, /*layer_advanced=*/false, /*in_live_preprint_step=*/true));
    // A real first layer is authoritative whatever the step says.
    REQUIRE(MoonrakerManager::should_complete_preprint(
        /*printer_reports_layers=*/true, /*current_layer=*/1, /*print_duration=*/2,
        /*seen_layer_zero=*/true, /*layer_advanced=*/false, /*in_live_preprint_step=*/true));
}

// With no layer reported anywhere, the commanded Z and the slice heights give it
// (kostake#4542). PRINT_START's probing and Z-hops move Z while print_duration is
// still 0, so neither estimate runs there.
TEST_CASE_METHOD(LayerFixture, "Layer tracking: Z height derives the layer once printing",
                 "[layer_tracking][zheight][print_start]") {
    struct Row {
        const char* name;
        double print_duration;
        double height; // 0: slice geometry unknown
        double fraction;
        double z;
        std::optional<int> reported;
        int want;
    };
    const Row rows[] = {
        {"Z gives 5 where progress would give 9", 120, 0.2, 0.12, 1.0, std::nullopt, 5},
        {"first layer height is layer 1", 120, 0.2, 0.05, 0.2, std::nullopt, 1},
        {"clamped to the total", 120, 0.2, 0.99, 100.0, std::nullopt, 75},
        {"PRINT_START Z-hop", 0, 0.2, 0.03, 2.0, std::nullopt, 0},
        {"PRINT_START progress, no geometry", 0, 0.0, 0.12, 2.0, std::nullopt, 0},
        {"a reported layer beats Z", 120, 0.2, 0.12, 2.8, 5, 5},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        fresh();
        start_printing(row.print_duration);
        set_total(75);
        set_heights(row.height, row.height);
        json status = {{"virtual_sdcard", {{"progress", row.fraction}}},
                       {"gcode_move", {{"gcode_position", {10.0, 10.0, row.z, 0.0}}}}};
        if (row.reported) {
            status["print_stats"] = {{"info", {{"current_layer", *row.reported}}}};
        }
        feed(status);
        CHECK(layer() == row.want);
        // A derived layer shows without the "~", yet is no report from the printer.
        CHECK(state.print_state().layer_is_accurate() == (row.want > 0));
        CHECK(real() == row.reported.has_value());
        CHECK(reports() == row.reported.has_value());
    }
}

TEST_CASE("Layer tracking: a Z-hop does not bump the height-derived layer",
          "[layer_tracking][zheight][zhop]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // 0.13mm layers with a 0.4mm hop: the hop reads three layers up.
    state.update_from_status({{"print_stats", {{"state", "printing"}, {"print_duration", 100.0}}}});
    state.print_state().set_print_layer_total(104);
    state.print_state().set_print_layer_heights(0.13, 0.13);
    helix::ui::UpdateQueue::instance().drain();

    auto at = [&](double t, double z) {
        state.update_from_status({{"print_stats", {{"print_duration", t}}},
                                  {"gcode_move", {{"gcode_position", {10.0, 10.0, z, 0.0}}}}});
        return lv_subject_get_int(state.print_state().get_print_layer_current_subject());
    };

    // Layer 38 sits at 0.13 + 37 * 0.13 = 4.94mm; the first reading shows at once.
    REQUIRE(at(100.0, 4.94) == 38);

    SECTION("a hop and its return leave the layer alone") {
        REQUIRE(at(100.3, 5.34) == 38);
        REQUIRE(at(100.9, 5.34) == 38);
        REQUIRE(at(101.2, 4.94) == 38);
        // Z back down well past the hop's start: nothing pending applies.
        REQUIRE(at(103.0, 4.94) == 38);
    }

    SECTION("the next layer shows once Z has held it for the dwell") {
        REQUIRE(at(110.0, 5.07) == 38);
        REQUIRE(at(110.0 + kHeightLayerDwellSeconds - 0.25, 5.07) == 38);
        REQUIRE(at(110.0 + kHeightLayerDwellSeconds, 5.07) == 39);
    }

    SECTION("a hop held through a pause never becomes a layer") {
        // A pause park lifts Z, and print_duration stands still while paused.
        REQUIRE(at(120.0, 15.0) == 38);
        REQUIRE(at(120.0, 15.0) == 38);
        REQUIRE(at(120.0, 15.0) == 38);
    }
}

// PRINT_START ETA gate: the remaining-time smoother must not seed from
// progress-extrapolation while print_duration==0.
//
// The EMA smoother (smoothed_remaining_) seeds on the first extrapolation and
// converges slowly (alpha ~0.06 at low progress). If it seeds on PRINT_START
// noise — high file progress while print_duration is still 0 — it latches onto a
// bogus estimate and "gets stuck". The extrapolation branch already requires
// print_duration > 0; while print_duration==0 the slicer-estimate fallback is
// used instead, so the ETA is a sane full-print estimate rather than a latched
// noise value. This locks that invariant (mutation: dropping print_duration > 0
// from the extrapolation branch seeds the smoother and this REQUIRE fails).

TEST_CASE("ETA: smoother not seeded from extrapolation while print_duration==0",
          "[layer_tracking][eta][print_start]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    // Slicer estimate known from metadata; real printing not started yet.
    state.print_state().set_estimated_print_time(3600); // 60 min
    helix::ui::UpdateQueue::instance().drain();
    state.update_from_status({{"print_stats", {{"state", "printing"}}}});

    // PRINT_START noise: file-position progress already at 10% (macro streamed the
    // header) while print_duration is still 0. Establish progress in its own
    // update — the remaining-time calc reads print_progress_ from the PRIOR value
    // (virtual_sdcard is parsed AFTER the print_stats block within one update).
    state.update_from_status({{"virtual_sdcard", {{"progress", 0.10}}}});

    // total_duration present so the remaining-time block runs; print_duration 0.
    state.update_from_status({{"print_stats", {{"print_duration", 0}, {"total_duration", 45}}}});

    // With print_duration==0 the noisy extrapolation is NOT used and the smoother
    // is NOT seeded. The slicer-estimate fallback applies: 3600 * (100-10)/100.
    REQUIRE(lv_subject_get_int(state.print_state().get_print_time_left_subject()) == 3240);
}

TEST_CASE("Layer tracking: a cancelled print's layer line drops the park height",
          "[layer_tracking][layer_line_z]") {
    lv_init_safe();

    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    state.update_from_status({{"print_stats", {{"state", "printing"}, {"print_duration", 30}}}});
    state.print_state().set_print_layer_total(6);
    state.print_state().set_print_layer_heights(0.2, 0.25);
    helix::ui::UpdateQueue::instance().drain();
    state.update_from_status({{"gcode_move", {{"gcode_position", {10.0, 10.0, 0.45, 0.0}}}}});
    const int layer = lv_subject_get_int(state.print_state().get_print_layer_current_subject());
    REQUIRE(layer == 2);
    REQUIRE(state.print_state().layer_line_z_centimm(layer, 45) == 45);

    // The cancel parks the head at 110.2mm; the line keeps layer 2's height.
    state.update_from_status({{"print_stats", {{"state", "cancelled"}}},
                              {"gcode_move", {{"gcode_position", {10.0, 10.0, 110.2, 0.0}}}}});
    REQUIRE(state.print_state().layer_line_z_centimm(layer, 11020) == 45);
}
