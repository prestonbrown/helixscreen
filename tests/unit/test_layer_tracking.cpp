// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "gcode_response_lines.h"
#include "layer_pause.h"
#include "moonraker_manager.h"
#include "printer_print_state.h"
#include "printer_state.h"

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

    /// The gcode response path.
    void echo(int current) {
        state.print_state().set_print_layer_current(current);
        UpdateQueue::instance().drain();
    }
    void progress(double fraction) {
        feed({{"virtual_sdcard", {{"progress", fraction}}}});
    }
    /// Slice geometry known and no layer reported, so commanded Z gives the layer.
    void slice(int total) {
        set_total(total);
        state.print_state().set_print_layer_heights(0.2, 0.2);
        UpdateQueue::instance().drain();
    }
    /// Print time at height @p z in Klipper's 0.25s frames: whether the file
    /// moves on (a macro is one line of it) and whether filament is fed.
    void run(double seconds, double z, bool file_moves = true, bool feeds = true) {
        for (const double end = clock_s + seconds; clock_s < end;) {
            clock_s += 0.25;
            position += file_moves ? 0.0001 : 0.0;
            fed_mm += feeds ? 0.4 : 0.0;
            feed({{"print_stats", {{"print_duration", clock_s}, {"filament_used", fed_mm}}},
                  {"virtual_sdcard", {{"progress", position}}},
                  {"gcode_move", {{"gcode_position", {10.0, 10.0, z, 0.0}}}}});
        }
    }
    double clock_s = 1.0, position = 0.5, fed_mm = 0.0;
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

// The remaining-time smoother converges slowly, so a seed taken while PRINT_START
// streams the file header (progress climbing, print_duration 0) would stick.
TEST_CASE_METHOD(LayerFixture,
                 "ETA: smoother not seeded from extrapolation while print_duration==0",
                 "[layer_tracking][eta][print_start]") {
    state.print_state().set_estimated_print_time(3600);
    UpdateQueue::instance().drain();
    print_stats({{"state", "printing"}});
    progress(0.10); // its own frame: the estimate reads the previous frame's progress
    print_stats({{"print_duration", 0}, {"total_duration", 45}});

    // The slicer estimate applies: 3600 * (100-10)/100.
    REQUIRE(lv_subject_get_int(state.print_state().get_print_time_left_subject()) == 3240);
}

TEST_CASE_METHOD(LayerFixture,
                 "Layer tracking: Z gives the layer only where the file prints (#2477)",
                 "[layer_tracking][zhop]") {
    start_printing(1);
    slice(18);

    SECTION("a start macro, a tool change and Z-hops leave the layer alone") {
        run(60, 10.2, false, true); // the start macro purges with the head up
        CHECK(layer() == 0);
        run(0.25, 10.2); // its last purge and the file's next line share a frame
        CHECK(layer() == 0);
        run(2, 0.2);
        CHECK(layer() == 1);
        run(2, 0.4);
        run(20, 5.0, false, true); // the tool change primes with the head up
        run(0.25, 5.0);
        run(3, 5.0, true, false); // and travels back
        CHECK(layer() == 2);
        for (int hop = 0; hop < 8; ++hop) {
            run(0.5, 0.6);
            run(0.25, 1.4, true, false);
        }
        CHECK(layer() == 3);
    }
    SECTION("joined mid-print, then a second object starts from the bed") {
        run(2, 2.0);
        CHECK(layer() == 10);
        run(1, 3.4, true, false);
        run(2, 0.2);
        CHECK(layer() == 1);
    }
    SECTION("a spiral vase faster than the dwell is followed") {
        double z = 0.2;
        for (; z < 3.0; z += 0.05) { // a layer a second
            run(0.25, z);
        }
        CHECK(layer() >= 13);
        CHECK(layer() <= 15);
    }
    SECTION("joined while paused, the file position stands in for the parked head") {
        print_stats({{"state", "paused"}});
        feed({{"virtual_sdcard", {{"progress", 0.5}}},
              {"gcode_move", {{"gcode_position", {10.0, 10.0, 50.0, 0.0}}}}});
        CHECK(layer() == 9);
        CHECK_FALSE(state.print_state().layer_is_accurate());
    }
}

// Tests for scheduling a pause into a running print (#1703).
//
// helix::layer_pause owns which macros offer the feature, the gcode each action
// sends, where the schedule reads back from, and which reason the UI shows.
// The printer reaches it only through its object list here, the way discovery
// reaches it.

using nlohmann::json;
namespace lp = helix::layer_pause;

namespace {

json state(bool next, bool at, int layer) {
    return {{"pause_next_layer", {{"enable", next}, {"call", "PAUSE"}}},
            {"pause_at_layer", {{"enable", at}, {"layer", layer}, {"call", "PAUSE"}}}};
}

} // namespace

TEST_CASE("layer_pause: commands leave the configured pause call alone", "[layer_pause]") {
    CHECK(lp::schedule_next_layer_command() == "SET_PAUSE_NEXT_LAYER ENABLE=1");
    CHECK(lp::cancel_next_layer_command() == "SET_PAUSE_NEXT_LAYER ENABLE=0");
    CHECK(lp::schedule_at_layer_command(80) == "SET_PAUSE_AT_LAYER ENABLE=1 LAYER=80");
    CHECK(lp::cancel_at_layer_command() == "SET_PAUSE_AT_LAYER ENABLE=0");
}

TEST_CASE("layer_pause: tracker with read-back", "[layer_pause]") {
    lp::Tracker t;
    CHECK(t.apply_status(state(false, true, 30)));
    CHECK(t.has_readback());
    CHECK(t.effective().at_layer == 30);
    CHECK_FALSE(t.apply_status(state(false, true, 30)));
    CHECK_FALSE(t.apply_status(json{{"unrelated", 1}}));

    // The macros report their own firing; layers do not expire it, and it
    // outlives a new print as the macro state does.
    CHECK_FALSE(t.on_layer(31));
    t.reset_for_new_print();
    CHECK(t.effective().at_layer == 30);
    CHECK(t.apply_status(state(false, false, 30)));
    CHECK(t.effective().at_layer == 0);

    // A sent command shows at once.
    t.note_next_layer(true, 3);
    CHECK(t.effective().next_layer);

    t.reset();
    CHECK_FALSE(t.has_readback());
    CHECK_FALSE(t.effective().any());
}

TEST_CASE("layer_pause: availability reasons in order", "[layer_pause]") {
    using A = lp::Availability;
    CHECK(lp::classify(false, true, 3, 100) == A::Hidden);
    CHECK(lp::classify(true, false, 3, 100) == A::NoLayerData);
    CHECK(lp::classify(true, true, 0, 0) == A::NoLayerData);
    CHECK(lp::classify(true, true, 100, 100) == A::LastLayer);
    CHECK(lp::classify(true, true, 99, 100) == A::Ready);
    CHECK(lp::classify(true, true, 0, 100) == A::Ready);
}
