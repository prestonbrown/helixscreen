// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "gcode_response_lines.h"
#include "height_layer_dwell.h"
#include "layer_pause.h"
#include "moonraker_manager.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

// When a layer derived from commanded Z may be shown, and which layer each fabricated tier
// lands on. A 0.4mm Z-hop over 0.13mm layers reads three layers high for under a second.

using helix::decide_height_layer;
using helix::HeightLayerDecision;

using helix::kHeightLayerDwellSeconds;

TEST_CASE("Height layer dwell: a layer reached through a hop waits from where Z settled",
          "[layer_tracking][zhop]") {
    // Layer change with a hop: up to 41 at t=300, down onto 39 at t=300.8.
    HeightLayerDecision d = decide_height_layer(false, 38, 41, {}, 300.0);
    d = decide_height_layer(false, 38, 39, d.pending, 300.8);
    REQUIRE(d.show == 38);
    REQUIRE(d.pending.layer == 39);
    REQUIRE(d.pending.since_s == 300.8);

    // 1.5s after the hop began but not after Z settled on 39.
    d = decide_height_layer(false, 38, 39, d.pending, 301.6);
    REQUIRE(d.show == 38);

    d = decide_height_layer(false, 38, 39, d.pending, 300.8 + kHeightLayerDwellSeconds);
    REQUIRE(d.show == 39);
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
