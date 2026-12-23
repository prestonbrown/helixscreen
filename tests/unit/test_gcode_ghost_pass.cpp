// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "gcode_selection_style.h"

#include <algorithm>
#include <chrono>
#include <glm/glm.hpp>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

// The ghost pass draws on a background thread from a snapshot taken at its spawn. These
// assert properties, not golden bytes, except where determinism is the property.

namespace {

constexpr int kCanvas = 200;
constexpr size_t kBufBytes = static_cast<size_t>(kCanvas) * kCanvas * 4;

/// Two stacked objects, tall enough that a mid-stack current layer leaves a real
/// ghost above it.
ParsedGCodeFile make_two_object_tower(int layer_count) {
    ParsedGCodeFile gcode;
    const int16_t left = gcode.intern_object_name("left_box");
    const int16_t right = gcode.intern_object_name("right_box");

    for (int i = 0; i < layer_count; ++i) {
        Layer layer;
        const float z = 0.2f * static_cast<float>(i + 1);
        layer.z_height = z;

        auto ring = [&](int16_t obj, float x0, float x1) {
            const glm::vec3 c[4] = {{x0, 20.0f, z}, {x1, 20.0f, z}, {x1, 55.0f, z}, {x0, 55.0f, z}};
            for (int k = 0; k < 4; ++k) {
                ToolpathSegment seg;
                seg.start = c[k];
                seg.end = c[(k + 1) % 4];
                seg.is_extrusion = true;
                seg.object_name_index = obj;
                layer.segments.push_back(seg);
                layer.bounding_box.expand(seg.start);
                layer.bounding_box.expand(seg.end);
            }
        };
        ring(left, 15.0f, 45.0f);
        ring(right, 55.0f, 85.0f);

        layer.segment_count_extrusion = 8;
        gcode.layers.push_back(std::move(layer));
        gcode.total_segments += 8;
    }

    gcode.global_bounding_box.expand(glm::vec3(15.0f, 20.0f, 0.2f));
    gcode.global_bounding_box.expand(
        glm::vec3(85.0f, 55.0f, 0.2f * static_cast<float>(layer_count)));
    return gcode;
}

void configure(GCodeLayerRenderer& r, ParsedGCodeFile& gcode, bool ghost) {
    r.set_gcode(&gcode);
    r.set_ssao_enabled(false);      // isolate the ghost from the shading pass
    r.set_antialias_enabled(false); // and from the AA fringe, now a separate flag
    r.set_extrusion_color(lv_color_hex(0x3060C0));
    r.set_ghost_mode(ghost);
    r.set_canvas_size(kCanvas, kCanvas);
}

/// Pump frames until the solid cache and the background ghost thread have both
/// settled. Bounded by WALL CLOCK, not by an iteration count: the ghost build
/// finishes on another thread, this loop spins far faster than that thread runs,
/// and a fixed 2000-iteration ceiling trips on a loaded machine long before the
/// worker is actually late. Once there is nothing left to draw, yield instead of
/// spinning so the worker gets the CPU.
template <typename Frame> void settle(GCodeLayerRenderer& r, Frame&& frame) {
    const auto start = std::chrono::steady_clock::now();
    // Wall clock, so it is a budget for the WORKER GETTING CPU, not for the work.
    // `make test-run` fans out 96 shards over 32 cores, so this thread is ~3x
    // oversubscribed and the ghost worker can simply not be scheduled for a long
    // stretch; at 10s this went red roughly one full run in three, always here,
    // always with needs_more_frames() already false and only the worker
    // outstanding. Generous rather than tight on purpose: the failure this guards
    // is a worker that never finishes, which a longer budget still catches, while
    // a tight one mostly reports how busy the box was.
    const auto deadline = start + std::chrono::seconds(60);
    long frames = 0;
    long spawns = 0;
    bool was_running = false;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!r.needs_more_frames() && !r.is_ghost_build_running()) {
            break;
        }
        frame();
        ++frames;
        // render() restarts the ghost build whenever the cache is invalid and no
        // thread is running, so a rising edge here separates "the worker was
        // starved" from "the worker kept being respawned".
        const bool running = r.is_ghost_build_running();
        if (running && !was_running) {
            ++spawns;
        }
        was_running = running;
        if (!r.needs_more_frames() && running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    // INFO, not UNSCOPED_INFO: an unscoped message is discarded by the NEXT
    // assertion whether it passes or fails, so the needs_more_frames() check
    // below would eat it and the is_ghost_build_running() failure — the one
    // that actually happens — would report with no diagnostic at all. A
    // scoped message survives every assertion in this function.
    INFO("settle: " << ms << "ms " << frames << " frames " << spawns
                    << " ghost spawn(s) needs_more=" << r.needs_more_frames()
                    << " running=" << r.is_ghost_build_running());
    REQUIRE_FALSE(r.needs_more_frames()); // never settled: harness bug
    REQUIRE_FALSE(r.is_ghost_build_running());
}

/// Drive until BOTH the solid cache and the ghost thread have settled, then take
/// one clean blit. The clear before the final frame matters for the same reason
/// it does in the SSAO tests: the blits composite, and a build that takes a
/// different number of frames would otherwise differ on partial-alpha pixels.
void drive_with_ghost(GCodeLayerRenderer& r, lv_obj_t* canvas, uint8_t* buf) {
    lv_obj_update_layout(canvas);
    auto frame = [&]() {
        lv_layer_t layer;
        lv_area_t clip = {0, 0, kCanvas - 1, kCanvas - 1};
        lv_canvas_init_layer(canvas, &layer);
        r.render(&layer, &clip);
        lv_canvas_finish_layer(canvas, &layer);
        lv_timer_handler_safe();
    };
    for (int i = 0; i < 3; ++i) {
        frame();
    }
    settle(r, frame);
    // One more pass so the finished ghost buffer is copied in and composited.
    frame();
    std::fill(buf, buf + kBufBytes, uint8_t{0});
    frame();
}

std::vector<uint8_t> snapshot(const uint8_t* buf) {
    return std::vector<uint8_t>(buf, buf + kBufBytes);
}

size_t differing_pixels(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    REQUIRE(a.size() == b.size());
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i += 4) {
        if (a[i] != b[i] || a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2] || a[i + 3] != b[i + 3]) {
            ++n;
        }
    }
    return n;
}

