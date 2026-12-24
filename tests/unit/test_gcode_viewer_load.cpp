// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_layer_renderer_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/update_queue_test_access.h"
#include "core/update_queue.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "gcode_projection.h"
#include "system/telemetry_manager.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <glm/glm.hpp>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// Only the newest gcode viewer load reports (prestonbrown/helixscreen#1509).
//
// A load's result reaches the main thread through the UpdateQueue, so it can be
// sitting there, already built, when the next helix::ui::gcode_viewer_load_file()
// starts. That superseded result must be dropped: it must not install its file
// and must not invoke the load callback. PrintStatusPanel names the print a
// load was for when the load starts, so a superseded load that still reported
// would be announced under the newer load's print.
//
// Each section holds load X's finished result in the queue, starts load Y,
// and requires exactly one report, carrying Y.

namespace {

struct LoadReport {
    bool success;
    std::string filename;
};

std::vector<LoadReport> g_reports;

void on_load_done(lv_obj_t* viewer, void*, bool success) {
    const char* name = helix::ui::gcode_viewer_get_filename(viewer);
    g_reports.push_back({success, name ? name : ""});
}

/// Resolve a shipped gcode asset from the repo root or a build subdirectory.
std::string find_test_asset(const std::string& filename) {
    for (const auto& prefix : {"", "../", "../../"}) {
        std::string path = std::string(prefix) + "assets/test_gcodes/" + filename;
        if (std::filesystem::exists(path)) {
            return path;
        }
    }
    return {};
}

/// Wait on the real clock, without draining the UpdateQueue, until a worker
/// has queued something.
bool wait_for_queued_result(std::chrono::milliseconds budget) {
    auto& queue = helix::ui::UpdateQueue::instance();
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!helix::ui::UpdateQueueTestAccess::queue_empty(queue)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return !helix::ui::UpdateQueueTestAccess::queue_empty(queue);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "GCode viewer: a load superseded by a newer one never reports",
                 "[gcode][viewer][1509][slow]") {
    const std::string first = find_test_asset("pause_markers_demo.gcode");
    const std::string second = find_test_asset("xyz-10mm-calibration-cube.gcode");
    REQUIRE_FALSE(first.empty()); // run helix-tests from the repo root
    REQUIRE_FALSE(second.empty());

    // HELIX_GCODE_STREAMING is read on every load; the guard puts it back so
    // later loads in this binary keep their own mode.
    helix::ScopedEnv restore_streaming("HELIX_GCODE_STREAMING");
    const char* stale_log = nullptr;
    SECTION("full load") {
        ::setenv("HELIX_GCODE_STREAMING", "off", 1);
        stale_log = "Stale async callback";
    }
    SECTION("streaming") {
        ::setenv("HELIX_GCODE_STREAMING", "on", 1);
        stale_log = "Stale streaming callback";
    }
    REQUIRE(stale_log != nullptr);

    lv_obj_t* viewer = helix::ui::gcode_viewer_create(test_screen());
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 240, 240);
    lv_obj_update_layout(viewer);

    helix::ui::UpdateQueue::instance().drain_until_empty();
    g_reports.clear();
    helix::ui::gcode_viewer_set_load_callback(viewer, on_load_done, nullptr);

    {
        // Worker threads log while this is alive; the capture joins the default
        // logger through the hub.
        helix::ExclusiveLogCapture log(1024);

        helix::ui::gcode_viewer_load_file(viewer, first.c_str());

        // The first load's result is built and waiting in the queue, not yet
        // delivered, when the second load starts.
        REQUIRE(wait_for_queued_result(std::chrono::seconds(30)));
        REQUIRE(g_reports.empty());

        helix::ui::gcode_viewer_load_file(viewer, second.c_str());

        REQUIRE(wait_until([] { return !g_reports.empty(); }, 30000));
        // Keep pumping after the report: a superseded result that slipped past
        // the viewer would be delivered in this window.
        wait_until([] { return false; }, 300);

        // The first load's result was queued and then rejected, so the single
        // report below is the gate working rather than a load that never ran.
        CHECK(log.count_containing(stale_log) >= 1);
    }

    CHECK(g_reports.size() == 1);
    REQUIRE_FALSE(g_reports.empty());
    CHECK(g_reports.front().success);
    CHECK(g_reports.front().filename.find("xyz-10mm-calibration-cube.gcode") != std::string::npos);
    CHECK(helix::ui::gcode_viewer_has_content(viewer));

