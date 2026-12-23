// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/gcode_render_memory.h"
#include "../../include/gcode_selection_state.h"
#include "../../include/gcode_selection_style.h"
#include "../test_helpers/unique_temp_dir.h"
#include "config.h"
#include "core/file_io.h"
#include "gcode_geometry_builder.h"
#include "gcode_parser.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_gate.h"
#include "gcode_preview_sweep.h"
#include "gcode_render_mode_policy.h"
#include "gcode_ssao_policy.h"
#include "geometry_budget_manager.h"
#include "helix_fs.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
namespace fs = std::filesystem;

namespace {

void write_bytes(const fs::path& p, size_t n) {
    std::ofstream out(p, std::ios::binary);
    out << std::string(n, 'G');
}

} // namespace

TEST_CASE("Preview sweep: every copy a past run left is set aside and deleted",
          "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    const fs::path unrelated = fs::path(root.path()) / "thumbs";
    fs::create_directories(cache);
    fs::create_directories(unrelated);
    write_bytes(cache / "preview_1.gcode", 20000);
    write_bytes(cache / "preview_2.gcode.part", 300);
    write_bytes(unrelated / "keep.png", 10);
    // A sweep an earlier run did not finish.
    const fs::path older = fs::path(root.path()) / "gcode_temp.stale-1";
    fs::create_directories(older);
    write_bytes(older / "preview_3.gcode", 700);

    const std::string stale = set_aside_stale_previews(cache.string());
    REQUIRE_FALSE(stale.empty());
    CHECK_FALSE(fs::exists(cache));
    CHECK(fs::exists(fs::path(stale) / "preview_1.gcode"));
    REQUIRE(stale_preview_dirs(cache.string()).size() == 2);

    int pauses = 0;
    const auto freed =
        delete_paced(stale_preview_dirs(cache.string()),
                     SweepPace{4096, std::chrono::milliseconds(0)}, [&](std::chrono::milliseconds) {
                         ++pauses;
                         return true;
                     });

    CHECK(freed == 20000 + 300 + 700);
    CHECK(stale_preview_dirs(cache.string()).empty());
    CHECK_FALSE(fs::exists(stale));
    CHECK_FALSE(fs::exists(older));
    CHECK(fs::exists(unrelated / "keep.png"));
    // The 20000-byte copy shrinks in four 4096-byte slices with a pause after
    // each, and every unlink is followed by one: 4 + 3.
    CHECK(pauses == 7);
}

TEST_CASE("Preview sweep: a stop ends it at the next pause, the rest left for next run",
          "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    fs::create_directories(cache);
    write_bytes(cache / "preview_1.gcode", 100);
    write_bytes(cache / "preview_2.gcode", 100);
    const std::string stale = set_aside_stale_previews(cache.string());
    REQUIRE_FALSE(stale.empty());

    delete_paced({stale}, SweepPace{}, [](std::chrono::milliseconds) { return false; });
    CHECK(fs::exists(stale));
    CHECK(stale_preview_dirs(cache.string()).size() == 1);

    // The thread version: a stop during a long pause returns at once.
    StalePreviewSweeper sweeper;
    const auto t0 = std::chrono::steady_clock::now();
    sweeper.start(cache.string(), SweepPace{8, std::chrono::milliseconds(60000)});
    sweeper.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
    CHECK(fs::exists(stale));
}

TEST_CASE("Preview sweep: a symlink in the stale copies is unlinked, its target untouched",
          "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path print_file = fs::path(root.path()) / "gcodes" / "benchy.gcode";
    fs::create_directories(print_file.parent_path());
    write_bytes(print_file, 20000);
    const fs::path stale = fs::path(root.path()) / "gcode_temp.stale-1";
    fs::create_directories(stale);
    fs::create_symlink(print_file, stale / "preview_1.gcode");

    delete_paced({stale.string()}, SweepPace{4096, std::chrono::milliseconds(0)},
                 [](std::chrono::milliseconds) { return true; });

    CHECK_FALSE(fs::exists(stale));
    CHECK(fs::file_size(print_file) == 20000);
}

TEST_CASE("Preview sweep: a cache another instance holds is left alone", "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    fs::create_directories(cache);

    auto first = std::make_unique<StalePreviewSweeper>();
    REQUIRE(first->start(cache.string()));
    // The first instance's live copy, written after its own sweep.
    write_bytes(cache / "preview_live.gcode", 100);

    StalePreviewSweeper second;
    CHECK_FALSE(second.start(cache.string()));
    CHECK(fs::exists(cache / "preview_live.gcode"));
    CHECK(stale_preview_dirs(cache.string()).empty());

    first.reset();
    StalePreviewSweeper third;
    CHECK(third.start(cache.string(), SweepPace{8, std::chrono::milliseconds(60000)}));
    CHECK_FALSE(fs::exists(cache / "preview_live.gcode"));
}

