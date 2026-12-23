// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The bed mesh console parsers and ProbePointCounter.

#include "bed_mesh_probe_parser.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

TEST_CASE("parse_probe_progress reads both progress formats and nothing else",
          "[bed_mesh_collector][regex]") {
    struct Row {
        const char* line;
        int current; // 0: rejected
        int total;
    };
    const Row rows[] = {
        {"Probing point 1/25", 1, 25},
        {"Probing point 49/100", 49, 100},
        {"// Probing point 3/9", 3, 9},
        {"Probe point 5 of 25", 5, 25},
        {"Probe point 77 of 144", 77, 144},
        {"", 0, 0},
        {"ok", 0, 0},
        {"M104 S200", 0, 0},
        {"Moving to point 5/25", 0, 0},
        {"Point 5 of 25", 0, 0},
        {"Probing point abc/def", 0, 0},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const auto progress = helix::parse_probe_progress(row.line);
        REQUIRE(progress.has_value() == (row.current != 0));
        if (progress) {
            CHECK(progress->current == row.current);
            CHECK(progress->total == row.total);
        }
    }
}

TEST_CASE("probe result lines are recognized and their position read",
          "[bed_mesh_collector][samples][probe_position]") {
    struct Row {
        const char* line;
        bool result;
        bool has_position;
        double x, y;
    };
    const Row rows[] = {
        {"probe at 150.000,120.500 is z=-0.050", true, true, 150.0, 120.5},
        {"probe at -5.500,-10.250 is z=0.000", true, true, -5.5, -10.25},
        // Snapmaker U1 Klipper labels the coordinates.
        {"probe at x: 181.474, y: 55.048 is z=-0.214167", true, true, 181.474, 55.048},
        {"Probing point 5/25", false, false, 0, 0},
        {"ok", false, false, 0, 0},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        CHECK(helix::is_probe_result_line(row.line) == row.result);
        const auto p = helix::parse_probe_position(row.line);
        REQUIRE(p.has_value() == row.has_position);
        if (p) {
            CHECK(p->x == Catch::Approx(row.x));
            CHECK(p->y == Catch::Approx(row.y));
        }
    }
    CHECK_FALSE(helix::parse_probe_position("probe at is z=0").has_value());
}

// Stock Klipper's adaptive bed_mesh signal.
TEST_CASE("parse_adapted_probe_count extracts N*M and nothing else",
          "[bed_mesh_collector][adapted]") {
    struct Row {
        const char* line;
        int count; // 0: rejected
    };
    const Row rows[] = {
        {"Adapted probe count: 4,4", 16},
        {"// Adapted probe count: (7,7)", 49}, // bed_mesh.py
        {"// Adapted probe count: 5,4.", 20},  // KAMP's verbose macro
        {"Adapted probe count: 6 , 6", 36},
        {"Probing point 5/25", 0},
        {"// bed_mesh: generated points", 0},
        {"Mesh X,Y: 10,10", 0},
        {"Adapted probe count: 0,4", 0},
        {"Adapted probe count: 4,0", 0},
        {"", 0},
    };
    for (const Row& row : rows) {
        INFO(row.line);
        const auto n = helix::parse_adapted_probe_count(row.line);
        REQUIRE(n.has_value() == (row.count != 0));
        if (n) {
            CHECK(*n == row.count);
        }
    }
}

// The counter is fed real Klipper lines, one per probe sample (#1224).

namespace {

/// Render the line Klipper actually emits for one probe sample.
std::string probe_line(double x, double y, double z = -0.031) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "// probe at %.3f,%.3f is z=%.6f", x, y, z);
    return buf;
}

/// Points counted over a full grid sweep. @p configured_samples is what the counter was
/// told (1 models an unrecognized probe section); @p actual_samples is what the firmware
/// emits per point.
int sweep_grid(int grid_rows, int grid_cols, int actual_samples, int configured_samples = 1,
               double x_spacing = 46.1, double y_spacing = 41.62) {
    helix::ProbePointCounter counter(configured_samples);
    for (int r = 0; r < grid_rows; ++r) {
        for (int c = 0; c < grid_cols; ++c) {
            const double x = 43.173 + c * x_spacing;
            const double y = 55.048 + r * y_spacing;
            for (int s = 0; s < actual_samples; ++s) {
                counter.feed(probe_line(x, y));
            }
        }
    }
    return counter.points();
}

} // namespace

TEST_CASE("Sample dedupe survives an unknown probe section at any sample count",
          "[bed_mesh_collector][dedupe][1224]") {
    // Positional dedupe needs no configuration at all, which is the whole point:
    // the set of probe section names across firmware forks is open-ended.
    REQUIRE(sweep_grid(5, 5, 3, /*configured_samples=*/1) == 25);
    REQUIRE(sweep_grid(3, 3, 5, /*configured_samples=*/1) == 9);
}

