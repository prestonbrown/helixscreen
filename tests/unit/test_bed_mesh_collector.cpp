// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The bed mesh console parsers and ProbePointCounter.

#include "../../include/bed_dimensions.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/printer_state_test_access.h"
#include "bed_mesh_calibration_plan.h"
#include "bed_mesh_probe_parser.h"
#include "bed_mesh_probe_temp.h"
#include "bed_mesh_profile_name.h"
#include "moonraker_api_mock.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h"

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
    counter.feed("// Result: at 30.000,30.000 estimate contact at z=0.1");
    CHECK(counter.points() == 1);
}

using namespace helix;

TEST_CASE("bed_dimensions follows the build volume, else 235x235", "[bed_dimensions]") {
    struct Row {
        const char* name;
        float x_min, x_max, y_min, y_max;
        float w, h, origin_x, origin_y;
    };
    const Row rows[] = {
        // Not yet populated: a zero-width bed would give BedCoordMapper a zero scale.
        {"degenerate", 0, 0, 0, 0, 235, 235, 0, 0},
        {"populated", 0, 350, 0, 350, 350, 350, 0, 0},
        {"delta", -100, 100, -100, 100, 200, 200, -100, -100},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto d =
            helix::bed_dimensions_from_volume(row.x_min, row.x_max, row.y_min, row.y_max);
        CHECK(d.w_mm == Catch::Approx(row.w));
        CHECK(d.h_mm == Catch::Approx(row.h));
        CHECK(d.origin_x == Catch::Approx(row.origin_x));
        CHECK(d.origin_y == Catch::Approx(row.origin_y));
    }
    const auto none = helix::bed_dimensions(nullptr, nullptr);
    CHECK(none.w_mm == Catch::Approx(235.0f));
    CHECK(none.h_mm == Catch::Approx(235.0f));
    CHECK(none.origin_x == Catch::Approx(0.0f));
}

// A bed that really measures 235x235 with a non-zero origin is API data, though its
// size equals the fallback's.
TEST_CASE("bed_dimensions preserves origin for a coincidentally-235mm bed", "[bed_dimensions]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    BuildVolume vol;
    vol.x_min = -5.0f;
    vol.x_max = 230.0f;
    vol.y_min = -5.0f;
    vol.y_max = 230.0f;
    helix::writable_hardware(api).set_build_volume(vol);

    helix::BedDimensions d = helix::bed_dimensions(&api, nullptr);
    REQUIRE(d.w_mm == Catch::Approx(235.0f));
    REQUIRE(d.h_mm == Catch::Approx(235.0f));
    REQUIRE(d.origin_x == Catch::Approx(-5.0f));
    REQUIRE(d.origin_y == Catch::Approx(-5.0f));
}

TEST_CASE("bed_dimensions reports a delta's bed as round", "[bed_dimensions][bed_grid]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    BuildVolume vol;
    vol.x_min = -100.0f;
    vol.x_max = 100.0f;
    vol.y_min = -100.0f;
    vol.y_max = 100.0f;
    helix::writable_hardware(api).set_build_volume(vol);

    helix::writable_hardware(api).set_kinematics("corexy");
    CHECK_FALSE(helix::bed_dimensions(&api, nullptr).circular);
    helix::writable_hardware(api).set_kinematics("delta");
    CHECK(helix::bed_dimensions(&api, nullptr).circular);
    // No api: no kinematics to go on.
    CHECK_FALSE(helix::bed_dimensions(nullptr, nullptr).circular);
}

// The bed temperature an in-app mesh calibration probes at. Inputs are decidegrees, the
// unit PrinterState's bed subjects hold.

using helix::bed_mesh::kDefaultProbeBedTempC;
using helix::bed_mesh::probe_bed_temp_c;