using helix::ui::PreviewRateEntry;

TEST_CASE("preview rate entry parses only a well-formed, positive rate", "[gcode][preview_gate]") {
    const PreviewRateEntry entry{9.8, "fbdev/2c/0bm/480x272/16bpp", "1.1.0 (probe)"};
    const nlohmann::json node = helix::ui::preview_rate_json(entry);
    CHECK(helix::ui::parse_preview_rate(&node) == entry);

    CHECK_FALSE(helix::ui::parse_preview_rate(nullptr).has_value());
    for (const char* bad :
         {R"({"rate": 0, "board": "b", "version": "v"})",
          R"({"rate": -3.0, "board": "b", "version": "v"})",
          R"({"rate": "9.8", "board": "b", "version": "v"})", R"({"board": "b", "version": "v"})",
          R"({"rate": 9.8, "version": "v"})", R"([1, 2])"}) {
        CAPTURE(bad);
        const nlohmann::json node2 = nlohmann::json::parse(bad, nullptr, false);
        CHECK_FALSE(helix::ui::parse_preview_rate(&node2).has_value());
    }
}

TEST_CASE("decide_rate_record: idle rates are stored, print-time rates kept for the session",
          "[gcode][preview_gate]") {
    using helix::ui::decide_rate_record;
    using helix::ui::RateRecord;
    CHECK(decide_rate_record(10.0, true, /*printing=*/false, 0.0) == RateRecord::Persist);
    CHECK(decide_rate_record(10.0, true, /*printing=*/true, 0.0) == RateRecord::SessionOnly);
    // Same board saying the same thing: no config write.
    CHECK(decide_rate_record(10.5, true, false, 10.0) == RateRecord::SessionOnly);
    CHECK(decide_rate_record(9.5, true, false, 10.0) == RateRecord::SessionOnly);
    // A real change is stored.
    CHECK(decide_rate_record(12.0, true, false, 10.0) == RateRecord::Persist);
    CHECK(decide_rate_record(8.0, true, false, 10.0) == RateRecord::Persist);
    // Nothing to keep.
    CHECK(decide_rate_record(0.0, true, false, 0.0) == RateRecord::Ignore);
    CHECK(decide_rate_record(10.0, /*board_known=*/false, false, 0.0) == RateRecord::Ignore);
}

// HELIX_GCODE_MODE handling and the preview mode ladder.
//
// have_3d_renderer is an #ifdef in the viewer; passing it in covers both builds.

using helix::GcodeViewerRenderMode;

using helix::gcode_viewer::decide_render_mode;

using helix::gcode_viewer::RenderModeReason;

TEST_CASE("Render mode from HELIX_GCODE_MODE", "[gcode_viewer][render_mode]") {
    // Only an unset variable reaches Auto. Matching is case-sensitive, and a typo (or an
    // empty value) lands on 2D rather than hiding behind Auto. A 2D-only build cannot
    // honor 3D.
    struct Row {
        const char* env;
        bool have_3d;
        GcodeViewerRenderMode mode;
        RenderModeReason reason;
    };
    using M = GcodeViewerRenderMode;
    using R = RenderModeReason;
    const Row rows[] = {
        {nullptr, true, M::Auto, R::DefaultAuto},
        {nullptr, false, M::Auto, R::DefaultAuto},
        {"3D", true, M::Render3D, R::EnvForced3D},
        {"3D", false, M::Layer2D, R::Env3DUnavailable},
        {"2D", true, M::Layer2D, R::EnvForced2D},
        {"2D", false, M::Layer2D, R::EnvForced2D},
        {"", true, M::Layer2D, R::EnvUnrecognized},
        {"3d", true, M::Layer2D, R::EnvUnrecognized},
        {"2d", true, M::Layer2D, R::EnvUnrecognized},
        {"auto", true, M::Layer2D, R::EnvUnrecognized},
        {"Auto", false, M::Layer2D, R::EnvUnrecognized},
        {"gles", false, M::Layer2D, R::EnvUnrecognized},
        {"true", false, M::Layer2D, R::EnvUnrecognized},
        {"1", false, M::Layer2D, R::EnvUnrecognized},
    };
    for (const auto& r : rows) {
        CAPTURE((r.env ? r.env : "(unset)"), r.have_3d);
        const auto d = decide_render_mode(r.env, r.have_3d);
        CHECK(d.mode == r.mode);
        CHECK(d.reason == r.reason);
    }
}

using helix::gcode::RenderMemoryReport;

