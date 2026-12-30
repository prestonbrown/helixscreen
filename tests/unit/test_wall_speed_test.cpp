// SPDX-License-Identifier: GPL-3.0-or-later

#include "wall_speed_test.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// The number on a band ends up as the outer wall speed of a slicer profile, so the band has to have
// been printed at it: on the bed, within the filament's flow limit, reached on every side, with the
// printer's own limits left as they were. The picked filament has to be the one that prints.
TEST_CASE("Wall speed test: each band's outer wall prints at its label, on the bed",
          "[wall_speed][calibration]") {
    const float side = GENERATE(120.0f, 235.0f);
    const double max_flow = GENERATE(8.0, 21.0);
    tuning::GeneratedPrint p;
    p.nozzle_temp = 250;
    p.area = {0.0f, side, 0.0f, side};
    p.max_flow_mm3_s = max_flow;
    p.safe_flow_mm3_s = std::min(8.0, max_flow);
    p.max_accel_mm_s2 = 20000.0;
    p.max_velocity_mm_s = 400.0;
    p.filament_tool = 2;
    const auto speeds = wall_test::speeds_over(
        wall_test::clamped(wall_test::kDefaultRange, wall_test::speed_ceiling(p).speed));
    REQUIRE(speeds.size() == static_cast<size_t>(wall_test::kBands));
    REQUIRE(wall_test::plan(p, speeds));

    std::vector<double> bands;
    std::map<double, double> slowest;
    std::map<double, double> fastest;
    std::string last_accel;
    double band = 0.0;
    double x = 0.0, y = 0.0, f = 0.0;
    double most_flow = 0.0;
    double accel = 0.0;
    double lowest_reach = 1e9;
    bool outer = false;
    bool inside = true;
    bool changed_filament = false;
    bool extruded_before_change = false;
    bool touched_advance = false;
    std::istringstream in(wall_test::generate_gcode(p, speeds));
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("; band ", 0) == 0) {
            band = std::atof(line.c_str() + line.find(": ") + 2);
            if (bands.empty() || bands.back() != band) {
                bands.push_back(band);
            }
        } else if (line.rfind(";TYPE:", 0) == 0) {
            outer = line == ";TYPE:Outer wall";
        } else if (line.rfind("SET_VELOCITY_LIMIT ACCEL=", 0) == 0) {
            last_accel = line;
            accel = std::atof(line.c_str() + 25);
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
        if (e <= 0.0 || length < 1.0) {
            continue;
        }
        most_flow = std::max(most_flow, e * M_PI * 1.75 * 1.75 / 4.0 * (f / 60.0) / length);
        if (outer && band > 0.0) {
            const double v = f / 60.0;
            slowest[band] = slowest.count(band) ? std::min(slowest[band], v) : v;
            fastest[band] = std::max(fastest[band], v);
            if (length > 20.0) {
                // From a stop to a stop, half of the side at speed (minimum_cruise_ratio).
                lowest_reach = std::min(lowest_reach, std::sqrt(accel * length / 2.0) - v);
            }
        }
    }
    CHECK(bands == speeds);
    for (const double v : speeds) {
        INFO("band " << v);
        CHECK(slowest[v] == Catch::Approx(v).epsilon(0.001));
        CHECK(fastest[v] == Catch::Approx(v).epsilon(0.001));
    }
    CHECK(most_flow <= max_flow * 1.005);
    CHECK(lowest_reach >= 0.0);
    CHECK(inside);
    CHECK(changed_filament);
    CHECK_FALSE(extruded_before_change);
    CHECK_FALSE(touched_advance);
    CHECK(last_accel == "SET_VELOCITY_LIMIT ACCEL=20000");

    // A speed the filament cannot melt never prints under its label.
    auto too_fast = speeds;
    too_fast.back() = wall_test::speed_ceiling(p).speed + 5.0;
    CHECK(wall_test::generate_gcode(p, too_fast).empty());
}

TEST_CASE("Wall speed test: the stored result says which speeds to avoid",
          "[wall_speed][calibration]") {
    const auto r =
        wall_test::judge({100, 130, 160, 190, 220, 250}, {true, false, false, true, false, true});
    const auto doc = wall_test::to_json(r);
    CHECK(doc["best"] == 250);
    CHECK(doc["avoid"] ==
          nlohmann::json::parse(R"([{"lo":130,"hi":160},{"lo":220,"hi":220}])", nullptr, false));

    const auto none = wall_test::to_json(
        wall_test::judge({100, 130, 160, 190, 220, 250}, std::vector<bool>(6, false)));
    CHECK_FALSE(none.contains("best"));
    CHECK(none["avoid"] == nlohmann::json::parse(R"([{"lo":100,"hi":250}])", nullptr, false));
}

// Any program on the network can write the stored result.
TEST_CASE("Wall speed test: a stored result is read with care", "[wall_speed][calibration]") {
    const auto read = [](const char* text) {
        return wall_test::from_json(nlohmann::json::parse(text, nullptr, false));
    };
    const auto by_hand = read(R"({"version":1,"best":200,"avoid":[{"lo":140,"hi":170}]})");
    REQUIRE(by_hand);
    CHECK(by_hand->best == 200.0);
    REQUIRE(by_hand->avoid.size() == 1);
    CHECK(by_hand->avoid[0].low == 140.0);
    CHECK(by_hand->avoid[0].high == 170.0);

    CHECK_FALSE(read(R"([1,2])"));
    CHECK_FALSE(read(R"({"version":2,"best":200})"));
    CHECK_FALSE(read(R"({"version":1,"best":"200","avoid":7})"));
    CHECK_FALSE(
        read(R"({"version":1,"best":1e9,"avoid":[{"lo":170,"hi":140},{"lo":-5,"hi":3},4]})"));
    std::string many = R"({"version":1,"best":200,"avoid":[)";
    for (int i = 0; i < 1000; ++i) {
        many += std::string(i ? "," : "") + R"({"lo":140,"hi":170})";
    }
    const auto bounded = read((many + "]}").c_str());
    CHECK((!bounded || bounded->avoid.size() <= 32));
}