TEST_CASE("probe bed temp: the target, a hotter bed, or 60", "[bed_mesh][probe_temp]") {
    CHECK(kDefaultProbeBedTempC == 60);
    struct Row {
        int target_deci, current_deci, probe_c;
    };
    const Row rows[] = {
        {1050, 240, 105}, // a set target wins
        {450, 200, 45},   // even below the default
        {1059, 240, 105}, // whole degrees, never above what was asked
        // The heat-and-wait also waits for cooling, so a hotter bed is probed as it is.
        {600, 1000, 100},
        {700, 950, 95},
        {450, 605, 60},
        {1050, 950, 105},
        // Heater off, bed warm from a print: floored so the wait is satisfied at once.
        {0, 952, 95},
        {0, 619, 61},
        // "Above 60" is strict.
        {0, 240, 60},
        {0, 609, 60},
        {0, 0, 60},
        // Neither a negative nor a fraction of a degree is a set target, and a
        // disconnected thermistor can read far below zero.
        {-10, 240, 60},
        {5, 240, 60},
        {0, -2730, 60},
    };
    for (const Row& row : rows) {
        CAPTURE(row.target_deci, row.current_deci);
        CHECK(probe_bed_temp_c(row.target_deci, row.current_deci) == row.probe_c);
    }
}

// The name check the calibrate, save and rename dialogs share (#1360): an empty field
// must never mean "default".

using helix::ui::bed_mesh::check_profile_name;
using helix::ui::bed_mesh::ProfileNameVerdict;

namespace {
const std::vector<std::string> kStored = {"default", "cold", "PEI Sheet"};
}

TEST_CASE("A name holding a character Klipper cuts a command at is unusable",
          "[bed_mesh][profile_name]") {
    // Klipper ends a gcode line at ';' before any quoting is read, and a line
    // break starts another command, so neither can reach it inside a name.
    for (const char* raw : {"cold;hot", ";", "a\nb", "a\rb"}) {
        const auto check = check_profile_name(raw, kStored);
        INFO("raw = '" << raw << "'");
        CHECK(check.verdict == ProfileNameVerdict::Unusable);
    }
    // Quoting carries these, so they are ordinary names.
    for (const char* raw : {"PEI Sheet", "a#b", "say \"hi\"", "it's"}) {
        const auto check = check_profile_name(raw, kStored);
        INFO("raw = '" << raw << "'");
        CHECK(check.verdict != ProfileNameVerdict::Unusable);
    }
}

// Where each bed mesh calibration tier stores a mesh the user named before
// probing, and what has to be copied once it finishes.

using helix::bed_mesh::gcode_param_value;
using helix::bed_mesh::is_profile_save_refusal;
using helix::bed_mesh::plan_calibration;