TEST_CASE("Sample dedupe: tolerance retries at one point do not inflate the count",
          "[bed_mesh_collector][dedupe][1224]") {
    // samples_tolerance_retries re-probes the SAME point an unpredictable number
    // of times. A fixed divisor cannot model that; position dedupe absorbs it.
    helix::ProbePointCounter counter(2);
    for (int i = 0; i < 7; ++i) { // 7 samples at one point — not a multiple of 2
        counter.feed(probe_line(100.0, 100.0));
    }
    REQUIRE(counter.points() == 1);
    counter.feed(probe_line(150.0, 100.0));
    REQUIRE(counter.points() == 2);
}

TEST_CASE("Sample dedupe: tolerance distinguishes adjacent grid points",
          "[bed_mesh_collector][dedupe]") {
    // Neighboring probe positions 1mm apart must NOT collapse. Tolerance is
    // 0.05mm — repeated samples differ by exactly 0, real grid moves by mm.
    REQUIRE(sweep_grid(2, 2, 2, /*configured_samples=*/1, 1.0, 1.0) == 4);
}

TEST_CASE("ProbePointCounter reports the U1 'x:'/'y:' prefixed form",
          "[bed_mesh_collector][dedupe][1224]") {
    helix::ProbePointCounter counter(1);
    REQUIRE(counter.feed("// probe at x: 181.474, y: 55.048 is z=-0.031") == 1);
    REQUIRE(counter.feed("// probe at x: 181.474, y: 55.048 is z=-0.029") == 1);
    REQUIRE(counter.feed("// probe at x: 227.574, y: 55.048 is z=-0.030") == 2);
}

TEST_CASE("ProbePointCounter ignores lines that are not probe results",
          "[bed_mesh_collector][dedupe][1224]") {
    helix::ProbePointCounter counter(1);
    REQUIRE_FALSE(counter.feed("// Klipper state: Ready").has_value());
    REQUIRE_FALSE(counter.feed("Probing point 3/25").has_value());
    REQUIRE_FALSE(counter.feed("").has_value());
    REQUIRE(counter.points() == 0);
}

TEST_CASE("ProbePointCounter falls back to the divisor when coordinates do not parse",
          "[bed_mesh_collector][dedupe][1224]") {
    // A probe result line whose coordinates are unreadable still has to advance
    // progress; the configured sample count is the only signal left.
    helix::ProbePointCounter counter(2);
    const std::string bad = "// probe at nan,nan is z=-0.031";
    REQUIRE(counter.feed(bad) == 1); // ceil(1/2)
    REQUIRE(counter.feed(bad) == 1); // ceil(2/2)
    REQUIRE(counter.feed(bad) == 2); // ceil(3/2)
}

TEST_CASE("ProbePointCounter never counts backwards", "[bed_mesh_collector][dedupe][1224]") {
    // A malformed line landing mid-sweep must not drag a positional count down
    // to the divisor's smaller estimate — progress readouts only move forward.
    helix::ProbePointCounter counter(4);
    counter.feed(probe_line(10.0, 10.0));
    counter.feed(probe_line(20.0, 10.0));
    counter.feed(probe_line(30.0, 10.0));
    REQUIRE(counter.points() == 3);
    counter.feed("// probe at nan,nan is z=-0.031"); // ceil(4/4) = 1
    REQUIRE(counter.points() == 3);
}

TEST_CASE("Adjacent grid points stay distinct at the widened tolerance",
          "[bed_mesh_collector][dedupe]") {
    // The tolerance has to absorb 0.5mm of re-probe jitter without merging real
    // neighbors. The tightest mesh spacing any firmware ships is millimetres.
    helix::ProbePointCounter counter(1);
    counter.feed(probe_line(100.0, 100.0));
    counter.feed(probe_line(101.0, 100.0));
    counter.feed(probe_line(100.0, 101.0));
    REQUIRE(counter.points() == 3);
}

// The K2 Plus emits two "probe at" lines per touch (raw and z_compensation-adjusted Z),
// trims its adaptive sweep so five Y=5 cells of the 9x9 grid are never probed, and closes
// with eight G29_RE_CHECK rounds of +/-0.25mm offsets around two corners already probed.
static std::vector<std::pair<double, double>> k2_adaptive_grid() {
    const double xs[] = {5.0, 47.5, 90.0, 132.5, 175.0, 217.5, 260.0, 302.5, 345.0};
    const double ys[] = {5.0, 47.5, 90.0, 132.5, 175.0, 217.5, 260.0, 302.5};
    std::vector<std::pair<double, double>> grid;
    for (double x : xs) {
        for (double y : ys) {
            // The five Y=5 cells past mid-bed fall outside the print area and
            // were never touched on the captured run.
            if (y == 5.0 && x > 132.5) {
                continue;
            }
            grid.push_back({x, y});
        }
    }
    return grid;
}

