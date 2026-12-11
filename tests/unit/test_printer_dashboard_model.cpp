// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The multi-printer dashboard's pure rules: what a printer's status frames add
// up to, which state its tile shows, the order tiles go in, and how many fit.

#include "display_format.h"
#include "format_utils.h"
#include "printer_dashboard_model.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::dashboard;
using helix::PrintJobState;
using nlohmann::json;

namespace {

PeerStatus online_ready() {
    PeerStatus s;
    s.reach = Reach::Online;
    apply_status(s,
                 json{{"webhooks", {{"state", "ready"}}}, {"print_stats", {{"state", "standby"}}}});
    return s;
}

} // namespace

TEST_CASE("apply_status keeps fields a delta frame leaves out", "[printer-dashboard]") {
    PeerStatus s = online_ready();
    REQUIRE(apply_status(s, json{{"print_stats",
                                  {{"state", "printing"},
                                   {"filename", "bracket.gcode"},
                                   {"print_duration", 1200.7},
                                   {"info", {{"current_layer", 12}, {"total_layer", 80}}}}},
                                 {"extruder", {{"temperature", 244.6}, {"target", 245.0}}}}));
    CHECK(s.job == PrintJobState::PRINTING);
    CHECK(s.filename == "bracket.gcode");
    CHECK(s.print_duration_s == 1200);
    CHECK(s.current_layer == 12);
    CHECK(s.total_layer == 80);

    // A later frame naming only the duration changes only the duration.
    REQUIRE(apply_status(s, json{{"print_stats", {{"print_duration", 1260.0}}}}));
    CHECK(s.print_duration_s == 1260);
    CHECK(s.filename == "bracket.gcode");
    CHECK(s.job == PrintJobState::PRINTING);
    CHECK(s.current_layer == 12);
    CHECK(s.extruder_target == 245.0);
}

TEST_CASE("apply_status reports a change only when a tile would show one", "[printer-dashboard]") {
    PeerStatus s = online_ready();
    apply_status(
        s, json{{"extruder", {{"temperature", 200.2}}}, {"display_status", {{"progress", 0.501}}}});

    // Same whole degree, same whole percent: nothing on the tile moves.
    CHECK_FALSE(apply_status(s, json{{"extruder", {{"temperature", 200.4}}}}));
    CHECK_FALSE(apply_status(s, json{{"display_status", {{"progress", 0.503}}}}));
    // The next degree and the next percent do.
    CHECK(apply_status(s, json{{"extruder", {{"temperature", 200.6}}}}));
    CHECK(apply_status(s, json{{"display_status", {{"progress", 0.51}}}}));
    // Heaters are named by the caller.
    CHECK_FALSE(apply_status(s, json{{"extruder1", {{"temperature", 90.0}}}}));
    CHECK(apply_status(s, json{{"extruder1", {{"temperature", 90.0}}}}, "extruder1"));
}

TEST_CASE("apply_status reads a null layer count as unknown", "[printer-dashboard]") {
    PeerStatus s = online_ready();
    apply_status(s, json{{"print_stats", {{"info", {{"current_layer", 5}, {"total_layer", 9}}}}}});
    apply_status(s, json{{"print_stats",
                          {{"info", {{"current_layer", nullptr}, {"total_layer", nullptr}}}}}});
    CHECK(s.current_layer == -1);
    CHECK(s.total_layer == -1);
}

TEST_CASE("classify follows reach, then Klipper, then the job", "[printer-dashboard]") {
    PeerStatus s;
    CHECK(classify(s) == TileState::Connecting);
    s.reach = Reach::Offline;
    CHECK(classify(s) == TileState::Offline);

    s.reach = Reach::Online;
    // Connected but nothing heard yet.
    CHECK(classify(s) == TileState::Connecting);

    apply_status(s,
                 json{{"webhooks", {{"state", "ready"}}}, {"print_stats", {{"state", "standby"}}}});
    CHECK(classify(s) == TileState::Idle);

    const std::pair<const char*, TileState> jobs[] = {{"printing", TileState::Printing},
                                                      {"paused", TileState::Paused},
                                                      {"complete", TileState::Complete},
                                                      {"cancelled", TileState::Canceled},
                                                      {"error", TileState::Error}};
    for (const auto& [wire, tile] : jobs) {
        apply_status(s, json{{"print_stats", {{"state", wire}}}});
        CHECK(classify(s) == tile);
    }

    // Klipper down outranks whatever the job last said.
    for (const char* klippy : {"shutdown", "error", "startup"}) {
        apply_status(s, json{{"webhooks", {{"state", klippy}}}});
        CHECK(classify(s) == TileState::Unavailable);
    }
    // And an offline printer is offline whatever it last reported.
    s.reach = Reach::Offline;
    CHECK(classify(s) == TileState::Offline);
}