TEST_CASE("RenderMemoryReport adds up its line items and prints every one",
          "[gcode_render_memory]") {
    RenderMemoryReport empty;
    CHECK(empty.total() == 0);
    CHECK(empty.format() == "0 KB total");

    RenderMemoryReport r;
    r.add("tiny", 1);
    r.add("ssao_cache", 0);                                      // recorded, not dropped
    r.add_buffer("ghost_raw", /*allocated=*/false, 400, 400, 4); // counts nothing
    r.add_buffer("solid_cache", true, 377, 287, 4);
    r.add_buffer("huge", true, 4096, 4096, 4); // must multiply in size_t, not int
    REQUIRE(r.items().size() == 5);
    CHECK(std::string(r.items()[0].name) == "tiny"); // order of adding
    CHECK(r.total() == 1 + 377u * 287u * 4u + static_cast<size_t>(4096) * 4096 * 4);

    // Names compare as text: a literal in another translation unit is another pointer.
    CHECK(r.bytes_for((std::string("solid") + "_cache").c_str()) == 377u * 287u * 4u);
    CHECK(r.bytes_for("nope") == 0);

    const std::string out = r.format();
    INFO(out);
    CHECK(out.find("tiny 1") != std::string::npos); // rounds up: allocated is never 0
    CHECK(out.find("ssao_cache 0") != std::string::npos);
    CHECK(out.find("KB total") != std::string::npos);
}

using helix::gcode_viewer::decide_antialias_enabled;
using helix::gcode_viewer::decide_ssao_enabled;
using helix::gcode_viewer::SsaoReason;

TEST_CASE("HELIX_SSAO turns enhanced shading and antialiasing off with an exact 0",
          "[gcode_viewer][ssao]") {
    // Both are on by default, constrained devices included: on small previews aliased
    // strokes turn a solid fill into a dotted moire. Only "0" and "1" are honored.
    struct Row {
        const char* env;
        bool on;
        SsaoReason reason;
    };
    const Row rows[] = {
        {nullptr, true, SsaoReason::DefaultOn}, {"1", true, SsaoReason::EnvForcedOn},
        {"0", false, SsaoReason::EnvForcedOff}, {"", true, SsaoReason::DefaultOn},
        {"true", true, SsaoReason::DefaultOn},  {"yes", true, SsaoReason::DefaultOn},
        {"on", true, SsaoReason::DefaultOn},    {"2", true, SsaoReason::DefaultOn},
        {"01", true, SsaoReason::DefaultOn},    {"00", true, SsaoReason::DefaultOn},
    };
    for (const auto& r : rows) {
        CAPTURE((r.env ? r.env : "(unset)"));
        const auto d = decide_ssao_enabled(r.env);
        CHECK(d.enabled == r.on);
        CHECK(d.reason == r.reason);
        CHECK(decide_antialias_enabled(r.env) == r.on);
    }
}

TEST_CASE("classify resolves excluded, highlighted and support by name-table index",
          "[gcode_selection_state]") {
    SelectionState s;
    s.set_excluded({"cube_1", "cube_1_supp"});
    s.rebuild_index_map({"cube_1", "Tree_SUPPORT_raft", "calicat", "support", "cube_1_supp"});
    // A tap arrives long after the geometry loaded, so the setters refresh the map.
    s.set_highlighted({"calicat"});

    struct Row {
        int index;
        bool excluded, highlighted;
        std::optional<bool> support; ///< unknown past the table: a guess would stick in cache
    };
    const Row rows[] = {
        {0, true, false, false},          {1, false, false, true}, {2, false, true, false},
        {3, false, false, true},          {4, true, false, false}, // "supp" is not "support"
        {-1, false, false, false}, // purge lines, wipe towers: no object
        {99, false, false, std::nullopt},
    };
    for (const auto& r : rows) {
        CAPTURE(r.index);
        CHECK(s.classify(r.index).excluded == r.excluded);
        CHECK(s.classify(r.index).highlighted == r.highlighted);
        CHECK(s.is_support(r.index) == r.support);
    }
}

TEST_CASE("bracket arm: 20% of the shortest edge, at most 5mm, 0 means do not draw",
          "[gcode_selection_style]") {
    const std::pair<glm::vec3, float> boxes[] = {
        {{20.0f, 30.0f, 40.0f}, 4.0f},
        {{200.0f, 200.0f, 200.0f}, 5.0f},
        {{0.001f, 0.001f, 0.001f}, 0.0f},
    };
    for (const auto& [size, arm] : boxes) {
        CAPTURE(size.x);
        const AABB box{glm::vec3(0.0f), size};
        CHECK(selection::bracket_arm_length(box) == Catch::Approx(arm));
    }
    AABB empty; // infinite edges
    REQUIRE(empty.is_empty());
    CHECK(selection::bracket_arm_length(empty) == 0.0f);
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
