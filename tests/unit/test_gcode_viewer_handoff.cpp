// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_layer_renderer_test_access.h"
#include "../test_helpers/print_status_preview_fixture.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "gcode_preview_cache.h"
#include "print_preview_controller.h"
#include "printer_print_state.h"

#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

std::unique_ptr<helix::gcode::ParsedGCodeFile> make_minimal_gcode_file(const std::string& name) {
    auto file = std::make_unique<helix::gcode::ParsedGCodeFile>();
    file->filename = name;
    helix::gcode::Layer layer;
    layer.z_height = 0.2f;
    helix::gcode::ToolpathSegment seg;
    seg.start = {0.0f, 0.0f, 0.2f};
    seg.end = {10.0f, 0.0f, 0.2f};
    seg.is_extrusion = true;
    layer.segments.push_back(seg);
    layer.bounding_box.expand(seg.start);
    layer.bounding_box.expand(seg.end);
    file->global_bounding_box.expand(seg.start);
    file->global_bounding_box.expand(seg.end);
    file->layers.push_back(std::move(layer));
    file->total_segments = 1;
    file->drawable_segments = 1;
    return file;
}

std::string plant_temp_gcode(const std::string& key) {
    const std::string dir = get_helix_cache_dir("gcode_temp");
    std::filesystem::create_directories(dir);
    const std::string path =
        dir + "/" + helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, key);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "G1 X10 Y0 E1\n";
    return path;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "GCodeViewer handoff: empty viewer parks nothing and drop rules clear the slot",
                 "[gcode_viewer][gcode_handoff]") {
    helix::test::ScopedCacheDir cache;
    lv_obj_t* src = helix::ui::gcode_viewer_create(test_screen());
    lv_obj_t* dst = helix::ui::gcode_viewer_create(test_screen());
    helix::ui::gcode_viewer_set_render_mode(src, helix::GcodeViewerRenderMode::Layer2D);
    helix::ui::gcode_viewer_set_render_mode(dst, helix::GcodeViewerRenderMode::Layer2D);

    // Unloaded viewer cannot park.
    CHECK_FALSE(helix::ui::gcode_viewer_park_handoff(src, "empty.gcode"));
    CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("empty.gcode"));

    auto park_fresh = [&](const std::string& key) {
        auto file = make_minimal_gcode_file(key);
        helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
        const std::string temp_path = plant_temp_gcode(key);
        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, key, temp_path));
        REQUIRE(helix::ui::gcode_viewer_has_handoff_for(key));
        REQUIRE(std::filesystem::exists(temp_path));
        return temp_path;
    };

    SECTION("filename mismatch discards the parked slot and reclaims its temp file") {
        const std::string temp_path = park_fresh("first.gcode");
        CHECK_FALSE(helix::ui::gcode_viewer_adopt_handoff(dst, "other.gcode"));
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("first.gcode"));
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(dst));
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    SECTION("explicit discard on failed/cancelled start drops the slot and temp file") {
        const std::string temp_path = park_fresh("cancelled.gcode");
        helix::ui::gcode_viewer_discard_handoff();
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("cancelled.gcode"));
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    SECTION("15s expiry timer clears an unconsumed slot and reclaims its temp file") {
        const std::string temp_path = park_fresh("expired.gcode");
        process_lvgl(14000);
        CHECK(helix::ui::gcode_viewer_has_handoff_for("expired.gcode"));
        process_lvgl(1500);
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("expired.gcode"));
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    SECTION("memory pressure (gcode_viewer_clear_all_active) drops the parked slot") {
        const std::string temp_path = park_fresh("pressure.gcode");
        helix::ui::gcode_viewer_clear_all_active();
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("pressure.gcode"));
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    SECTION("shutdown/printer switch (StaticSubjectRegistry::deinit_one) drops the parked slot") {
        const std::string temp_path = park_fresh("shutdown.gcode");
        REQUIRE(StaticSubjectRegistry::instance().deinit_one(
            "GcodeViewerHandoff", StaticSubjectRegistry::Scope::PrinterSwitch));
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("shutdown.gcode"));
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }
}