/// Both lines Klipper emits for one K2 probe touch.
static void feed_k2_touch(helix::ProbePointCounter& counter, double x, double y) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "// probe at %.3f,%.3f is z=-0.647500 z_compensation=0.050000",
                  x, y);
    counter.feed(buf);
    std::snprintf(buf, sizeof(buf), "// probe at %.3f,%.3f is z=-0.597500", x, y);
    counter.feed(buf);
}

TEST_CASE("K2 Plus adaptive mesh replay counts the grid, not the sample lines",
          "[bed_mesh_collector][dedupe][k2]") {
    constexpr int kRecheckRounds = 8;
    constexpr int kRecheckCorners = 2;
    constexpr int kQuadrantOffsets = 4;
    constexpr int kLinesPerTouch = 2;

    const auto grid = k2_adaptive_grid();
    helix::ProbePointCounter counter(1);

    for (const auto& [x, y] : grid) {
        feed_k2_touch(counter, x, y);
    }
    const int after_sweep = counter.points();

    // Eight G29_RE_CHECK rounds over two corners the sweep already covered.
    for (int round = 0; round < kRecheckRounds; ++round) {
        for (double dx : {-0.25, 0.25}) {
            for (double dy : {-0.25, 0.25}) {
                feed_k2_touch(counter, 345.0 + dx, 47.5 + dy);
                feed_k2_touch(counter, 345.0 + dx, 302.5 + dy);
            }
        }
    }

    // The sweep itself must collapse two lines per touch down to one point...
    REQUIRE(after_sweep == static_cast<int>(grid.size()));
    // ...and the re-check rounds must add nothing, having touched no new point.
    REQUIRE(counter.points() == static_cast<int>(grid.size()));

    // Guard the premise. Spelling out the lines fed keeps the two quantities
    // visibly different, so a counter that regressed to counting lines — or to
    // any fixed divisor of them — cannot coincidentally land on the grid size.
    const int touches =
        static_cast<int>(grid.size()) + kRecheckRounds * kRecheckCorners * kQuadrantOffsets;
    REQUIRE(counter.sample_lines() == touches * kLinesPerTouch);
    REQUIRE(counter.sample_lines() > counter.points() * 3);
}

// A PROBE command's samples end in "Result is z=" and are not mesh points.

namespace {

/// Resolve tests/fixtures/ from __FILE__ so the test does not depend on cwd.
std::string fixture_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    if (pos != std::string::npos) {
        return src.substr(0, pos) + "/tests/fixtures/";
    }
    return "tests/fixtures/";
}

/// Console lines, in order, from a real COSMOS (Kalico) BED_MESH_CALIBRATE on an
/// Elegoo Centauri Carbon: three LOADCELL_Z_HOME probes, the 9x9 mesh, completion,
/// and the probe CALIBRATE_Z_OFFSET runs afterwards at the bed centre.
std::vector<std::string> cc1_cosmos_mesh_console() {
    const std::string path = fixture_dir() + "cc1_cosmos_bed_mesh_console.txt";
    INFO("reading " << path);
    std::ifstream in(path);
    REQUIRE(in.good());
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) {
            lines.push_back(line);
        }
    }
    return lines;
}

bool is_standalone_result(const std::string& line) {
    return line.find("Result is z=") != std::string::npos;
}

bool is_probe_sample(const std::string& line) {
    return helix::is_probe_result_line(line);
}

} // namespace