    helix::ui::gcode_viewer_set_load_callback(viewer, nullptr, nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
    process_lvgl(50);
}

TEST_CASE_METHOD(LVGLTestFixture, "GCode viewer: no two viewers ever share a load generation",
                 "[gcode][viewer][gcode_viewer]") {
    lv_obj_t* first = helix::ui::gcode_viewer_create(test_screen());
    helix::ui::gcode_viewer_clear(first);
    const uint64_t first_gen = helix::test_access::gcode_viewer_load_generation(first);

    // A live neighbour and a successor of a deleted viewer both start elsewhere.
    lv_obj_t* neighbour = helix::ui::gcode_viewer_create(test_screen());
    helix::ui::gcode_viewer_clear(neighbour);
    lv_obj_delete(first);
    lv_obj_t* successor = helix::ui::gcode_viewer_create(test_screen());
    helix::ui::gcode_viewer_clear(successor);

    CHECK(helix::test_access::gcode_viewer_load_generation(neighbour) != first_gen);
    CHECK(helix::test_access::gcode_viewer_load_generation(successor) != first_gen);
    CHECK(helix::test_access::gcode_viewer_load_generation(successor) !=
          helix::test_access::gcode_viewer_load_generation(neighbour));

    lv_obj_delete(neighbour);
    lv_obj_delete(successor);
}

namespace {

/// The viewer's loading card: the child holding the spinner.
lv_obj_t* loading_card(lv_obj_t* viewer) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(viewer); ++i) {
        lv_obj_t* child = lv_obj_get_child(viewer, static_cast<int32_t>(i));
        for (uint32_t j = 0; j < lv_obj_get_child_count(child); ++j) {
            if (lv_obj_check_type(lv_obj_get_child(child, static_cast<int32_t>(j)),
                                  &lv_spinner_class)) {
                return child;
            }
        }
    }
    return nullptr;
}

} // namespace

// A load can start inside a queued callback (a file pick delivered through the
// queue), where running queued work or deleting synchronously corrupts the
// batch it runs in. Replacing the previous load's card does neither.
TEST_CASE_METHOD(LVGLTestFixture,
                 "GCode viewer: a new load replaces the loading card without running queued work",
                 "[gcode][viewer][drain_reentrancy]") {
    const std::string first = find_test_asset("xyz-10mm-calibration-cube.gcode");
    REQUIRE_FALSE(first.empty()); // run helix-tests from the repo root
    helix::ScopedEnv restore_streaming("HELIX_GCODE_STREAMING");
    ::setenv("HELIX_GCODE_STREAMING", "off", 1);

    lv_obj_t* viewer = helix::ui::gcode_viewer_create(test_screen());
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 240, 240);
    lv_obj_update_layout(viewer);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    helix::ui::gcode_viewer_load_file(viewer, first.c_str());
    lv_obj_t* old_card = loading_card(viewer);
    REQUIRE(old_card != nullptr);

    int old_card_deleted = 0;
    lv_obj_add_event_cb(
        old_card, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_DELETE, &old_card_deleted);

    bool ran = false;
    helix::ui::UpdateQueue::instance().queue("test::drain_canary", [&ran]() { ran = true; });
    helix::ui::gcode_viewer_load_file(viewer, first.c_str());

    CHECK_FALSE(ran);
    // Deferred: the old card is freed on LVGL's async tick, not under the load.
    CHECK(old_card_deleted == 0);

    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(ran);
    process_lvgl(20);
    CHECK(old_card_deleted == 1);
    lv_obj_delete(viewer);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// What the budget-forced 2D fallback has to put into the renderer it creates.
//
// A GCodeLayerRenderer arrives with SSAO and antialiasing ON, STANDARD framing
// and no colours the viewer knows about, so everything the viewer decided has to
// be pushed in at creation. Nothing downstream repairs an omission: the load
// callback that runs after the fallback re-applies a single extrusion colour and
// nothing else, and the shading tier is never revisited for the life of the
// renderer. The device that lands here is the one whose file just exceeded its
// 3D memory budget, and antialiased rasterization is ~6x the aliased cost — the
// exact expense the constrained tier exists to refuse
// (prestonbrown/helixscreen#1555).
//
// The fallback fires when GeometryBudgetManager refuses a build, which a test on
// a machine with free memory cannot arrange, so these enter the branch body
// directly through helix::test_access.