TEST_CASE_METHOD(print_status_preview_test::PrintStatusPreviewFixture,
                 "PrintPreviewController skips the 5s defer only when adopting a parked handoff",
                 "[print_status][gcode_handoff]") {
    constexpr const char* kFile = "pause_markers_demo.gcode";

    // Build a PrintPreviewController wired to a 2D viewer and active host.
    lv_obj_t* thumb = lv_image_create(test_screen());
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(test_screen());
    lv_obj_t* src = helix::ui::gcode_viewer_create(test_screen());
    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Layer2D);
    helix::ui::gcode_viewer_set_render_mode(src, helix::GcodeViewerRenderMode::Layer2D);

    PrintLifecycleState lifecycle;
    lifecycle.on_job_state_changed(helix::PrintJobState::PRINTING, helix::PrintOutcome::NONE,
                                   /*start_phase=*/1);
    REQUIRE(lifecycle.state() == PrintState::Preparing);
    REQUIRE(lifecycle.want_viewer());
    bool shown_viewer = false;
    helix::ui::PrintPreviewController controller(
        "TestPrintStatus", state_, lifecycle,
        helix::ui::PrintPreviewController::Host{
            .show_viewer = [&shown_viewer](bool on) { shown_viewer = on; },
            .parsed_file_loaded = []() {},
            .is_active = []() { return true; },
        });
    controller.set_api(api_.get());
    controller.attach_widgets(thumb, viewer, nullptr);

    state_.print_state().begin_preparing(helix::PrintJobRef{kFile, "", ""});

    SECTION("with a matching parked handoff, adopts immediately with zero downloads") {
        auto file = make_minimal_gcode_file(kFile);
        const helix::gcode::ParsedGCodeFile* original_ptr = file.get();
        helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
        const std::string temp_path = plant_temp_gcode(kFile);
        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));

        controller.ensure_current();

        CHECK(transfers_.held_count() == 0);
        CHECK(helix::ui::gcode_viewer_has_content(viewer));
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(src));
        CHECK(helix::ui::gcode_viewer_get_parsed_file(viewer) == original_ptr);
        CHECK(controller.gcode_displayed_file() == kFile);
        CHECK(shown_viewer);
        CHECK(helix::gcode::preview_cache_in_use(temp_path));

        controller.on_print_ended();
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    SECTION("without a handoff, keeps the 5s defer while preparing") {
        helix::ui::gcode_viewer_discard_handoff();
        controller.ensure_current();

        CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
        CHECK(transfers_.held_count() == 0);
        CHECK(controller.gcode_displayed_file().empty());
        controller.cancel_pending_load();
    }

    SECTION("in 3D mode, keeps the 5s defer on ensure_current and adopts when the timer fires") {
        helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Render3D);
        if (helix::ui::gcode_viewer_is_using_2d_mode(viewer)) {
            controller.detach_widgets();
            helix::ui::gcode_viewer_clear(viewer);
            helix::ui::gcode_viewer_clear(src);
            SKIP("3D GLES renderer unavailable in this build");
        }
        auto file = make_minimal_gcode_file(kFile);
        const helix::gcode::ParsedGCodeFile* original_ptr = file.get();
        helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
        const std::string temp_path = plant_temp_gcode(kFile);
        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));

        // ensure_current() must NOT adopt synchronously in 3D mode (lets
        // DetailView finish GL teardown + heap trim before PrintStatus builds
        // its own 3D mesh).
        controller.ensure_current();
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
        CHECK(helix::ui::gcode_viewer_has_handoff_for(kFile));

        // Once the 5s defer fires, load_for_viewing() adopts the parked file
        // with zero downloads.
        process_lvgl(5100);
        helix::test_access::gcode_viewer_wait_for_build(viewer);
        helix::ui::UpdateQueue::instance().drain_until_empty();

        CHECK(transfers_.held_count() == 0);
        CHECK(helix::ui::gcode_viewer_has_content(viewer));
        CHECK(helix::ui::gcode_viewer_get_parsed_file(viewer) == original_ptr);
        CHECK(controller.gcode_displayed_file() == kFile);

        controller.on_print_ended();
        CHECK_FALSE(std::filesystem::exists(temp_path));
    }

    SECTION("when /display/gcode_3d_enabled is false, try_adopt discards the parked slot") {
        auto* cfg = helix::Config::get_instance();
        const bool prev = cfg->get<bool>("/display/gcode_3d_enabled", true);
        cfg->set("/display/gcode_3d_enabled", false);

        auto file = make_minimal_gcode_file(kFile);
        helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
        const std::string temp_path = plant_temp_gcode(kFile);
        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));

        controller.ensure_current();
        cfg->set("/display/gcode_3d_enabled", prev);

        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff());
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
        CHECK_FALSE(std::filesystem::exists(temp_path));
        controller.cancel_pending_load();
    }

    SECTION("a full-parse handoff is declined when the destination viewer streams and frees its "
            "parse") {
        {
            helix::ScopedEnv force_stream("HELIX_GCODE_STREAMING", "on");
            auto file = make_minimal_gcode_file(kFile);
            helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
            const std::string temp_path = plant_temp_gcode(kFile);
            REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));

            CHECK_FALSE(helix::ui::gcode_viewer_adopt_handoff(viewer, kFile));
            CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
            // Backing file stays leased for streaming fetch until discarded/expired.
            CHECK(helix::ui::gcode_viewer_has_handoff_for(kFile));
            CHECK(std::filesystem::exists(temp_path));
        }

        // With streaming off, a second adopt still returns false — proving the
        // full ParsedGCodeFile was freed when declined, leaving only the file lease.
        helix::ScopedEnv no_stream("HELIX_GCODE_STREAMING", "off");
        CHECK_FALSE(helix::ui::gcode_viewer_adopt_handoff(viewer, kFile));
        helix::ui::gcode_viewer_discard_handoff();
    }

    SECTION("a full-parse handoff with unknown backing size (0) is declined") {
        auto file = make_minimal_gcode_file("nonexistent_backing_file.gcode");
        helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile));

        CHECK_FALSE(helix::ui::gcode_viewer_adopt_handoff(viewer, kFile));
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(viewer));
        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff());
    }

    SECTION("a streaming controller handoff is adopted without re-indexing") {
        helix::ScopedEnv force_stream("HELIX_GCODE_STREAMING", "on");
        const std::string temp_path = plant_temp_gcode(kFile);
        {
            std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
            out << ";LAYER:0\nG0 Z0.2\nG1 X10 Y0 E1\n;LAYER:1\nG0 Z0.4\nG1 X10 Y10 E2\n";
        }
        helix::ui::gcode_viewer_load_file(src, temp_path.c_str());
        REQUIRE(wait_until([&]() { return helix::ui::gcode_viewer_has_content(src); }, 5000));
        REQUIRE(helix::ui::gcode_viewer_get_parsed_file(src) == nullptr); // streaming, not full
        REQUIRE(helix::ui::gcode_viewer_get_layer_count(src) > 0);

        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, kFile, temp_path));
        CHECK_FALSE(helix::ui::gcode_viewer_has_content(src));

        std::string adopted_path;
        REQUIRE(helix::ui::gcode_viewer_adopt_handoff(viewer, kFile, &adopted_path));
        CHECK(adopted_path == temp_path);
        CHECK(helix::ui::gcode_viewer_has_content(viewer));
        CHECK(helix::ui::gcode_viewer_get_parsed_file(viewer) == nullptr);
        CHECK(helix::ui::gcode_viewer_get_layer_count(viewer) > 0);
        helix::ui::gcode_viewer_clear(viewer);
        std::filesystem::remove(temp_path);
    }

    controller.detach_widgets();
    helix::ui::gcode_viewer_clear(viewer);
    helix::ui::gcode_viewer_clear(src);
}

