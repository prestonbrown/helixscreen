// SPDX-License-Identifier: GPL-3.0-or-later

#include "max_flow_test.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The user saves the number on a patch as what their hotend melts, so the patch has to have
// been printed at it, on the bed, with the printer's own limits left as they were. A print stopped
// once the extruder gives up holds every patch below that one. The picked filament has to be the
// one that prints.
TEST_CASE("Max flow test: each patch prints at its label, on the bed", "[max_flow][calibration]") {
    const float nozzle = GENERATE(0.4f, 0.6f);
    const float side = GENERATE(120.0f, 220.0f);
    flow_test::PrintParams p;
    p.nozzle_temp = 220;
    p.nozzle_diameter_mm = nozzle;
    p.area = {0.0f, side, 0.0f, side};
    p.max_accel_mm_s2 = 20000.0;
    p.safe_flow_mm3_s = 6.0;
    p.filament_tool = 2;
    const auto flows = flow_test::flows_over(flow_test::range_around(12.0, false));
    REQUIRE(flows.size() == static_cast<size_t>(flow_test::kPatches));
    const auto patches = flow_test::layout(p, flows);
    REQUIRE(patches);

    std::map<std::string, double> slowest;
    std::map<std::string, double> fastest;
    std::string patch;
    std::vector<std::string> printed;
    std::string last_accel;
    double x = 0.0, y = 0.0, f = 0.0;
    bool inside = true;
    bool changed_filament = false;
    bool extruded_before_change = false;
    bool touched_advance = false;
    std::istringstream in(flow_test::generate_gcode(p, *patches));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("; patch ", 0) == 0) {
            const auto at = line.find(": ") + 2;
            patch = line.substr(at, line.find(" mm3/s") - at);
            printed.push_back(patch);
        } else if (line.rfind("; label ", 0) == 0) {
            patch.clear();
        } else if (line.rfind("SET_VELOCITY_LIMIT", 0) == 0) {
            last_accel = line;
        }
        changed_filament |= line == "T2";
        touched_advance |= line.find("PRESSURE_ADVANCE") != std::string::npos;
        if (line.rfind("G1 ", 0) != 0) {
            continue;
        }
        double nx = x, ny = y, e = 0.0;
        std::istringstream words(line);
        for (std::string w; words >> w;) {
            const double v = std::atof(w.c_str() + 1);
            switch (w[0]) {
            case 'X':
                nx = v;
                break;
            case 'Y':
                ny = v;
                break;
            case 'E':
                e = v;
                break;
            case 'F':
                f = v;
                break;
            default:
                break;
            }
        }
        extruded_before_change |= e > 0.0 && !changed_filament;
        const double length = std::hypot(nx - x, ny - y);
        x = nx;
        y = ny;
        inside = inside && x >= 0.0 && x <= side && y >= 0.0 && y <= side;
        if (e > 0.0 && length > 10.0 && !patch.empty()) {
            const double flow = e * M_PI * 1.75 * 1.75 / 4.0 * (f / 60.0) / length;
            slowest[patch] = slowest.count(patch) ? std::min(slowest[patch], flow) : flow;
            fastest[patch] = std::max(fastest[patch], flow);
        }
    }
    REQUIRE(printed.size() == flows.size());
    for (size_t i = 0; i < flows.size(); ++i) {
        const std::string label = flow_test::flow_text(flows[i]);
        INFO("patch " << label);
        CHECK(fastest[label] == Catch::Approx(flows[i]).epsilon(0.01));
        CHECK(slowest[label] == Catch::Approx(flows[i]).epsilon(0.01));
        CHECK(printed[i] == label);
    }
    CHECK(inside);
    CHECK(changed_filament);
    CHECK_FALSE(extruded_before_change);
    CHECK_FALSE(touched_advance);
    CHECK(last_accel == "SET_VELOCITY_LIMIT ACCEL=20000");
}
