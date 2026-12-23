// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_bed_mesh.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/bed_mesh_panel_test_access.h"
#include "../test_helpers/subject_notifications.h"
#include "app_globals.h"
#include "bed_mesh_render_thread.h"
#include "bed_mesh_renderer.h"
#include "bed_mesh_state.h"
#include "bed_mesh_stats.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "ui/ui_widget_helpers.h"

#include <atomic>
#include <chrono>
#include <thread>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ui::BedMeshPanelTestAccess;

// BedMeshPanel::canvas_ survives the in-place rebuild an orientation flip makes of
// overlay_content (#1229): the old widgets are deleted async, so a late delete must not
// clear a canvas_ already rewired. Hand-built trees stand in for the XML.

namespace {

lv_obj_t* make_named(lv_obj_t* parent, const char* name) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_set_name(obj, name);
    return obj;
}

bool has_event_cb(lv_obj_t* obj, lv_event_cb_t cb) {
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); ++i) {
        if (lv_event_dsc_get_cb(lv_obj_get_event_dsc(obj, i)) == cb) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a STALE canvas's delete does not clobber an already-rewired canvas_",
                 "[bed_mesh][canvas][1229]") {
    // TEST_MIRROR_OK: the re-wire itself is NOT reimplemented — every wire below
    // goes through BedMeshPanelTestAccess::wire(), i.e. the production
    // wire_canvas_and_content() that rewire_after_orientation_flip() calls. Only
    // the surrounding XML <if> rebuild is staged by hand, since it needs a live
    // overlay_root_ + Moonraker API.
    // Mirrors what a real orientation flip does: rewire_after_orientation_flip()
    // re-wires canvas_ to a brand-new widget SYNCHRONOUSLY (LVGL's FIFO
    // observer order guarantees this runs right after the XML <if>'s own
    // rebuild), but the OLD canvas's condemned-sink deletion is asynchronous
    // and lands on a LATER tick. That late delete must leave the CURRENT,
    // perfectly valid canvas_ alone.
    BedMeshPanel panel;
    lv_obj_t* content_a = make_named(test_screen(), "overlay_content");
    lv_obj_t* old_canvas = make_named(content_a, "bed_mesh_canvas");
    REQUIRE(BedMeshPanelTestAccess::wire(panel, content_a));
    REQUIRE(BedMeshPanelTestAccess::canvas(panel) == old_canvas);

    // Simulate the rebuild: a fresh overlay_content/bed_mesh_canvas pair, as
    // xml_frag_expand builds for the other <if> branch, wired the same way
    // rewire_after_orientation_flip() does.
    lv_obj_t* content_b = make_named(test_screen(), "overlay_content");
    lv_obj_t* new_canvas = make_named(content_b, "bed_mesh_canvas");
    REQUIRE(BedMeshPanelTestAccess::wire(panel, content_b));
    REQUIRE(BedMeshPanelTestAccess::canvas(panel) == new_canvas);

    // The OLD canvas's delete arrives late (as it would from the condemned
    // sink's async delete) - it must not affect the already-rewired canvas_.
    lv_obj_delete(old_canvas);
    CHECK(BedMeshPanelTestAccess::canvas(panel) == new_canvas);

    // Sanity: the NEW (current) canvas's own delete still correctly nulls it.
    lv_obj_delete(new_canvas);
    CHECK(BedMeshPanelTestAccess::canvas(panel) == nullptr);

    lv_obj_delete(content_a);
    lv_obj_delete(content_b);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a wired overlay_content outliving the panel keeps no callback into it",
                 "[bed_mesh][canvas][1229]") {
    // wire_canvas_and_content() registers on_content_size_changed with
    // user_data=this. Whenever overlay_content outlives the panel, that
    // registration is a dangling `this`: the next layout pass to resize the
    // widget calls apply_portrait_canvas_height() on freed memory, reads
    // overlay_root_ out of it, and writes through whatever that garbage
    // resolves to — heap corruption that detonates far from here.
    // overlay_root_ is null on every path that wires without create() and on
    // any teardown that clears the root first, so the destructor cannot find
    // the registration through it.
    lv_obj_t* content = make_named(test_screen(), "overlay_content");
    make_named(content, "bed_mesh_canvas");

    {
        BedMeshPanel panel;
        REQUIRE(BedMeshPanelTestAccess::wire(panel, content));
        REQUIRE(has_event_cb(content, BedMeshPanelTestAccess::content_size_changed_cb()));
    } // panel destroyed; content deliberately outlives it

    CHECK_FALSE(has_event_cb(content, BedMeshPanelTestAccess::content_size_changed_cb()));
}