TEST_CASE("calibration plan: the command, the profile it writes and the copy owed",
          "[bed_mesh][calibration_plan][cc1]") {
    PrinterDetector::reload();
    const std::string cc1 = PrinterDetector::get_bed_mesh_calibrate_gcode("Elegoo Centauri Carbon");
    const bool cc1_prepares = PrinterDetector::get_bed_mesh_self_prepares("Elegoo Centauri Carbon");
    REQUIRE_FALSE(cc1.empty());
    REQUIRE(cc1_prepares);

    constexpr const char* kTemplate = "BED_MESH_CALIBRATE{profile_arg} BED_TEMP={bed_temp}";
    constexpr const char* kSequence = "CLEAN_NOZZLE\nBED_MESH_CALIBRATE";
    struct Row {
        const char* name;
        std::string detected, configured, shipped;
        bool self_prepares;
        const char* profile;
        int bed_temp;
        const char* command; // nullptr: not the point of the row
        const char* writes;
        const char* copy_to;
        const char* final_profile;
    };
    const Row rows[] = {
        // Klipper writes default itself when no profile is named.
        {"own, default", "", "", "", false, "default", 60, "BED_MESH_CALIBRATE", "default", "",
         "default"},
        {"own, named", "", "", "", false, "cold", 60, "BED_MESH_CALIBRATE PROFILE=cold", "cold", "",
         "cold"},
        {"own, name with a space", "", "", "", false, "PEI Sheet", 60,
         "BED_MESH_CALIBRATE PROFILE=\"PEI Sheet\"", "PEI Sheet", "", "PEI Sheet"},
        {"detected", "BED_MESH_CALIBRATE", "", "", false, "cold", 60,
         "BED_MESH_CALIBRATE PROFILE=cold", "cold", "", "cold"},
        {"configured with arguments, any case", "", "bed_mesh_calibrate ADAPTIVE=1", "", false,
         "cold", 60, "bed_mesh_calibrate ADAPTIVE=1 PROFILE=cold", "cold", "", "cold"},
        {"configured with a quoted PROFILE", "",
         "BED_MESH_CALIBRATE PROFILE=\"PEI Sheet\" ADAPTIVE=1", "", false, "cold", 60, nullptr,
         "PEI Sheet", "cold", "cold"},
        {"single quoted", "", "BED_MESH_CALIBRATE PROFILE='a b'", "", false, "cold", 60, nullptr,
         "a b", "cold", "cold"},
        {"escaped quotes", "", "BED_MESH_CALIBRATE PROFILE=\"say \\\"hi\\\"\"", "", false, "cold",
         60, nullptr, "say \"hi\"", "cold", "cold"},
        {"a PROFILE of its own", "", "BED_MESH_CALIBRATE PROFILE=pei", "", false, "cold", 60,
         "BED_MESH_CALIBRATE PROFILE=pei", "pei", "cold", "cold"},
        // Klipper refuses BED_MESH_PROFILE SAVE=default.
        {"never copied into default", "", "BED_MESH_CALIBRATE PROFILE=pei", "", false, "default",
         60, nullptr, "pei", "", "pei"},
        {"G29", "G29", "", "", false, "cold", 60, "G29", "default", "cold", "cold"},
        {"G29, default", "G29", "", "", false, "default", 60, "G29", "default", "", "default"},
        {"shipped without a placeholder", "", "", kSequence, true, "cold", 60, kSequence, "default",
         "cold", "cold"},
        {"shipped, not self preparing", "", "", kTemplate, false, "default", 60,
         "BED_MESH_CALIBRATE BED_TEMP=60", "default", "", "default"},
        {"CC1, default", "", "", cc1, cc1_prepares, "default", 60, "BED_MESH_CALIBRATE BED_TEMP=60",
         "default", "", "default"},
        {"CC1, named", "", "", cc1, cc1_prepares, "cold", 95,
         "BED_MESH_CALIBRATE PROFILE=cold BED_TEMP=95", "cold", "", "cold"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        StandardMacroInfo slot;
        slot.detected_macro = row.detected;
        slot.configured_macro = row.configured;
        slot.shipped_macro = row.shipped;
        slot.shipped_self_prepares = row.self_prepares;
        // The conditional HELIX fallback is never what a calibration sends.
        slot.fallback_macro = "HELIX_BED_MESH_IF_NEEDED";

        const auto plan = plan_calibration(slot, row.profile, row.bed_temp);
        if (row.command) {
            CHECK(plan.command == row.command);
        }
        CHECK(plan.writes_profile == row.writes);
        CHECK(plan.copy_to == row.copy_to);
        CHECK(plan.final_profile() == row.final_profile);
        CHECK(plan.shipped == !row.shipped.empty());
        CHECK(plan.self_prepares == row.self_prepares);
    }
}

TEST_CASE("gcode_param_value quotes only what Klipper would split",
          "[bed_mesh][calibration_plan]") {
    CHECK(gcode_param_value("cold") == "cold");
    CHECK(gcode_param_value("PEI Sheet") == "\"PEI Sheet\"");
    CHECK(gcode_param_value("a#b") == "\"a#b\"");
    CHECK(gcode_param_value("say \"hi\"") == "\"say \\\"hi\\\"\"");
}

TEST_CASE("profile save refusals are recognised in the firmware's own words",
          "[bed_mesh][calibration_plan]") {
    // Klipper's bed_mesh.py, as notify_gcode_response delivers it.
    CHECK(is_profile_save_refusal(
        "// Unable to save to profile [cold], the bed has not been probed"));
    CHECK(is_profile_save_refusal(
        "// Profile 'default' is reserved, please choose another profile name."));
    CHECK_FALSE(is_profile_save_refusal("// Bed Mesh state has been saved to profile [cold]"));
    CHECK_FALSE(is_profile_save_refusal("// Mesh Bed Leveling Complete"));
}