TEST_CASE("CC1 COSMOS mesh replay counts the 81 mesh points, not the standalone probes",
          "[bed_mesh_collector][dedupe][cc1]") {
    const auto lines = cc1_cosmos_mesh_console();

    // Locate the mesh without the counter: the probe lines between the last
    // standalone Result before completion and the completion line itself.
    const auto complete = std::find_if(lines.begin(), lines.end(), [](const std::string& l) {
        return l.find("Mesh Bed Leveling Complete") != std::string::npos;
    });
    REQUIRE(complete != lines.end());
    const auto last_result =
        std::find_if(std::make_reverse_iterator(complete), lines.rend(), is_standalone_result);
    REQUIRE(last_result != lines.rend());
    const auto mesh_begin = last_result.base();
    REQUIRE(std::count_if(mesh_begin, complete, is_probe_sample) == 81);
    REQUIRE(std::count_if(lines.begin(), mesh_begin, is_standalone_result) == 3);
    REQUIRE(std::count_if(complete, lines.end(), is_standalone_result) == 1);

    // The standalone probes touch one spot no mesh point does and one that a
    // mesh point also does, so counting every distinct position reads 82.
    std::vector<helix::ProbePosition> distinct;
    for (const auto& line : lines) {
        if (auto p = helix::parse_probe_position(line)) {
            const bool seen = std::any_of(distinct.begin(), distinct.end(), [&](const auto& q) {
                return std::fabs(p->x - q.x) <= helix::kProbePositionToleranceMm &&
                       std::fabs(p->y - q.y) <= helix::kProbePositionToleranceMm;
            });
            if (!seen) {
                distinct.push_back(*p);
            }
        }
    }
    REQUIRE(distinct.size() == 82);

    helix::ProbePointCounter counter(1);
    std::optional<int> at_first_mesh_point;
    std::optional<int> at_last_mesh_point;
    int highest = 0;
    for (auto it = lines.begin(); it != lines.end(); ++it) {
        const auto reported = counter.feed(*it);
        if (reported) {
            highest = std::max(highest, *reported);
        }
        if (it >= mesh_begin && it < complete && is_probe_sample(*it)) {
            if (!at_first_mesh_point) {
                at_first_mesh_point = reported;
            }
            at_last_mesh_point = reported;
        }
    }

    REQUIRE(at_first_mesh_point.has_value());
    REQUIRE(at_last_mesh_point.has_value());
    CHECK(*at_first_mesh_point == 1);
    CHECK(*at_last_mesh_point == 81);
    CHECK(highest <= 81);
    // The Z-offset probe after completion lands on the centre mesh point, and
    // discarding it must not take that point with it.
    CHECK(counter.points() == 81);
}

TEST_CASE("A standalone probe over an existing mesh point leaves that point counted",
          "[bed_mesh_collector][dedupe][cc1]") {
    helix::ProbePointCounter counter(1);
    counter.feed(probe_line(98.5, 128.0));
    counter.feed(probe_line(128.0, 128.0));
    counter.feed(probe_line(157.5, 128.0));
    REQUIRE(counter.points() == 3);

    for (int s = 0; s < 3; ++s) {
        counter.feed(probe_line(128.0, 128.0));
    }
    counter.feed("// Result is z=-0.108591");
    CHECK(counter.points() == 3);
    CHECK(counter.feed(probe_line(187.0, 128.0)) == 4);
}

TEST_CASE("A Result that follows no probe of its own discards nothing",
          "[bed_mesh_collector][dedupe][cc1]") {
    SECTION("before any probe") {
        helix::ProbePointCounter counter(1);
        CHECK_FALSE(counter.feed("// Result is z=0.075980").has_value());
        CHECK(counter.points() == 0);
        CHECK(counter.feed(probe_line(10.0, 10.0)) == 1);
    }

    SECTION("twice in a row") {
        helix::ProbePointCounter counter(1);
        counter.feed(probe_line(10.0, 10.0));
        counter.feed(probe_line(128.0, 128.0));
        counter.feed("// Result is z=0.1");
        REQUIRE(counter.points() == 1);
        counter.feed("// Result is z=0.1");
        CHECK(counter.points() == 1);
    }

    SECTION("after samples whose coordinates do not parse") {
        // Nothing says where such samples were, so there is no group to take back,
        // and the mesh point before them must survive.
        helix::ProbePointCounter counter(1);
        counter.feed(probe_line(10.0, 10.0));
        REQUIRE(counter.feed("// probe at somewhere is z=0.100000") == 2);
        counter.feed("// Result is z=0.1");
        CHECK(counter.points() == 2);
    }
}

TEST_CASE("ProbePointCounter reset clears the counts, the history and any open probe",
          "[bed_mesh_collector][dedupe][cc1]") {
    helix::ProbePointCounter counter(1);
    counter.feed(probe_line(10.0, 10.0));
    counter.feed(probe_line(20.0, 10.0));
    REQUIRE(counter.points() == 2);
    REQUIRE(counter.sample_lines() == 2);
    counter.reset();
    REQUIRE(counter.points() == 0);
    REQUIRE(counter.sample_lines() == 0);

    // A position seen before the reset counts again.
    CHECK(counter.feed(probe_line(20.0, 10.0)) == 1);
    counter.feed(probe_line(30.0, 30.0));
    // The Result belongs to the run at (30,30) only.
    counter.feed("// Result is z=0.1");
    CHECK(counter.points() == 1);
}