using helix::mesh::BedMeshRenderThread;

TEST_CASE("BedMeshRenderThread multiple rapid requests do not deadlock", "[bed_mesh][slow]") {
    BedMeshRenderThread thread;
    thread.start(64, 64);

    // Fire many requests rapidly -- they should coalesce
    for (int i = 0; i < 100; i++) {
        thread.request_render();
    }

    // The thread should still be alive and responsive
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(thread.is_running());

    thread.stop();
}

namespace {
struct MeshFixture {
    bed_mesh_renderer_t* renderer = bed_mesh_renderer_create();
    float rows[3][3] = {{0.f, 0.1f, 0.f}, {0.1f, 0.2f, 0.1f}, {0.f, 0.1f, 0.f}};
    MeshFixture() {
        const float* p[3] = {rows[0], rows[1], rows[2]};
        bed_mesh_renderer_set_mesh_data(renderer, p, 3, 3);
    }
    ~MeshFixture() {
        bed_mesh_renderer_destroy(renderer);
    }
};

bool wait_for_frames(BedMeshRenderThread& t, std::atomic<int>& frames, int n) {
    for (int i = 0; i < 400 && frames.load() < n; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return frames.load() >= n;
}
} // namespace

TEST_CASE("BedMeshRenderThread keeps two buffers, hands out none before a render and frees "
          "them on stop",
          "[bed_mesh][slow]") {
    BedMeshRenderThread thread;
    std::atomic<int> callback_count{0};
    thread.set_frame_ready_callback([&callback_count]() { callback_count++; });
    REQUIRE(thread.resident_buffer_count() == 0);
    thread.start(64, 48);
    REQUIRE(thread.is_running());
    REQUIRE(thread.resident_buffer_count() == 2);
    CHECK_FALSE(thread.has_ready_buffer());
    CHECK(thread.acquire_frame() == nullptr);
    CHECK(thread.last_render_time_ms() == Catch::Approx(0.0f));

    thread.stop(); // joins the worker
    CHECK_FALSE(thread.is_running());
    CHECK(thread.resident_buffer_count() == 0);
    CHECK(thread.acquire_frame() == nullptr);
    CHECK(callback_count.load() == 0); // no renderer, so no frame was ever ready
}

TEST_CASE("BedMeshRenderThread acquire_frame hands over each frame once without copying",
          "[bed_mesh][slow]") {
    MeshFixture mesh;
    BedMeshRenderThread thread;
    std::atomic<int> frames{0};
    thread.set_renderer(mesh.renderer);
    thread.set_frame_ready_callback([&frames]() { frames++; });
    thread.start(64, 48);

    thread.request_render();
    REQUIRE(wait_for_frames(thread, frames, 1));

    const auto* first = thread.acquire_frame();
    REQUIRE(first != nullptr);
    REQUIRE(first->width() == 64);
    REQUIRE(thread.resident_buffer_count() == 2);

    SECTION("no new frame: same buffer, nothing moves") {
        for (int i = 0; i < 5; i++) {
            REQUIRE(thread.acquire_frame() == first);
        }
    }

    SECTION("a new frame is picked up once, in the other buffer") {
        thread.request_render();
        REQUIRE(wait_for_frames(thread, frames, 2));
        const auto* second = thread.acquire_frame();
        REQUIRE(second != nullptr);
        REQUIRE(second != first);
        REQUIRE(thread.acquire_frame() == second);
        REQUIRE(thread.resident_buffer_count() == 2);
    }

    SECTION("the consumer's buffer is not written while a render is pending") {
        const auto* shown = thread.acquire_frame();
        std::vector<uint8_t> snapshot(shown->data(), shown->data() + shown->stride() * 48);
        // A different mesh makes any stray write into the shown buffer change its bytes.
        {
            std::lock_guard<std::mutex> lock(thread.render_mutex());
            mesh.rows[1][1] = 0.9f;
            mesh.rows[0][0] = -0.4f;
            const float* p[3] = {mesh.rows[0], mesh.rows[1], mesh.rows[2]};
            bed_mesh_renderer_set_mesh_data(mesh.renderer, p, 3, 3);
        }
        // Rendering finishes into the other buffer and then stalls until acquire_frame().
        for (int i = 0; i < 3; i++) {
            thread.request_render();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        REQUIRE(std::equal(snapshot.begin(), snapshot.end(), shown->data()));
        REQUIRE(frames.load() == 2);
    }

    thread.stop();
}

// compute_mesh_stats, and BedMeshState publishing the active mesh with no panel.

using namespace helix;
using nlohmann::json;

namespace {

struct BedMeshStateFixture : public LVGLUITestFixture {
    BedMeshStateFixture()
        : mock(MoonrakerClientMock::PrinterType::VORON_24), mock_api(mock, state()) {
        BedMeshState::instance().deinit_subjects();
        BedMeshState::instance().init_subjects();
    }
    ~BedMeshStateFixture() override {
        BedMeshState::instance().deinit_subjects();
        mock.stop_temperature_simulation();
        mock.disconnect();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    static std::string text(const char* name) {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
    }
    static int number(const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    }

    MoonrakerClientMock mock;
    MoonrakerAPI mock_api;
};

json mesh_frame(const json& matrix, const char* profile) {
    return {{"bed_mesh",
             {{"profile_name", profile},
              {"probed_matrix", matrix},
              {"mesh_min", {10.0, 20.0}},
              {"mesh_max", {110.0, 220.0}},
              {"profiles", {{"default", json::object()}, {"cold", json::object()}}}}}};
}

} // namespace

TEST_CASE_METHOD(BedMeshStateFixture, "BedMeshState publishes a mesh frame with no panel",
                 "[bed_mesh][mesh_stats]") {
    BedMeshState::instance().attach(&mock_api);
    CHECK(number("bed_mesh_available") == 0);
    const int version = number("bed_mesh_version");
    SubjectNotifications dimensions(lv_xml_get_subject(nullptr, "bed_mesh_dimensions"));

    mock.dispatch_status_update(mesh_frame(
        json::array({json::array({0.0, 0.1, 0.3}), json::array({-0.1, 0.05, 0.15})}), "adaptive"));
    drain();

    CHECK(number("bed_mesh_available") == 1);
    CHECK(text("bed_mesh_profile_name") == "adaptive");
    CHECK(text("bed_mesh_dimensions") == "3x2 points");
    CHECK(dimensions.count == 1);
    CHECK(text("bed_mesh_variance") == "0.400 mm");
    CHECK(text("bed_mesh_max_value") == "0.300 mm");
    CHECK(text("bed_mesh_min_value") == "-0.100 mm");
    CHECK(text("bed_mesh_max_coord") == "[110, 20]");
    CHECK(text("bed_mesh_min_coord") == "[10, 220]");
    CHECK(number("bed_mesh_profile_count") == 2);
    CHECK(number("bed_mesh_version") > version);
    CHECK(BedMeshState::instance().stats().range == Catch::Approx(0.4f));
}

TEST_CASE_METHOD(BedMeshStateFixture, "BedMeshState reads Klipper's [[]] as no mesh",
                 "[bed_mesh][mesh_stats]") {
    BedMeshState::instance().attach(&mock_api);
    mock.dispatch_status_update(mesh_frame(json::array({json::array({0.0, 0.2})}), "default"));
    drain();
    REQUIRE(number("bed_mesh_available") == 1);

    mock.dispatch_status_update(mesh_frame(json::array({json::array()}), "default"));
    drain();

    CHECK(number("bed_mesh_available") == 0);
    CHECK(text("bed_mesh_max_value") == "--");
    CHECK(text("bed_mesh_variance").empty());
    CHECK_FALSE(BedMeshState::instance().stats().loaded);
}
