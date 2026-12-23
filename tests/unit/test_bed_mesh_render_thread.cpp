// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// BedMeshRenderThread's lifecycle, double buffering and request coalescing.

#include "bed_mesh_render_thread.h"
#include "bed_mesh_renderer.h"

#include <atomic>
#include <chrono>
#include <thread>

#include "../catch_amalgamated.hpp"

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
