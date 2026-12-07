// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_status_preview_fixture.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "gcode_parser.h"
#include "gcode_preview_cache.h"
#include "print_preview_controller.h"
#include "printer_print_state.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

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
                 "GCodeViewer handoff: move-only transfer moves ParsedGCodeFile without copying",
                 "[gcode_viewer][gcode_handoff]") {
    helix::test::ScopedCacheDir cache;
    lv_obj_t* src = helix::ui::gcode_viewer_create(test_screen());
    lv_obj_t* dst = helix::ui::gcode_viewer_create(test_screen());
    REQUIRE(src != nullptr);
    REQUIRE(dst != nullptr);

    // Keep 2D mode so adopt does not spawn a background 3D build thread.
    helix::ui::gcode_viewer_set_render_mode(src, helix::GcodeViewerRenderMode::Layer2D);
    helix::ui::gcode_viewer_set_render_mode(dst, helix::GcodeViewerRenderMode::Layer2D);

    int cleared = 0;
    helix::ui::gcode_viewer_set_clear_callback(
        src, [](lv_obj_t*, void* ud) { ++(*static_cast<int*>(ud)); }, &cleared);

    int loaded = 0;
    bool loaded_ok = false;
    struct LoadTrack {
        int* count;
        bool* ok;
    } track{&loaded, &loaded_ok};
    helix::ui::gcode_viewer_set_load_callback(
        dst,
        [](lv_obj_t*, void* ud, bool success) {
            auto* t = static_cast<LoadTrack*>(ud);
            ++(*t->count);
            *t->ok = success;
        },
        &track);

    auto file = make_minimal_gcode_file("subdir/part.gcode");
    const helix::gcode::ParsedGCodeFile* original_ptr = file.get();
    helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
    REQUIRE(helix::ui::gcode_viewer_has_content(src));
    REQUIRE(helix::ui::gcode_viewer_get_parsed_file(src) == original_ptr);

    const std::string temp_path = plant_temp_gcode("subdir/part.gcode");
    REQUIRE(helix::ui::gcode_viewer_park_handoff(src, "subdir/part.gcode", temp_path));

    // Source is cleared immediately so only one copy lives in RAM.
    CHECK_FALSE(helix::ui::gcode_viewer_has_content(src));
    CHECK(helix::ui::gcode_viewer_get_parsed_file(src) == nullptr);
    CHECK(cleared == 1);
    CHECK(helix::ui::gcode_viewer_has_handoff_for("subdir/part.gcode"));
    CHECK(helix::gcode::preview_cache_in_use(temp_path));

    // Adoption moves the exact same ParsedGCodeFile pointer into dst.
    std::string adopted_path;
    REQUIRE(helix::ui::gcode_viewer_adopt_handoff(dst, "subdir/part.gcode", &adopted_path));
    CHECK(adopted_path == temp_path);
    CHECK_FALSE(helix::ui::gcode_viewer_has_handoff_for("subdir/part.gcode"));
    CHECK(helix::ui::gcode_viewer_has_content(dst));
    CHECK(helix::ui::gcode_viewer_get_parsed_file(dst) == original_ptr);
    CHECK(loaded == 1);
    CHECK(loaded_ok);
    // Adopting transfers lease responsibility to caller without unlinking the file.
    CHECK(std::filesystem::exists(temp_path));

    helix::ui::gcode_viewer_clear(dst);
}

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

    SECTION("a parked slot for a different file is discarded on ensure_current") {
        auto file = make_minimal_gcode_file("other.gcode");
        helix::test_access::gcode_viewer_install_loaded_file(src, std::move(file));
        const std::string other_temp = plant_temp_gcode("other.gcode");
        REQUIRE(helix::ui::gcode_viewer_park_handoff(src, "other.gcode", other_temp));
        REQUIRE(helix::ui::gcode_viewer_has_handoff_for("other.gcode"));

        controller.ensure_current();

        CHECK_FALSE(helix::ui::gcode_viewer_has_handoff());
        CHECK_FALSE(std::filesystem::exists(other_temp));
        controller.cancel_pending_load();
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
