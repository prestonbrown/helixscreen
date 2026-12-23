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

TEST_CASE("Sample dedupe: tolerance distinguishes adjacent grid points",
          "[bed_mesh_collector][dedupe]") {
    // Neighboring probe positions 1mm apart must NOT collapse. Tolerance is
    // 0.05mm — repeated samples differ by exactly 0, real grid moves by mm.
    REQUIRE(sweep_grid(2, 2, 2, /*configured_samples=*/1, 1.0, 1.0) == 4);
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
