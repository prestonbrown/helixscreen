// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_layer_renderer_test_access.h"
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
    static constexpr uint32_t hatch = selection::Palette{}.excluded;
    auto hatched = [](const std::vector<uint8_t>& px) {
        return near_hue(px, (hatch >> 16) & 0xFF, (hatch >> 8) & 0xFF, hatch & 0xFF, 20);
    };
    CHECK(hatched(draw(gcode, false, 29)) == 0);
    CHECK(hatched(draw(gcode, false, 29, {"left_box"})) > 0);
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

// The ghost worker's completion must stay visible to the main thread.
//
// ghost_thread_running_ is written from two threads: the spawner sets it, and
// the worker clears it on every exit path. That is only safe while the
// spawner's store is ordered BEFORE the thread exists. Claim it afterwards —
// `t = std::thread(...); running.store(true);` — and std::thread is free to
// run the whole body first, so the store lands on top of the worker's clear
// and strands the flag set.
//
// Nothing recovers from that within a view. render() gates the respawn on the
// flag being clear, so the ghost never rebuilds; ui_gcode_viewer keeps
// "Building preview: N%" up and holds frame_complete false.
//
// The window is one instruction wide, measured at 0.3-0.5% of spawns on a
// 32-core host, so a single spawn proves nothing and this repeats it: at 2000
// spawns a re-broken ordering is caught with ~99.9% probability. Correctly
// ordered, it cannot fail at any count — the store then happens-before the
// thread body by std::thread's own guarantee, so the worker's clear is always
// the last write.

namespace {

/// Small on purpose: every spawn memsets this buffer on the main thread, and
/// the quantity under test is the spawn count, not the pixels.
constexpr int kThreadCanvas = 64;

/// Enough layers that start_background_ghost_render() has work to hand over —
/// it returns without spawning when the layer count is zero.
constexpr int kLayers = 3;

/// Spawns per run. Sized from the measured per-spawn strand rate so a
/// regression shows up essentially every run; see the file comment.
constexpr int kSpawns = 2000;

ParsedGCodeFile make_small_tower() {
    ParsedGCodeFile gcode;
    const int16_t obj = gcode.intern_object_name("box");

    for (int i = 0; i < kLayers; ++i) {
        Layer layer;
        const float z = 0.2f * static_cast<float>(i + 1);
        layer.z_height = z;

        const glm::vec3 c[4] = {
            {20.0f, 20.0f, z}, {40.0f, 20.0f, z}, {40.0f, 40.0f, z}, {20.0f, 40.0f, z}};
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
        layer.segment_count_extrusion = 4;
        gcode.layers.push_back(std::move(layer));
        gcode.total_segments += 4;
    }

    gcode.global_bounding_box.expand(glm::vec3(20.0f, 20.0f, 0.2f));
    gcode.global_bounding_box.expand(glm::vec3(40.0f, 40.0f, 0.2f * static_cast<float>(kLayers)));
    return gcode;
}

} // namespace

// [slow]: thousands of thread spawns, to land in a one-instruction window.
TEST_CASE("a finished ghost build never strands the running flag",
          "[gcode][ghost][threading][slow]") {
    ParsedGCodeFile gcode = make_small_tower();

    GCodeLayerRenderer renderer;
    renderer.set_canvas_size(kThreadCanvas, kThreadCanvas);
    renderer.set_gcode(&gcode);
    renderer.set_ghost_mode(true);

    int spawned = 0;
    int stranded = 0;
    int first_strand = -1;

    for (int i = 0; i < kSpawns; ++i) {
        if (!GCodeLayerRendererTestAccess::start_and_join_ghost_build(renderer)) {
            continue;
        }
        ++spawned;
        // The worker has exited and its writes are visible through the join, so
        // a flag still set here can only be a claim that landed after it.
        if (renderer.is_ghost_build_running()) {
            ++stranded;
            if (first_strand < 0) {
                first_strand = i;
            }
        }
    }

    INFO("spawned=" << spawned << " of " << kSpawns << ", stranded=" << stranded
                    << ", first at spawn " << first_strand);

    // A run that never spawned would report zero strands for the wrong reason.
    REQUIRE(spawned == kSpawns);
    CHECK(stranded == 0);
}

// apply_ssao() darkens the render cache in place and keeps an undo log. The darkening is a
// multiply, so it must never run over its own output, and pixels that stop being edges when
// layers land must be put back. A failure is a slow, plausible-looking darkening.