size_t painted_pixels(const std::vector<uint8_t>& px) {
    size_t n = 0;
    for (size_t i = 3; i < px.size(); i += 4) {
        if (px[i] != 0) {
            ++n;
        }
    }
    return n;
}

/// Count pixels whose colour is close to `rgb`, allowing for the ghost's wash
/// and the renderer's depth shading.
size_t near_hue(const std::vector<uint8_t>& px, uint8_t r, uint8_t g, uint8_t b, int tol) {
    size_t n = 0;
    for (size_t i = 0; i < px.size(); i += 4) {
        if (px[i + 3] == 0) {
            continue;
        }
        // ARGB8888 in memory is B, G, R, A.
        if (std::abs(static_cast<int>(px[i + 2]) - r) <= tol &&
            std::abs(static_cast<int>(px[i + 1]) - g) <= tol &&
            std::abs(static_cast<int>(px[i + 0]) - b) <= tol) {
            ++n;
        }
    }
    return n;
}

struct GhostCanvasFixture : LVGLTestFixture {
    GhostCanvasFixture() {
        canvas = lv_canvas_create(test_screen());
        REQUIRE(canvas != nullptr);
        lv_canvas_set_buffer(canvas, buf, kCanvas, kCanvas, LV_COLOR_FORMAT_ARGB8888);
    }

    /// One settled image of `gcode` from a fresh renderer.
    std::vector<uint8_t> draw(ParsedGCodeFile& gcode, bool ghost, int layer,
                              const std::unordered_set<std::string>& excluded = {}) {
        GCodeLayerRenderer r;
        configure(r, gcode, ghost);
        r.set_current_layer(layer);
        r.set_excluded_objects(excluded);
        drive_with_ghost(r, canvas, buf);
        return snapshot(buf);
    }

    lv_obj_t* canvas = nullptr;
    static inline uint8_t buf[kBufBytes];
};

} // namespace

TEST_CASE_METHOD(GhostCanvasFixture, "ghost mode draws the layers above the current one",
                 "[layer_renderer][ghost]") {
    auto gcode = make_two_object_tower(30);
    const auto without = draw(gcode, /*ghost=*/false, 10);
    const auto with = draw(gcode, /*ghost=*/true, 10);
    INFO("painted without ghost: " << painted_pixels(without)
                                   << ", with ghost: " << painted_pixels(with));
    REQUIRE(painted_pixels(with) > painted_pixels(without));
}

TEST_CASE_METHOD(GhostCanvasFixture, "an excluded object is hatched in the ghost too",
                 "[layer_renderer][ghost]") {
    auto gcode = make_two_object_tower(30);
    // Layer 0 is solid and carries its own stripes, so only the ghost's stripes separate the
    // two images. The ghost blits faded, hence red-dominant rather than the exact hatch hue.
    auto red_dominant = [](const std::vector<uint8_t>& px) {
        size_t n = 0;
        for (size_t i = 0; i < px.size(); i += 4) {
            const int b = px[i], g = px[i + 1], r = px[i + 2];
            n += (px[i + 3] != 0 && r > 8 && r > 2 * g && r > 2 * b);
        }
        return n;
    };
    const size_t red_without = red_dominant(draw(gcode, false, 0, {"left_box"}));
    const size_t red_with = red_dominant(draw(gcode, true, 0, {"left_box"}));
    INFO("red-dominant pixels without ghost=" << red_without << " with ghost=" << red_with);
    CHECK(red_with > red_without);
}