TEST_CASE("job_progress prefers the slicer's progress and falls back to the file position",
          "[printer-dashboard]") {
    PeerStatus s = online_ready();
    CHECK(job_progress(s) < 0.0);
    apply_status(s, json{{"virtual_sdcard", {{"progress", 0.40}}}});
    CHECK(job_progress(s) == Catch::Approx(0.40));
    apply_status(s, json{{"display_status", {{"progress", 0.63}}}});
    CHECK(job_progress(s) == Catch::Approx(0.63));
    // A slicer that never sends M73 leaves display_status at 0: the file position stands.
    apply_status(s, json{{"display_status", {{"progress", 0.0}}}});
    CHECK(job_progress(s) == Catch::Approx(0.40));
}

TEST_CASE("tile_order puts tiles that need attention first and otherwise keeps the user's order",
          "[printer-dashboard]") {
    using T = TileState;
    const std::vector<T> states = {T::Printing, T::Idle,     T::Paused,     T::Offline,
                                   T::Error,    T::Complete, T::Unavailable};
    CHECK(tile_order(states) == std::vector<size_t>{2, 4, 6, 0, 1, 3, 5});
    CHECK(tile_order({T::Idle, T::Printing}) == std::vector<size_t>{0, 1});
    CHECK(tile_order({}).empty());
}

TEST_CASE("fit_dashboard_grid shows every tile while they all fit and scrolls past that",
          "[printer-dashboard]") {
    // An 800x480 screen's content box beside the navbar, with 200x180 minimum tiles.
    constexpr int kW = 712, kH = 464, kGap = 8, kMinW = 200, kMinH = 180;

    const DashboardGrid four = fit_dashboard_grid(4, kW, kH, kGap, kMinW, kMinH);
    CHECK(four.cols == 2);
    CHECK(four.rows == 2);
    CHECK(four.tile_w == (kW - kGap) / 2);
    CHECK(four.tile_h == (kH - kGap) / 2);
    CHECK_FALSE(four.use_rows);

    const DashboardGrid six = fit_dashboard_grid(6, kW, kH, kGap, kMinW, kMinH);
    CHECK(six.cols == 3);
    CHECK(six.rows == 2);
    CHECK(six.tile_h == (kH - kGap) / 2);

    // Eight need a third row, below 180 px: the six-tile shape holds and the grid scrolls.
    const DashboardGrid eight = fit_dashboard_grid(8, kW, kH, kGap, kMinW, kMinH);
    CHECK(eight.cols == 3);
    CHECK(eight.rows == 3);
    CHECK(eight.tile_w == six.tile_w);
    CHECK(eight.tile_h == six.tile_h);
}

TEST_CASE("fit_dashboard_grid gives a big screen more tiles before it scrolls",
          "[printer-dashboard]") {
    // 1080p beside the navbar, the minimum tile scaled with the screen: all eight
    // fit on one screen, where 800x480 held six.
    constexpr int kW = 1800, kH = 1060, kGap = 16;
    const DashboardGrid eight = fit_dashboard_grid(8, kW, kH, kGap, 400, 225);
    CHECK(eight.cols * eight.rows >= 8);
    CHECK(eight.rows * eight.tile_h + (eight.rows - 1) * kGap <= kH);
    CHECK(eight.tile_w >= 400);
    CHECK(eight.tile_h >= 225);
}

TEST_CASE("fit_dashboard_grid falls back to rows when not even one tile fits",
          "[printer-dashboard]") {
    const DashboardGrid tiny = fit_dashboard_grid(3, 150, 100, 4, 200, 140);
    CHECK(tiny.use_rows);
    CHECK(tiny.rows == 3);
    CHECK(fit_dashboard_grid(0, 800, 480, 8, 200, 140).tile_w == 0);
}

TEST_CASE("detail_for_tile scales with how many lines of text the tile holds",
          "[printer-dashboard]") {
    constexpr int kLine = 24;
    CHECK(detail_for_tile(230, 130, kLine) == TileDetail::Small);  // 5.4 lines tall
    CHECK(detail_for_tile(230, 150, kLine) == TileDetail::Medium); // 6.25 lines
    CHECK(detail_for_tile(352, 270, kLine) == TileDetail::Medium); // tall enough, 14.7 lines wide
    CHECK(detail_for_tile(380, 230, kLine) == TileDetail::Large);  // 9.6 x 15.8
    CHECK(detail_for_tile(380, 210, kLine) == TileDetail::Medium); // 8.75 lines tall
    // A 1080p tile of eight, in that screen's larger body font.
    CHECK(detail_for_tile(552, 300, 44) == TileDetail::Medium);
    // The same pixels with a bigger font hold fewer lines.
    CHECK(detail_for_tile(380, 230, 48) == TileDetail::Small);
    CHECK(detail_for_tile(500, 340, 0) == TileDetail::Small);
}