// Touch input on the gcode viewer: a tap names the object under the finger (or
// reports empty space), a drag is not a tap, and a held press reports through
// the long-press callback instead of the tap one.

using namespace helix::gcode;
using helix::GcodeViewerRenderMode;
using helix_test::ScopedPointerIndev;

namespace {

constexpr int kViewerX = 50;
constexpr int kViewerY = 40;
constexpr int kViewerSize = 200;

/// Two named objects on one layer, a flat 60 mm apart in Y.
std::unique_ptr<ParsedGCodeFile> make_two_object_file() {
    auto file = std::make_unique<ParsedGCodeFile>();
    file->filename = "two_objects.gcode";

    Layer layer;
    layer.z_height = 0.2f;
    const struct {
        const char* name;
        float y;
    } objects[] = {{"cube1", 20.0f}, {"cube2", 80.0f}};
    for (const auto& o : objects) {
        ToolpathSegment seg;
        seg.start = glm::vec3(10.0f, o.y, 0.2f);
        seg.end = glm::vec3(50.0f, o.y, 0.2f);
        seg.is_extrusion = true;
        seg.object_name_index = file->intern_object_name(o.name);
        layer.segments.push_back(seg);
        layer.bounding_box.expand(seg.start);
        layer.bounding_box.expand(seg.end);
        file->global_bounding_box.expand(seg.start);
        file->global_bounding_box.expand(seg.end);
    }
    layer.segment_count_extrusion = 2;
    file->layers.push_back(std::move(layer));
    file->total_segments = 2;
    file->drawable_segments = 2;
    return file;
}

struct Taps {
    std::vector<std::string> taps;
    std::vector<std::string> long_presses;
};

void on_tap(lv_obj_t*, const char* name, void* user_data) {
    static_cast<Taps*>(user_data)->taps.emplace_back(name);
}

void on_long_press(lv_obj_t*, const char* name, void* user_data) {
    static_cast<Taps*>(user_data)->long_presses.emplace_back(name);
}

/// A widget-local pixel the renderer resolves to @p name (or to nothing when
/// @p name is empty), found by scanning so the test does not restate the fit.
std::optional<lv_point_t> find_local_pixel(const GCodeLayerRenderer& renderer,
                                           const std::string& name) {
    for (int y = 0; y < kViewerSize; y += 2) {
        for (int x = 0; x < kViewerSize; x += 2) {
            const auto hit = renderer.pick_object_at(x, y);
            if (name.empty() ? !hit.has_value() : (hit && *hit == name)) {
                return lv_point_t{x, y};
            }
        }
    }
    return std::nullopt;
}

struct Fixture {
    lv_obj_t* viewer = nullptr;
    const GCodeLayerRenderer* renderer = nullptr;
    Taps taps;

