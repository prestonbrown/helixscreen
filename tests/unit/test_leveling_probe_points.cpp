// SPDX-License-Identifier: GPL-3.0-or-later

#include "leveling_probe_points.h"
#include "printer_discovery.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::LevelingDescentTracker;
using helix::LevelingProbePoint;
using helix::PrintStartPhase;
using json = nlohmann::json;

namespace {

// A Voron 2.4 350's [quad_gantry_level] points.
const std::vector<LevelingProbePoint> kQgl = {{25.0, 25.0, PrintStartPhase::QGL},
                                              {25.0, 275.0, PrintStartPhase::QGL},
                                              {275.0, 275.0, PrintStartPhase::QGL},
                                              {275.0, 25.0, PrintStartPhase::QGL}};

} // namespace

TEST_CASE("Leveling points: probe XY selects the phase that probes it",
          "[print][voron][leveling]") {
    const std::vector<LevelingProbePoint> mixed = {{25.0, 25.0, PrintStartPhase::QGL},
                                                   {150.0, 290.0, PrintStartPhase::Z_TILT}};
    struct Row {
        const char* name;
        std::vector<LevelingProbePoint> points;
        double x, y;
        std::optional<PrintStartPhase> phase;
    };
    const Row rows[] = {
        {"an exact point", kQgl, 25.0, 275.0, PrintStartPhase::QGL},
        {"within tolerance", kQgl, 276.4, 23.6, PrintStartPhase::QGL},
        {"just outside tolerance", kQgl, 25.0, 26.6, std::nullopt},
        // The first point of this printer's mesh, 5mm off the QGL corner.
        {"a mesh point near a corner", kQgl, 30.0, 5.0, std::nullopt},
        {"a Z tilt point", mixed, 150.0, 290.0, PrintStartPhase::Z_TILT},
        {"a gantry point beside it", mixed, 25.0, 25.0, PrintStartPhase::QGL},
        {"no configured points", {}, 25.0, 25.0, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(helix::leveling_phase_at(row.points, row.x, row.y) == row.phase);
    }
}

TEST_CASE("Leveling points: descents at two points read as leveling", "[print][voron][leveling]") {
    LevelingDescentTracker t;

    SECTION("a probe tour") {
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 10));
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 1)); // one point descended
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 10));
        CHECK_FALSE(t.note_position(kQgl, 25, 275, 10));
        CHECK(t.note_position(kQgl, 25, 275, 1) == PrintStartPhase::QGL);
    }
    SECTION("repeat descents at one corner are a park, not leveling") {
        for (int i = 0; i < 4; ++i) {
            CHECK_FALSE(t.note_position(kQgl, 275, 275, 10));
            CHECK_FALSE(t.note_position(kQgl, 275, 275, 2));
        }
    }
    SECTION("arriving lower at a new point is travel, not a descent there") {
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 10));
        CHECK_FALSE(t.note_position(kQgl, 25, 25, 1));
        CHECK_FALSE(t.note_position(kQgl, 25, 275, 0.5));
    }
    SECTION("no configured points never fire") {
        CHECK_FALSE(t.note_position({}, 25, 25, 10));
        CHECK_FALSE(t.note_position({}, 25, 25, 1));
    }
}

TEST_CASE("PrinterDiscovery: leveling probe points come from QGL and Z tilt config",
          "[printer_discovery][print][voron][leveling]") {
    helix::PrinterDiscovery discovery;
    struct Row {
        const char* name;
        const char* config;
        size_t count;
        double x0, y0;
        PrintStartPhase phase;
    };
    const Row rows[] = {
        {"quad_gantry_level",
         R"({"quad_gantry_level":{"points":[[25,25],[25,275],[275,275],[275,25]],"speed":200.0}})",
         4, 25.0, 25.0, PrintStartPhase::QGL},
        {"z_tilt", R"({"z_tilt":{"points":[[-50,18],[150,348],[350,18]]}})", 3, -50.0, 18.0,
         PrintStartPhase::Z_TILT},
        {"a malformed entry drops the section",
         R"({"z_tilt":{"points":[[50,18],"150,348",[350]]}})", 0, 0, 0, PrintStartPhase::IDLE},
        {"points that are no list", R"({"z_tilt":{"points":"50,18"}})", 0, 0, 0,
         PrintStartPhase::IDLE},
        {"no leveling section", R"({"extruder":{}})", 0, 0, 0, PrintStartPhase::IDLE},
        {"not an object", "[]", 0, 0, 0, PrintStartPhase::IDLE},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        discovery.clear();
        CHECK(discovery.leveling_probe_points().empty()); // clear() drops the last row's
        discovery.parse_leveling_probe_points(json::parse(row.config, nullptr, false));
        const auto& pts = discovery.leveling_probe_points();
        REQUIRE(pts.size() == row.count);
        if (row.count > 0) {
            CHECK(pts[0].x == row.x0);
            CHECK(pts[0].y == row.y0);
            CHECK(pts[0].phase == row.phase);
        }
    }
}