namespace {

PeerStatus printing_status() {
    PeerStatus s;
    s.reach = Reach::Online;
    s.klippy_state = "ready";
    s.job = PrintJobState::PRINTING;
    s.job_known = true;
    s.filename = "parts/benchy_0.2mm_PLA.gcode";
    s.file_progress = 0.42;
    s.current_layer = 12;
    s.total_layer = 80;
    return s;
}

bool contains(const std::string& haystack, const std::string& needle) {
    REQUIRE_FALSE(needle.empty());
    return haystack.find(needle) != std::string::npos;
}

} // namespace

TEST_CASE("tile_text leads a printing tile with the time left", "[printer-dashboard]") {
    const PeerStatus s = printing_status();
    const TileText known = tile_text(s, TileState::Printing, 3700, 0.0);
    CHECK(known.headline == helix::format::duration(3700));
    CHECK(known.progress == 42);
    CHECK(contains(known.detail, "42%"));
    CHECK(contains(known.detail, "benchy"));
    CHECK_FALSE(contains(known.detail, ".gcode"));
    CHECK(contains(known.extra, "80"));

    // No estimate yet: the percent stands in for it.
    CHECK(tile_text(s, TileState::Printing, -1, 0.0).headline == "42%");
}

TEST_CASE("tile_text keeps a paused job's countdown and progress", "[printer-dashboard]") {
    PeerStatus s = printing_status();
    s.job = PrintJobState::PAUSED;
    const TileText paused = tile_text(s, TileState::Paused, 3700, 0.0);
    CHECK(paused.headline == helix::format::duration(3700));
    CHECK(paused.progress == 42);
}

TEST_CASE("tile_text shows no bar for a printer without a job", "[printer-dashboard]") {
    PeerStatus s;
    s.reach = Reach::Online;
    s.klippy_state = "ready";
    s.extruder_temp = 24.6;
    s.bed_temp = 60.2;
    s.bed_target = 60.0;
    const TileText idle = tile_text(s, TileState::Idle, -1, 0.0);
    CHECK(idle.progress == -1);
    CHECK(contains(idle.detail, "25°"));
    CHECK(contains(idle.detail, "60° / 60°"));
    CHECK(tile_text(s, TileState::Offline, -1, 0.0).progress == -1);
    CHECK(tile_text(s, TileState::Offline, -1, 0.0).headline !=
          tile_text(s, TileState::Connecting, -1, 0.0).headline);
}

TEST_CASE("tile_text says how long ago a finished job ended", "[printer-dashboard]") {
    PeerStatus s = printing_status();
    s.job = PrintJobState::COMPLETE;
    s.job_end_time = 1000.0;
    const TileText done = tile_text(s, TileState::Complete, -1, 1000.0 + 600.0);
    CHECK(contains(done.detail, helix::display_format::format_relative_time(600'000)));
    CHECK(done.progress == -1);
    // An end time the clock has not reached yet says nothing about when.
    CHECK_FALSE(contains(tile_text(s, TileState::Complete, -1, 10.0).detail,
                         helix::display_format::format_relative_time(0)));
}

TEST_CASE("tile_text says when an offline printer last answered", "[printer-dashboard]") {
    PeerStatus s;
    s.reach = Reach::Offline;
    const std::string ago = helix::display_format::format_relative_time(7'200'000);
    CHECK(contains(tile_text(s, TileState::Offline, -1, 10'000.0, 10'000.0 - 7200.0).detail, ago));
    CHECK(tile_text(s, TileState::Offline, -1, 10'000.0, 0.0).detail.empty());
}

TEST_CASE("tile_text names why Klipper is not ready", "[printer-dashboard]") {
    PeerStatus s;
    s.reach = Reach::Online;
    s.klippy_state = "shutdown";
    s.klippy_message = "MCU 'mcu' shutdown: Timer too close";
    const TileText down = tile_text(s, TileState::Unavailable, -1, 0.0);
    CHECK(down.detail == s.klippy_message);
    s.klippy_state = "startup";
    CHECK(tile_text(s, TileState::Unavailable, -1, 0.0).headline != down.headline);
}