    Fixture() {
        viewer = helix::ui::gcode_viewer_create(lv_screen_active());
        REQUIRE(viewer != nullptr);
        lv_obj_set_size(viewer, kViewerSize, kViewerSize);
        lv_obj_set_pos(viewer, kViewerX, kViewerY);
        lv_obj_update_layout(viewer);
        helix::ui::gcode_viewer_set_render_mode(viewer, GcodeViewerRenderMode::Layer2D);
        helix::ui::gcode_viewer_set_object_tap_callback(viewer, on_tap, &taps);
        helix::ui::gcode_viewer_set_object_long_press_callback(viewer, on_long_press, &taps);

        renderer = helix::test_access::gcode_viewer_budget_force_2d(viewer, make_two_object_file());
        REQUIRE(renderer != nullptr);
        auto& mutable_renderer = const_cast<GCodeLayerRenderer&>(*renderer);
        GCodeLayerRendererTestAccess::set_view_mode(mutable_renderer, ViewMode::TOP_DOWN);
        mutable_renderer.auto_fit();
        mutable_renderer.set_current_layer(0);
    }

    ~Fixture() {
        lv_obj_delete(viewer);
    }

    /// Screen coordinates for a widget-local pixel.
    static lv_point_t screen(lv_point_t local) {
        return {local.x + kViewerX, local.y + kViewerY};
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "each gesture on the viewer reports through the matching callback",
                 "[gcode_viewer][gcode][input][pick]") {
    enum class Gesture { Tap, Drag, Hold };
    const struct {
        const char* name;
        const char* at; // object under the finger, "" for empty space
        Gesture gesture;
        std::vector<std::string> taps;
        std::vector<std::string> long_presses;
    } rows[] = {
        {"tap on cube1", "cube1", Gesture::Tap, {"cube1"}, {}},
        {"tap on cube2", "cube2", Gesture::Tap, {"cube2"}, {}},
        {"tap on empty space", "", Gesture::Tap, {""}, {}},
        {"a press that travels", "cube1", Gesture::Drag, {}, {}},
        {"a held press", "cube2", Gesture::Hold, {}, {"cube2"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        Fixture f;
        const auto local = find_local_pixel(*f.renderer, row.at);
        REQUIRE(local.has_value());

        ScopedPointerIndev indev;
        const lv_point_t p = Fixture::screen(*local);
        int end_x = p.x;
        indev.press(p.x, p.y);
        if (row.gesture == Gesture::Drag) {
            end_x += 40;
            indev.move(end_x, p.y);
        } else if (row.gesture == Gesture::Hold) {
            lv_tick_inc(1100);
            lv_timer_handler_safe();
        }
        indev.release(end_x, p.y);

        CHECK(f.taps.taps == row.taps);
        CHECK(f.taps.long_presses == row.long_presses);
    }
}
