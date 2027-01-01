// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_pattern_test.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The user saves the number at a V as their filament's pressure advance, so that V has to print
// with it on every layer, at the pace their own walls do, and the printer has to end with the
// pressure advance and the acceleration it had.
TEST_CASE("Pressure advance test: each V prints at its value, and the printer's own comes back",
          "[pa_pattern][calibration]") {
    const float nozzle = GENERATE(0.4f, 0.6f);
    tuning::GeneratedPrint p;
    p.nozzle_diameter_mm = nozzle;
    const float side = GENERATE(120.0f, 220.0f);
    p.area = {0.0f, side, 0.0f, side};
    p.heater = "extruder1";
    p.outer_wall_mm_s = 300.0;
    p.outer_wall_accel_mm_s2 = 7500.0;
    p.max_accel_mm_s2 = 20000.0;
    p.max_velocity_mm_s = 500.0;
    p.max_flow_mm3_s = 20.0;
    p.pressure_advance = 0.036;
    const auto values = pa_pattern::values_over({0.025, 0.075});
    REQUIRE(values.size() == 21);
    REQUIRE(pa_pattern::plan(p, values));

    std::map<int, int> walls; // laid with the V's own value, by V
    int stray = 0;
    bool inside = true;
    double fastest_flow = 0.0;
    double k = -1.0, x = 0.0, y = 0.0, f = 0.0;
    std::string last_accel;
    std::istringstream in(pa_pattern::generate_gcode(p, values));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("SET_PRESSURE_ADVANCE EXTRUDER=extruder1 ADVANCE=", 0) == 0) {
            k = std::atof(line.c_str() + line.rfind('=') + 1);
        } else if (line.rfind("SET_VELOCITY_LIMIT", 0) == 0) {
            last_accel = line;
        }
        if (line.rfind("G1 ", 0) != 0) {
            continue;
        }
        double nx = x, ny = y, e = 0.0;
        std::istringstream words(line);
        for (std::string w; words >> w;) {
            const double v = std::atof(w.c_str() + 1);
            nx = w[0] == 'X' ? v : nx;
            ny = w[0] == 'Y' ? v : ny;
            e = w[0] == 'E' ? v : e;
            f = w[0] == 'F' ? v / 60.0 : f;
        }
        const double length = std::hypot(nx - x, ny - y);
        if (e > 0.0 && length > 0.0) {
            inside &= std::min({x, y, nx, ny}) > 0.0 && std::max({x, y, nx, ny}) < side;
            fastest_flow = std::max(fastest_flow, e / length * f * M_PI * 1.75 * 1.75 / 4.0);
        }
        // An arm: at 45 degrees and far longer than any stroke of a number.
        if (e > 0.0 && std::fabs(std::fabs(nx - x) - std::fabs(ny - y)) < 0.01 && length > 10.0) {
            const auto at = pa_pattern::layout(p, values.size());
            const double foot = std::min(nx, x) - at->first_x;
            const int v = static_cast<int>(foot / at->step_x + 1e-3);
            const bool own = v < 21 && std::fabs(values[static_cast<size_t>(v)] - k) < 1e-6;
            own ? ++walls[v] : ++stray;
        }
        x = nx;
        y = ny;
    }
    CHECK(walls.size() == values.size());
    CHECK(std::all_of(walls.begin(), walls.end(),
                      [](const auto& w) { return w.second == 4 * 3 * 2; }));
    CHECK(stray == 0);
    CHECK(inside);
    CHECK(fastest_flow > 18.0);
    CHECK(fastest_flow < 20.1);
    CHECK(k == Catch::Approx(0.036));
    CHECK(last_accel == "SET_VELOCITY_LIMIT ACCEL=20000");
}