namespace {

/// A model tall enough that rendering "up to layer N" is meaningfully different
/// from rendering the whole thing, so the progressive-append path is actually
/// exercised rather than trivially skipped.
ParsedGCodeFile make_layered_gcode(int layer_count) {
    ParsedGCodeFile gcode;
    const int16_t obj = gcode.intern_object_name("tower");

    for (int i = 0; i < layer_count; ++i) {
        Layer layer;
        const float z = 0.2f * static_cast<float>(i + 1);
        layer.z_height = z;

        // A square ring per layer. A ring has interior and exterior edges, so
        // the SSAO pass has real work to do rather than one straight line.
        const float lo = 20.0f;
        const float hi = 60.0f;
        const glm::vec3 corners[4] = {{lo, lo, z}, {hi, lo, z}, {hi, hi, z}, {lo, hi, z}};
        for (int c = 0; c < 4; ++c) {
            ToolpathSegment seg;
            seg.start = corners[c];
            seg.end = corners[(c + 1) % 4];
            seg.is_extrusion = true;
            seg.object_name_index = obj;
            layer.segments.push_back(seg);
            layer.bounding_box.expand(seg.start);
            layer.bounding_box.expand(seg.end);
        }
        layer.segment_count_extrusion = 4;
        gcode.layers.push_back(std::move(layer));
        gcode.total_segments += 4;
    }

    gcode.global_bounding_box.expand(glm::vec3(20.0f, 20.0f, 0.2f));
    gcode.global_bounding_box.expand(
        glm::vec3(60.0f, 60.0f, 0.2f * static_cast<float>(layer_count)));
    return gcode;
}

/// Drive a renderer until its progressive cache has caught up, then take one
/// clean blit of the finished cache.
///
/// The clear before the last frame is load-bearing. blit_cache() composites the
/// cache over whatever is already on the canvas, and the progressive build blits
/// on every frame, so antialiased partial-alpha pixels accumulate across frames.
/// Two renders that reach the same cache by a different number of frames then
/// differ on those pixels for reasons that have nothing to do with what is being
/// tested. Clearing first makes the snapshot exactly "one blit of the completed
/// cache", which is the thing these tests are comparing.
void drive(GCodeLayerRenderer& renderer, lv_obj_t* canvas, uint8_t* buf) {
    lv_obj_update_layout(canvas);
    auto frame = [&]() {
        lv_layer_t layer;
        lv_area_t clip = {0, 0, kCanvas - 1, kCanvas - 1};
        lv_canvas_init_layer(canvas, &layer);
        renderer.render(&layer, &clip);
        lv_canvas_finish_layer(canvas, &layer);
        lv_timer_handler_safe();
    };
    // Warm-up frames deliberately skip heavy caching; get past them first.
    for (int i = 0; i < 3; ++i) {
        frame();
    }
    int guard = 0;
    while (renderer.needs_more_frames() && guard++ < 500) {
        frame();
    }
    REQUIRE(guard < 500); // cache never completed: harness bug
    std::fill(buf, buf + kBufBytes, uint8_t{0});
    frame();
}

/// Configure a renderer the same way every time, so the only variable in a
/// comparison is the thing under test.
void configure_ssao(GCodeLayerRenderer& renderer, ParsedGCodeFile& gcode, bool ssao) {
    renderer.set_gcode(&gcode);
    renderer.set_ghost_mode(false); // no background thread: deterministic

    // A BRIGHT filament colour, and it is load-bearing. The SSAO pass darkens by
    // multiplying RGB by 0.3, so against the default fixture colour (black) it
    // writes back exactly what it read and the entire pass is invisible. Every
    // assertion in this file would then hold trivially, including the one meant
    // to catch that. Measured during development: the undo log recorded 710
    // entries of which 0 differed from the buffer.
    renderer.set_extrusion_color(lv_color_hex(0xC08040));

    renderer.set_ssao_enabled(ssao);
    // Keep antialiasing tied to the shading flag here, which is what these tests
    // assumed back when one flag drove both. They compare exact pixels, so the
    // two renders must differ only in the thing under test.
    renderer.set_antialias_enabled(ssao);
    renderer.set_canvas_size(kCanvas, kCanvas);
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

struct SsaoCanvasFixture : LVGLTestFixture {
    SsaoCanvasFixture() {
        canvas = lv_canvas_create(test_screen());
        REQUIRE(canvas != nullptr);
        lv_canvas_set_buffer(canvas, buf, kCanvas, kCanvas, LV_COLOR_FORMAT_ARGB8888);
    }
    lv_obj_t* canvas = nullptr;
    static inline uint8_t buf[kBufBytes];
};

} // namespace

TEST_CASE_METHOD(SsaoCanvasFixture, "rendering the same scene twice does not darken it twice",
                 "[layer_renderer][ssao]") {
    // The darkening is a multiply. Running it over its own output would give
    // 0.3 * 0.3, and the model would creep darker every time the cache was
    // revalidated. Nothing would crash and no test other than this one would
    // notice.
    auto gcode = make_layered_gcode(20);
    GCodeLayerRenderer renderer;
    configure_ssao(renderer, gcode, /*ssao=*/true);
    renderer.set_current_layer(19);
    drive(renderer, canvas, buf);
    const auto once = snapshot(buf);

    // Scrub backwards and forwards again. That is a real user action (the layer
    // slider) and it takes the "target below what is cached" branch, which
    // clears and rebuilds, so the pass runs a second time over the same scene.
    renderer.set_current_layer(10);
    drive(renderer, canvas, buf);
    renderer.set_current_layer(19);
    drive(renderer, canvas, buf);
    const auto twice = snapshot(buf);

    CHECK(differing_pixels(once, twice) == 0);
}