using helix::ScopedEnv;
using helix::test_access::gcode_viewer_budget_force_2d;
using namespace helix::gcode;

namespace {

/// AMS lane colors, unrelated to the file's slicer palette.
constexpr uint32_t kLaneT0 = 0xED1C24u;
constexpr uint32_t kLaneT1 = 0x00A651u;

/// Neither palette, so "resolved through nothing" is a visible outcome rather
/// than something that could read as an answer.
constexpr uint32_t kFallbackColor = 0x808080u;

/// A two-tool file with one drawable segment — enough for auto_fit() to have
/// real bounds and for the colour chain to have a palette to install.
std::unique_ptr<ParsedGCodeFile> make_two_tool_file() {
    auto file = std::make_unique<ParsedGCodeFile>();
    file->filename = "budget_fallback.gcode";
    file->tool_color_palette = {"#112233", "#445566"};

    Layer layer;
    layer.z_height = 0.2f;
    ToolpathSegment seg;
    seg.start = glm::vec3(10.0f, 10.0f, 0.2f);
    seg.end = glm::vec3(50.0f, 50.0f, 0.2f);
    seg.is_extrusion = true;
    layer.segments.push_back(seg);
    layer.segment_count_extrusion = 1;
    layer.bounding_box.expand(seg.start);
    layer.bounding_box.expand(seg.end);

    file->layers.push_back(std::move(layer));
    file->total_segments = 1;
    file->drawable_segments = 1;
    file->global_bounding_box.expand(seg.start);
    file->global_bounding_box.expand(seg.end);
    return file;
}

uint32_t rgb_of(lv_color_t c) {
    return (static_cast<uint32_t>(c.red) << 16) | (static_cast<uint32_t>(c.green) << 8) |
           static_cast<uint32_t>(c.blue);
}

uint32_t resolved(const GCodeLayerRenderer& renderer, int tool) {
    return rgb_of(GCodeLayerRendererTestAccess::tool_palette(renderer).resolve(
        tool, lv_color_hex(kFallbackColor)));
}

/// A viewer with a real canvas: the fallback reads the widget's coords for the
/// renderer's canvas size, and auto_fit() divides by them.
lv_obj_t* make_viewer(lv_obj_t* parent) {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(parent);
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 400, 300);
    lv_obj_update_layout(viewer);
    return viewer;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "the budget 2D fallback takes the viewer's shading tier, AMS colors and framing",
                 "[gcode_viewer][gcode][colors][1555]") {
    // HELIX_SSAO=0 is the only way a test can put the viewer on a reduced tier;
    // is_constrained_device() reads real RAM.
    ScopedEnv ssao_guard("HELIX_SSAO");
    setenv("HELIX_SSAO", "0", 1);

    // A fresh renderer lands opposite every check below, so none can pass by coincidence.
    {
        GCodeLayerRenderer fresh;
        REQUIRE(fresh.get_antialias_enabled());
        REQUIRE(fresh.get_ssao_enabled());
        REQUIRE(GCodeLayerRendererTestAccess::framing(fresh) == FitFraming::STANDARD);
    }

    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    REQUIRE(parent != nullptr);
    lv_obj_t* viewer = make_viewer(parent);

    // Applied before any renderer exists: the viewer holds both and hands them to the renderer
    // it creates next. The fallback's auto_fit() runs at creation, so framing must be there too.
    helix::ui::gcode_viewer_set_tool_colors(viewer, {kLaneT0, kLaneT1});
    helix::ui::gcode_viewer_set_thumbnail_parity(viewer, true);

    const GCodeLayerRenderer* renderer = gcode_viewer_budget_force_2d(viewer, make_two_tool_file());
    REQUIRE(renderer != nullptr);

    CHECK_FALSE(renderer->get_antialias_enabled());
    CHECK_FALSE(renderer->get_ssao_enabled());
    // AMS-known slot colors outrank the slicer palette in the file, and nothing re-applies the
    // lanes afterwards.
    CHECK(resolved(*renderer, 0) == kLaneT0);
    CHECK(resolved(*renderer, 1) == kLaneT1);
    CHECK(GCodeLayerRendererTestAccess::framing(*renderer) == FitFraming::THUMBNAIL_PARITY);

    lv_obj_delete(parent);
}

// The G-code viewer state the memory snapshot reports (prestonbrown/helixscreen#2215).

