// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "core/file_io.h"
#include "gcode_geometry_builder.h"
#include "gcode_parser.h"
#include "geometry_budget_manager.h"
#include "platform_capabilities.h"
#include "system/drm_render_driver.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

TEST_CASE("Budget: MemAvailable is read from /proc/meminfo, 0 when missing", "[gcode][budget]") {
    REQUIRE(helix::parse_meminfo_kb("MemTotal:         999936 kB\n"
                                    "MemFree:          102400 kB\n"
                                    "MemAvailable:     307200 kB",
                                    "MemAvailable") == 307200);
    REQUIRE(helix::parse_meminfo_kb("MemTotal:        3884136 kB\nMemFree:         1363424 kB",
                                    "MemAvailable") == 0);
}

TEST_CASE("Budget: a quarter of available memory, capped at 256MB", "[gcode][budget]") {
    const struct {
        size_t available_kb;
        size_t budget;
    } rows[] = {
        {6144000, 256 * 1024 * 1024},
        {307200, 307200 * 1024 / 4},
        {0, 0},
    };
    for (const auto& row : rows) {
        CAPTURE(row.available_kb);
        CHECK(GeometryBudgetManager{}.calculate_budget(row.available_kb) == row.budget);
    }
}

TEST_CASE("Budget: the tier follows segment count and byte budget", "[gcode][budget]") {
    constexpr size_t kMB = 1024 * 1024;
    const struct {
        size_t segments;
        size_t budget;
        int tier;
        int tube_sides; // -1: the tier has no tubes to speak of
    } rows[] = {
        {50000, 256 * kMB, 1, 16}, {150000, 300 * kMB, 2, 8}, // N16 345MB, N8 53MB
        {300000, 100 * kMB, 3, 4},                            // N8 106MB, N4 18MB
        {2000000, 75 * kMB, 4, 0},                            // N4 118MB
        {50000, 10 * kMB, 3, 4},                              // N8 18MB
        {0, 256 * kMB, 1, -1},     {100000, 0, 5, -1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.segments, row.budget);
        const auto config = GeometryBudgetManager{}.select_tier(row.segments, row.budget);
        CHECK(config.tier == row.tier);
        if (row.tube_sides >= 0) {
            CHECK(config.tube_sides == row.tube_sides);
        }
        CHECK(config.include_travels == (config.tier < 3));
        if (row.tier == 3) {
            CHECK(config.simplification_tolerance > 0.1f);
        }
    }
}

// Memory alone approves a tier a slow GPU cannot draw (VC4 draws ~4M tris/s and a multi-second
// frame wedges it until reboot), so a triangle cap demotes the tier or refuses 3D. A demoted
// tier keeps the fine tolerance the triangle estimates were calibrated at: bytes never bound it.
// Tier 4 says whether the cap alone refused 3D, which still allows a banded 3D still.
TEST_CASE("Budget: the triangle cap demotes tiers and marks that it did", "[gcode][budget]") {
    constexpr size_t kBig = 512 * 1024 * 1024; // bytes never the binding limit here
    const struct {
        const char* name;
        size_t segments;
        size_t budget;
        size_t cap;
        int tier;
        float tolerance; // 0: not checked
        bool capped;
    } rows[] = {
        {"3DBenchy on a Pi 3B", 88096, kBig, 1'000'000, 3, 0.01f, true},
        {"under the cap", 10000, kBig, 1'000'000, 1, 0.01f, false},
        {"demoted to tier 2", 20000, kBig, 1'000'000, 2, 0.01f, true},
        {"cap-bound tier 4", 325589, kBig, 1'000'000, 4, 0.0f, true},
        {"memory-bound tier 4", 10'000'000, kBig, 1'000'000, 4, 0.0f, false},
        {"no cap", 88096, kBig, 0, 1, 0.01f, false},
        {"byte-limited, no cap", 300000, 100 * 1024 * 1024, 0, 3, 1.0f, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto config = GeometryBudgetManager{}.select_tier(row.segments, row.budget, row.cap);
        CHECK(config.tier == row.tier);
        if (row.tolerance > 0.0f) {
            CHECK(config.simplification_tolerance == row.tolerance);
        }
        CHECK(config.triangle_capped == row.capped);
    }
}

// The viewer builds a moving mesh beside the main geometry whenever the main
// geometry has more triangles than the moving budget, so a tier that fits
// only without the mesh does not fit (#2227).
TEST_CASE("Budget: a tier that needs a moving mesh is charged for it", "[gcode][budget][2227]") {
    GeometryBudgetManager mgr;
    const size_t budget = 150 * 1024 * 1024;
    const size_t pi5_moving = 1'360'000;

    // 50K segments: N16 is 1.95M tris = 115MB alone, plus a 1.36M-tri mesh = 195MB.
    REQUIRE(mgr.select_tier(50000, budget, 0, 0).tier == 1);
    REQUIRE(mgr.select_tier(50000, budget, 0, pi5_moving).tier == 2);

    // A build at or under the moving budget gets no mesh, so nothing is added.
    REQUIRE(GeometryBudgetManager::estimate_build_bytes(1'000'000, pi5_moving) ==
            GeometryBudgetManager::estimate_build_bytes(1'000'000, 0));
}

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
namespace {

// RAII scratch directory under $TMPDIR (or /tmp), removed on destruction.
class ScratchDir {
  public:
    ScratchDir() {
        const char* base = std::getenv("TMPDIR");
        std::string templ = std::string(base ? base : "/tmp") + "/gcode_budget_XXXXXX";
        std::vector<char> buf(templ.begin(), templ.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) == nullptr) {
            FAIL("mkdtemp failed: " << std::strerror(errno));
        }
        path_ = buf.data();
    }
    ~ScratchDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

} // namespace

TEST_CASE("Budget: the DRM render driver is read through the device/driver symlink",
          "[gcode][budget]") {
    ScratchDir scratch;
    std::error_code ec;

    // card0 alone has no renderD entry to resolve, and a missing class dir is a query failure.
    std::filesystem::create_directories(scratch.path() + "/card0", ec);
    REQUIRE_FALSE(ec);
    REQUIRE(helix::drm_render_driver_name_at(scratch.path()) == "");
    REQUIRE(helix::drm_render_driver_name_at(scratch.path() + "/nope") == "");

    // Shape of /sys/class/drm on a Pi 3B: renderD128/device/driver -> .../vc4-drm.
    std::filesystem::create_directories(scratch.path() + "/renderD128/device", ec);
    REQUIRE_FALSE(ec);
    std::filesystem::create_directories(scratch.path() + "/drivers/vc4-drm", ec);
    REQUIRE_FALSE(ec);
    std::filesystem::create_symlink(scratch.path() + "/drivers/vc4-drm",
                                    scratch.path() + "/renderD128/device/driver", ec);
    REQUIRE_FALSE(ec);
    REQUIRE(helix::drm_render_driver_name_at(scratch.path()) == "vc4-drm");
}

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