TEST_CASE_METHOD(GhostCanvasFixture, "an excluded object is hatched in the solid cache",
                 "[layer_renderer][exclude]") {
    auto gcode = make_two_object_tower(30);
    const uint32_t hatch = selection::Palette{}.excluded;
    auto hatched = [hatch](const std::vector<uint8_t>& px) {
        return near_hue(px, (hatch >> 16) & 0xFF, (hatch >> 8) & 0xFF, hatch & 0xFF, 20);
    };
    CHECK(hatched(draw(gcode, false, 29)) == 0);
    CHECK(hatched(draw(gcode, false, 29, {"left_box"})) > 0);
}

TEST_CASE_METHOD(GhostCanvasFixture, "the ghost worker uses the selection as of its spawn",
                 "[layer_renderer][ghost]") {
    // The worker takes SelectionState BY VALUE at std::thread construction
    // rather than reading the member, so the main thread can rebuild its index
    // map mid-render without tearing what the worker sees. This does not prove
    // the absence of a race - only a sanitizer run does that - but it does pin
    // the observable half: a selection set before the build must be reflected,
    // and each rebuild must pick up the current one rather than a stale copy.
    auto gcode = make_two_object_tower(30);
    GCodeLayerRenderer r;
    configure(r, gcode, true);
    r.set_current_layer(0);
    r.set_excluded_objects({"left_box"});
    drive_with_ghost(r, canvas, buf);
    const auto left_excluded = snapshot(buf);

    // Swap which object is excluded. This invalidates the ghost and respawns the
    // worker, which must see the NEW set.
    r.set_excluded_objects({"right_box"});
    drive_with_ghost(r, canvas, buf);
    const auto right_excluded = snapshot(buf);

    INFO("pixels differing between the two exclusions: " << differing_pixels(left_excluded,
                                                                             right_excluded));
    CHECK(differing_pixels(left_excluded, right_excluded) > 0);

    // And going back reproduces the first image exactly, which a stale captured
    // copy would not.
    r.set_excluded_objects({"left_box"});
    drive_with_ghost(r, canvas, buf);
    CHECK(differing_pixels(left_excluded, snapshot(buf)) == 0);
}

TEST_CASE_METHOD(GhostCanvasFixture,
                 "main-thread setters during a ghost build do not race the worker",
                 "[layer_renderer][ghost][threading]") {
    // This test exists to be run under ThreadSanitizer. Green here proves very
    // little on its own; the point is that it drives the interleaving that the
    // snapshot was introduced to make safe.
    //
    // A worker that captured color_extrusion_, tool_palette_ and the transform
    // itself, at thread start, would read them precisely when the main thread is
    // free to be writing: set_extrusion_color(), set_scale(), set_offset(),
    // set_content_offset_y() and set_canvas_size() write without joining first.
    //
    // capture_ghost_snapshot() runs on the spawning thread and the worker reads
    // nothing but its own copy, so the writes below cannot be observed by it at
    // all.
    auto gcode = make_two_object_tower(60);
    GCodeLayerRenderer r;
    configure(r, gcode, /*ghost=*/true);
    r.set_current_layer(0);
    lv_obj_update_layout(canvas);

    auto frame = [&]() {
        lv_layer_t layer;
        lv_area_t clip = {0, 0, kCanvas - 1, kCanvas - 1};
        lv_canvas_init_layer(canvas, &layer);
        r.render(&layer, &clip);
        lv_canvas_finish_layer(canvas, &layer);
        lv_timer_handler_safe();
    };

    // Get past warm-up so the ghost worker is actually spawned.
    for (int i = 0; i < 4; ++i) {
        frame();
    }

    // Hammer the setters that write without joining, for a FIXED number of
    // rounds rather than "until the build finishes". Several of them invalidate
    // the ghost, so a wait-for-completion loop here would never converge: each
    // round respawns the worker it is waiting on, so such a loop spins to its
    // guard and passes alongside other cases purely on timing.
    constexpr int kRounds = 150;
    for (int i = 1; i <= kRounds; ++i) {
        r.set_extrusion_color(lv_color_hex(i & 1 ? 0x3060C0 : 0xC06030));
        r.set_scale(1.0f + static_cast<float>(i % 7) * 0.01f);
        r.set_offset(static_cast<float>(i % 5), static_cast<float>(i % 3));
        r.set_content_offset_y(static_cast<float>(i % 3) * 0.05f);
        frame();
    }

    // Stop mutating, then let both the cache and the worker settle.
    r.set_extrusion_color(lv_color_hex(0x3060C0));
    r.set_scale(1.0f);
    r.set_offset(0.0f, 0.0f);
    r.set_content_offset_y(0.0f);

    settle(r, frame);
    frame();
    std::fill(buf, buf + kBufBytes, uint8_t{0});
    frame();
    CHECK(painted_pixels(snapshot(buf)) > 0);
}
