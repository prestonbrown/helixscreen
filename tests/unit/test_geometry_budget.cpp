// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "core/file_io.h"
#include "gcode_geometry_builder.h"
#include "gcode_parser.h"
#include "geometry_budget_manager.h"

#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

ParsedGCodeFile parse_test_file(const char* path) {
    GCodeParser parser;
    helix::text_io::LineReader reader(path);
    REQUIRE(reader);
    std::string line;
    while (reader.next(line)) {
        parser.parse_line(line);
    }
    return parser.finalize(/*whole_file=*/true);
}

/// A rung built the way the viewer's initial load builds it.
RibbonGeometry build_rung(const ParsedGCodeFile& file,
                          const GeometryBudgetManager::BudgetConfig& config) {
    GeometryBuilder builder;
    builder.set_layer_height(file.layer_height_mm);
    if (file.extrusion_width_mm > 0.0f) {
        builder.set_extrusion_width(file.extrusion_width_mm);
    }
    builder.set_budget_tube_sides(config.tube_sides);
    const SimplificationOptions opts{.tolerance_mm = config.simplification_tolerance,
                                     .min_segment_length_mm = 0.05f,
                                     .max_direction_change_deg = config.tier >= 3   ? 45.0f
                                                                 : config.tier == 2 ? 30.0f
                                                                                    : 15.0f};
    return builder.build(file, opts);
}

} // namespace

// A rung is kept only on a build whose real size, with the moving mesh it
// brings, fits; one that does not is replaced by the next coarser rung.
TEST_CASE("Budget: settle_tier keeps the first rung whose real build fits",
          "[gcode][budget][2227]") {
    GeometryBudgetManager mgr;
    const size_t budget = 100 * 1024 * 1024;
    const size_t moving = 1'000'000; // 56MB of mesh when a build needs one
    const auto start = mgr.select_tier(1000, budget);
    REQUIRE(start.tier == 1);

    std::vector<int> built_sides;
    auto settle = [&](size_t n8_bytes, size_t n8_tris) {
        built_sides.clear();
        return mgr.settle_tier(start, moving, [&](const GeometryBudgetManager::BudgetConfig& c) {
            built_sides.push_back(c.tube_sides);
            GeometryBudgetManager::RungBuild built;
            built.bytes = c.tube_sides == 16  ? 120u << 20
                          : c.tube_sides == 8 ? n8_bytes
                                              : 10u << 20;
            built.triangles = c.tube_sides == 8 ? n8_tris : 0;
            return built;
        });
    };

    // N16 is over the budget; N8 fits alone and needs no mesh.
    CHECK(settle(60u << 20, 500'000).tube_sides == 8);
    CHECK(built_sides == std::vector<int>{16, 8});
    // N8 fits alone but not with the mesh its 2M triangles bring: N4.
    CHECK(settle(60u << 20, 2'000'000).tube_sides == 4);

    // Nothing fits: every rung is tried once, then no 3D.
    std::vector<std::pair<int, float>> rungs;
    const auto none =
        mgr.settle_tier(start, moving, [&](const GeometryBudgetManager::BudgetConfig& c) {
            rungs.emplace_back(c.tube_sides, c.simplification_tolerance);
            GeometryBudgetManager::RungBuild built;
            built.exceeded = true;
            return built;
        });
    CHECK(none.tier == 4);
    CHECK(rungs ==
          std::vector<std::pair<int, float>>{{16, 0.01f}, {8, 0.2f}, {4, 1.0f}, {4, 2.0f}});

    // A cancelled build ends the walk: nothing coarser is built for a load
    // that is going away.
    int cancelled_builds = 0;
    const auto cancelled =
        mgr.settle_tier(start, moving, [&](const GeometryBudgetManager::BudgetConfig&) {
            ++cancelled_builds;
            GeometryBudgetManager::RungBuild built;
            built.cancelled = true;
            return built;
        });
    CHECK(cancelled.tier == 4);
    CHECK(cancelled_builds == 1);
}

// exclude_object_test on a Pi 5: priced at the worst file's N8 rate it fell to
// N4, but its real N8 build is about 50MB with no moving mesh (#2227).
TEST_CASE("Budget: a file whose real N8 build fits a Pi 5 budget gets N8",
          "[gcode][budget][2227]") {
    const ParsedGCodeFile file = parse_test_file("assets/test_gcodes/exclude_object_test.gcode");
    GeometryBudgetManager mgr;
    const size_t budget = GeometryBudgetManager::kMaxBudgetBytes;
    const size_t pi5_cap = 13'596'452;
    const size_t pi5_moving = 1'359'645;

    const auto start = mgr.select_tier(file.drawable_segments, budget, pi5_cap, pi5_moving);
    const auto settled =
        mgr.settle_tier(start, pi5_moving, [&](const GeometryBudgetManager::BudgetConfig& c) {
            const RibbonGeometry geometry = build_rung(file, c);
            GeometryBudgetManager::RungBuild built;
            built.bytes = geometry.drawn_memory_usage();
            built.triangles = geometry.extrusion_triangle_count + geometry.travel_triangle_count;
            return built;
        });
    CHECK(settled.tube_sides == 8);
}

// The triangle cap keys off the kernel driver behind the first DRM render node.

TEST_CASE("Budget: check_budget degrades or aborts at 90%", "[gcode][budget]") {
    using Action = GeometryBudgetManager::BudgetAction;
    constexpr size_t kMB = 1024 * 1024;
    const struct {
        size_t used;
        size_t budget;
        int tier;
        Action action;
    } rows[] = {
        {50 * kMB, 256 * kMB, 1, Action::CONTINUE}, {89 * kMB, 100 * kMB, 1, Action::CONTINUE},
        {91 * kMB, 100 * kMB, 1, Action::DEGRADE},  {91 * kMB, 100 * kMB, 2, Action::DEGRADE},
        {91 * kMB, 100 * kMB, 3, Action::ABORT},    {1024, 0, 1, Action::ABORT},
    };
    for (const auto& row : rows) {
        CAPTURE(row.used, row.budget, row.tier);
        CHECK(GeometryBudgetManager{}.check_budget(row.used, row.budget, row.tier) == row.action);
    }
}