using helix::GcodeViewerRenderMode;
namespace tc = helix::telemetry_context;
namespace test_access = helix::test_access;

namespace {

std::unique_ptr<helix::gcode::ParsedGCodeFile> make_file() {
    auto file = std::make_unique<helix::gcode::ParsedGCodeFile>();
    file->filename = "line.gcode";
    for (int i = 0; i < 2; ++i) {
        helix::gcode::Layer layer;
        const float z = 0.2f * static_cast<float>(i + 1);
        layer.z_height = z;
        helix::gcode::ToolpathSegment seg;
        seg.start = glm::vec3(10.0f, 10.0f, z);
        seg.end = glm::vec3(50.0f, 10.0f, z);
        seg.is_extrusion = true;
        seg.extrusion_amount = 1.0f;
        seg.width = 0.4f;
        layer.segments.push_back(seg);
        layer.bounding_box.expand(seg.start);
        layer.bounding_box.expand(seg.end);
        layer.segment_count_extrusion = 1;
        file->global_bounding_box.expand(seg.start);
        file->global_bounding_box.expand(seg.end);
        file->layers.push_back(std::move(layer));
    }
    file->total_segments = 2;
    file->drawable_segments = 2;
    return file;
}

lv_obj_t* make_viewer() {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(lv_screen_active());
    REQUIRE(viewer != nullptr);
    lv_obj_set_size(viewer, 400, 300);
    lv_obj_update_layout(viewer);
    return viewer;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "gcode viewer telemetry follows every live viewer, not the last writer",
                 "[gcode_viewer][telemetry][2215]") {
    lv_obj_t* loaded = make_viewer();
    lv_obj_t* empty = make_viewer();
    helix::ui::gcode_viewer_set_render_mode(loaded, GcodeViewerRenderMode::Layer2D);
    REQUIRE(test_access::gcode_viewer_show_2d(loaded, make_file()) != nullptr);
    REQUIRE(helix::ui::gcode_viewer_is_using_2d_mode(loaded));

    // The loaded viewer's watchdog tick publishes what it holds.
    test_access::gcode_viewer_run_watchdog_tick(loaded);
    CHECK(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 1);

    // Clearing or deleting the other, empty viewer leaves the loaded one reported.
    helix::ui::gcode_viewer_clear(empty);
    CHECK(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 1);
    lv_obj_delete(empty);
    CHECK(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 1);

    // Deleting the last viewer that held a file reports nothing loaded.
    lv_obj_delete(loaded);
    CHECK_FALSE(tc::gcode_renderer_loaded.load());
    CHECK(tc::gcode_viewer_render_mode.load() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "gcode viewer telemetry counts each watchdog kick",
                 "[gcode_viewer][telemetry][2215]") {
    lv_obj_t* viewer = make_viewer();
    helix::ui::gcode_viewer_set_render_mode(viewer, GcodeViewerRenderMode::Layer2D);
    const helix::gcode::GCodeLayerRenderer* renderer =
        test_access::gcode_viewer_show_2d(viewer, make_file());
    REQUIRE(renderer != nullptr);
    helix::ui::gcode_viewer_set_print_progress(viewer, 1);
    const int cached = renderer->get_cached_up_to_layer();
    const int target = renderer->get_current_layer();
    REQUIRE(cached < target);

    // The previous tick saw the same cache and target: a stall, so this tick kicks.
    test_access::gcode_viewer_set_watchdog_track(viewer, {cached, target, 0});
    const uint32_t before = tc::gcode_watchdog_kicks.load();
    test_access::gcode_viewer_run_watchdog_tick(viewer);
    CHECK(tc::gcode_watchdog_kicks.load() - before == 1);

    lv_obj_delete(viewer);
}

// The bottom occluder (the translucent metadata strip that crops the preview)
// and the viewer that measures it are SIBLINGS in one subtree, so teardown can
// destroy them in either order.
//
// helix::ui::gcode_viewer_set_bottom_occluder() registers an LV_EVENT_DELETE handler
// ON the occluder that reaches back INTO the viewer through user_data. That
// covers the occluder-dies-first order. The other order was unguarded:
// obj_delete_core (lv_obj_tree.c:761) sends LV_EVENT_DELETE, then clears only
// the deleted object's OWN event list, then recurses children, then lv_free()s.
// A handler living in the occluder's list therefore survives the viewer and
// fires later in the same recursion, dereferencing freed memory.
//
// The viewer is the earlier sibling in both layouts that set an occluder
// (print_status_preview_card.xml:29 before :154, print_file_detail.xml:39
// before :78), so the viewer always went first. Three field crashes on
// AD5M/AD5X, where MALLOC_PERTURB_=165 makes the freed read come back as
// 0xa5a5a5a5 (non-null, so the handler's `if (st)` guard passes) and the store
// lands at 0xa5a5a6ad (prestonbrown/helixscreen#1347).
//
// Note this cannot be pinned by "does it crash": the viewer's own delete
// handler nulls its user_data before the object is freed, so without the
// allocator poison the stale handler reads a benign nullptr. What is asserted
// here is the invariant itself - after either object is destroyed, no callback
// pointing at it may remain registered on the other.

namespace {

/// Counts callbacks on `obj` whose user_data is `addr`. Compares addresses
/// only - `addr` is expected to be a freed pointer at the call site.
uint32_t callbacks_pointing_at(lv_obj_t* obj, uintptr_t addr) {
    uint32_t hits = 0;
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); i++) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc && reinterpret_cast<uintptr_t>(lv_event_dsc_get_user_data(dsc)) == addr) {
            hits++;
        }
    }
    return hits;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "gcode viewer: deleting the viewer detaches its occluder callback",
                 "[gcode_viewer][occluder][lifetime][1347]") {
    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    REQUIRE(parent != nullptr);

    // Sibling order mirrors the shipped layouts: viewer first, occluder second.
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(parent);
    REQUIRE(viewer != nullptr);
    lv_obj_t* occluder = lv_obj_create(parent);
    REQUIRE(occluder != nullptr);

    const uint32_t baseline = lv_obj_get_event_count(occluder);
    const uintptr_t viewer_addr = reinterpret_cast<uintptr_t>(viewer);

    helix::ui::gcode_viewer_set_bottom_occluder(viewer, occluder);
    REQUIRE(callbacks_pointing_at(occluder, viewer_addr) == 1);

    lv_obj_delete(viewer);

    // The occluder outlives the viewer. Any surviving callback keyed to the
    // freed viewer detonates when the occluder is itself deleted.
    CHECK(callbacks_pointing_at(occluder, viewer_addr) == 0);
    CHECK(lv_obj_get_event_count(occluder) == baseline);

    // The order the field crash actually took: occluder destroyed after the
    // viewer, inside one obj_delete_core recursion over the shared parent.
    lv_obj_delete(parent);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "gcode viewer: deleting the occluder first leaves no reference to walk",
                 "[gcode_viewer][occluder][lifetime][1347]") {
    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    REQUIRE(parent != nullptr);
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(parent);
    REQUIRE(viewer != nullptr);
    lv_obj_t* occluder = lv_obj_create(parent);
    REQUIRE(occluder != nullptr);

    helix::ui::gcode_viewer_set_bottom_occluder(viewer, occluder);

    // Reverse order. The occluder's own handler must clear the viewer's stored
    // pointer, or the viewer's delete path below walks freed memory trying to
    // detach from it (a UAF ASAN would catch; benign-looking otherwise).
    lv_obj_delete(occluder);
    lv_obj_delete(viewer);

    SUCCEED("both destruction orders complete without touching freed memory");
}

TEST_CASE_METHOD(LVGLTestFixture, "gcode viewer: replacing the occluder detaches the old one",
                 "[gcode_viewer][occluder][lifetime][1347]") {
    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    REQUIRE(parent != nullptr);
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(parent);
    REQUIRE(viewer != nullptr);
    lv_obj_t* first = lv_obj_create(parent);
    lv_obj_t* second = lv_obj_create(parent);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);

    const uintptr_t viewer_addr = reinterpret_cast<uintptr_t>(viewer);

    helix::ui::gcode_viewer_set_bottom_occluder(viewer, first);
    REQUIRE(callbacks_pointing_at(first, viewer_addr) == 1);

    // A strip swapped out must stop reporting, or its later delete clears a
    // reference that now belongs to the replacement.
    helix::ui::gcode_viewer_set_bottom_occluder(viewer, second);
    CHECK(callbacks_pointing_at(first, viewer_addr) == 0);
    CHECK(callbacks_pointing_at(second, viewer_addr) == 1);

    lv_obj_delete(parent);
}
