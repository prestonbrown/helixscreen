// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Regression tests for the 3D→2D defensive fallback decision (issue #966).
//
// The 3D GLES gcode renderer can fault inside the GPU driver on constrained
// boards (Mali-G31 on Allwinner CB1) under memory pressure. The defensive
// guard checks glGetError() once after each draw batch and, on a fatal error,
// abandons GPU rendering for the rest of the session — the viewer degrades to
// the pure-CPU 2D renderer instead of letting the driver crash the process.
//
// A unit test cannot drive a real GL context, so the testable seam is the pure
// decision predicate `gl_draw_error_is_fatal()` that gates the fallback. These
// tests FAIL if that predicate is weakened or removed.

#include "gcode_draw_batch.h"
#include "gcode_gl_fallback.h"

#include <lvgl.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::gcode::gl_draw_error_is_fatal;
using helix::gcode::kGlErrInvalidOperation;
using helix::gcode::kGlErrOutOfMemory;

TEST_CASE("gl_draw_error_is_fatal falls back only on errors that leave the driver unsafe",
          "[gcode][gl_fallback]") {
    // GL_OUT_OF_MEMORY is the primary CB1/Mali fault signature, and
    // GL_INVALID_OPERATION means a driver-rejected command stream: drawing on is
    // unsafe. The literal GL ES values guard the header-only constants.
    REQUIRE(kGlErrOutOfMemory == 0x0505u);
    REQUIRE(kGlErrInvalidOperation == 0x0502u);
    REQUIRE(gl_draw_error_is_fatal(0x0505));
    REQUIRE(gl_draw_error_is_fatal(0x0502));

    // A healthy frame (GL_NO_ERROR) keeps 3D, or the viewer thrashes to 2D every
    // frame; INVALID_ENUM, INVALID_VALUE and INVALID_FRAMEBUFFER_OPERATION leave the
    // driver defined and the next frame recovers.
    for (unsigned int err : {0x0000u, 0x0500u, 0x0501u, 0x0506u}) {
        CAPTURE(err);
        REQUIRE_FALSE(gl_draw_error_is_fatal(err));
    }
}

// ---------------------------------------------------------------------------
// Drivers that crash on a failed allocation (issues #966 / #1084 / #1085)
//
// Mesa panfrost before 24.2 SIGSEGVs inside glDrawArrays when the buffer for a
// draw's varyings cannot be allocated, so glGetError() never runs. The renderer
// keeps those allocations small (bounded draws) or does not draw at all.
// ---------------------------------------------------------------------------

namespace {
constexpr const char* kCb1Renderer = "Mali-G31 (Panfrost)";
constexpr const char* kBookwormMesa = "OpenGL ES 3.1 Mesa 22.3.6";
constexpr const char* kFixedMesa = "OpenGL ES 3.1 Mesa 24.2.0";
} // namespace

TEST_CASE("Panfrost is the driver that sizes varyings by the draw", "[gcode][gl_fallback]") {
    using helix::gcode::gl_renderer_sizes_varyings_by_draw;

    REQUIRE(gl_renderer_sizes_varyings_by_draw("Mali-G52 (Panfrost)"));
    REQUIRE(gl_renderer_sizes_varyings_by_draw("Mali-T860 (Panfrost)"));
    REQUIRE(gl_renderer_sizes_varyings_by_draw("PANFROST"));
    // The proprietary Mali blob reports a bare model name.
    REQUIRE_FALSE(gl_renderer_sizes_varyings_by_draw("Mali-G52"));
    REQUIRE_FALSE(gl_renderer_sizes_varyings_by_draw("V3D 4.2"));
    REQUIRE_FALSE(gl_renderer_sizes_varyings_by_draw("llvmpipe (LLVM 15.0.0, 128 bits)"));
    REQUIRE_FALSE(gl_renderer_sizes_varyings_by_draw(nullptr));
}

TEST_CASE("parse_mesa_version reads the release from GL_VERSION", "[gcode][gl_fallback]") {
    using helix::gcode::MesaVersion;
    using helix::gcode::parse_mesa_version;

    MesaVersion v;
    REQUIRE(parse_mesa_version(kBookwormMesa, v));
    REQUIRE((v.major == 22 && v.minor == 3 && v.patch == 6));
    REQUIRE(parse_mesa_version("OpenGL ES 3.2 Mesa 24.2.0-devel (git-1a2b3c4d)", v));
    REQUIRE((v.major == 24 && v.minor == 2 && v.patch == 0));
    REQUIRE(parse_mesa_version("OpenGL ES 3.1 Mesa 25.0", v));
    REQUIRE((v.major == 25 && v.minor == 0 && v.patch == 0));

    MesaVersion untouched{7, 7, 7};
    for (const char* bad : {(const char*)nullptr, "", "OpenGL ES 3.2 NVIDIA 550.54",
                            "OpenGL ES 3.1 Mesa ", "OpenGL ES 3.1 Mesa 22", "Mesa x.y"}) {
        CAPTURE(bad ? bad : "(null)");
        REQUIRE_FALSE(parse_mesa_version(bad, untouched));
    }
    REQUIRE((untouched.major == 7 && untouched.minor == 7 && untouched.patch == 7));
}

TEST_CASE("Only panfrost before Mesa 24.2 crashes on a failed allocation", "[gcode][gl_fallback]") {
    using helix::gcode::gl_driver_faults_on_failed_allocation;

    REQUIRE(gl_driver_faults_on_failed_allocation(kCb1Renderer, kBookwormMesa));
    REQUIRE(gl_driver_faults_on_failed_allocation(kCb1Renderer, "OpenGL ES 3.1 Mesa 24.1.7"));
    REQUIRE_FALSE(gl_driver_faults_on_failed_allocation(kCb1Renderer, kFixedMesa));
    REQUIRE_FALSE(gl_driver_faults_on_failed_allocation(kCb1Renderer, "OpenGL ES 3.1 Mesa 25.0.7"));
    // A version that cannot be read counts as affected.
    REQUIRE(gl_driver_faults_on_failed_allocation(kCb1Renderer, nullptr));
    REQUIRE(gl_driver_faults_on_failed_allocation(kCb1Renderer, "OpenGL ES 3.1"));
    // Other drivers never, whatever their Mesa.
    REQUIRE_FALSE(gl_driver_faults_on_failed_allocation("V3D 4.2", kBookwormMesa));
}

TEST_CASE("Panfrost draws are bounded unless HELIX_GPU_DRAW_CHUNKS=off", "[gcode][gl_fallback]") {
    using helix::gcode::gl_draw_bounds;
    using helix::gcode::kMaxBatchVertices;
    using helix::gcode::kMaxDrawVertices;

    const auto on = gl_draw_bounds(kCb1Renderer, nullptr);
    REQUIRE(on.bounded());
    REQUIRE(on.max_draw_vertices == kMaxDrawVertices);
    REQUIRE(on.max_batch_vertices == kMaxBatchVertices);
    REQUIRE_FALSE(gl_draw_bounds(kCb1Renderer, "off").bounded());
    for (const char* near : {"", "OFF", "0", "false", "off ", "of"}) {
        CAPTURE(near);
        REQUIRE(gl_draw_bounds(kCb1Renderer, near).bounded());
    }
    // Drivers that keep varyings on chip draw exactly as before.
    REQUIRE_FALSE(gl_draw_bounds("V3D 4.2", nullptr).bounded());
}

TEST_CASE("The draw bounds keep each varying allocation within its byte limit",
          "[gcode][gl_fallback]") {
    using namespace helix::gcode;

    STATIC_REQUIRE(kMaxDrawVertices % 3 == 0);
    STATIC_REQUIRE(kMaxDrawVertices * kVaryingBytesPerVertex <= kMaxDrawVaryingBytes);
    STATIC_REQUIRE(kMaxBatchVertices * kVaryingBytesPerVertex <= kMaxBatchVaryingBytes);
    STATIC_REQUIRE(kMaxDrawVertices <= kMaxBatchVertices);
}

TEST_CASE("A crashing driver is refused only while its draws are unbounded",
          "[gcode][gl_fallback]") {
    using helix::gcode::DrawBounds;
    using helix::gcode::gl_draw_bounds;
    using helix::gcode::gl_renderer_is_refused;

    const DrawBounds bounded = gl_draw_bounds(kCb1Renderer, nullptr);
    const DrawBounds unbounded{};

    REQUIRE_FALSE(gl_renderer_is_refused(kCb1Renderer, kBookwormMesa, bounded, nullptr));
    REQUIRE(gl_renderer_is_refused(kCb1Renderer, kBookwormMesa, unbounded, nullptr));
    // Mesa 24.2 reports the failure instead, which the glGetError() guard handles.
    REQUIRE_FALSE(gl_renderer_is_refused(kCb1Renderer, kFixedMesa, unbounded, nullptr));
    REQUIRE_FALSE(gl_renderer_is_refused("V3D 4.2", kBookwormMesa, unbounded, nullptr));

    // HELIX_GPU_DENYLIST=off, exactly, lets the unbounded crash path through for a device test.
    REQUIRE_FALSE(gl_renderer_is_refused(kCb1Renderer, kBookwormMesa, unbounded, "off"));
    for (const char* near : {"", "OFF", "0", "off ", "of"}) {
        CAPTURE(near);
        REQUIRE(gl_renderer_is_refused(kCb1Renderer, kBookwormMesa, unbounded, near));
    }
}

TEST_CASE("BoundedDrawBatch splits a range into bounded draws and flushes between batches",
          "[gcode][gl_fallback]") {
    using helix::gcode::BoundedDrawBatch;
    using helix::gcode::DrawBounds;

    struct Call {
        size_t first;
        size_t count; // 0 marks a flush
    };
    std::vector<Call> calls;
    auto draw = [&](size_t f, size_t n) { calls.push_back({f, n}); };
    auto flush = [&] { calls.push_back({0, 0}); };

    BoundedDrawBatch batch;
    batch.set_bounds(DrawBounds{30, 90});

    SECTION("an unbounded batch draws each range whole and never flushes") {
        batch.set_bounds(DrawBounds{});
        batch.draw(6, 1000, draw, flush);
        REQUIRE(calls.size() == 1);
        REQUIRE((calls[0].first == 6 && calls[0].count == 1000));
    }

    SECTION("a long range is cut at the draw bound, with a flush once the batch is full") {
        batch.draw(3, 100, draw, flush);
        // 30 + 30 + 30 fill the batch; the last 10 open a new one.
        std::vector<std::pair<size_t, size_t>> got;
        for (const auto& c : calls)
            got.emplace_back(c.first, c.count);
        const std::vector<std::pair<size_t, size_t>> want{
            {3, 30}, {33, 30}, {63, 30}, {0, 0}, {93, 10}};
        REQUIRE(got == want);
    }

    SECTION("the batch count carries across ranges until reset") {
        batch.draw(0, 60, draw, flush);
        batch.draw(0, 60, draw, flush); // 60 + 30 fits, the next 30 does not
        size_t flushes = 0;
        for (const auto& c : calls)
            flushes += c.count == 0 ? 1 : 0;
        REQUIRE(flushes == 1);

        calls.clear();
        batch.reset();
        batch.draw(0, 90, draw, flush);
        for (const auto& c : calls)
            REQUIRE(c.count != 0);
    }

    SECTION("an empty range draws nothing") {
        batch.draw(0, 0, draw, flush);
        REQUIRE(calls.empty());
    }
}

// ---------------------------------------------------------------------------
// Software-renderer refusal: the EGL presentation rung must not accept llvmpipe
//
// A software rasterizer creates a context and answers every GL call, so the
// only signal that the GPU was never reached is the renderer string. Accepting
// it costs more CPU than the software path it replaces, which is the opposite
// of why the rung exists. These tests FAIL if the predicate stops recognising
// a software renderer, or starts rejecting real hardware.
// ---------------------------------------------------------------------------

TEST_CASE("Software renderers are refused", "[gcode][gl_fallback][egl]") {
    using helix::gcode::gl_renderer_is_software;

    SECTION("Mesa software rasterizers") {
        REQUIRE(gl_renderer_is_software("llvmpipe (LLVM 15.0.6, 128 bits)"));
        REQUIRE(gl_renderer_is_software("softpipe"));
        REQUIRE(gl_renderer_is_software("swrast"));
        REQUIRE(gl_renderer_is_software("kms_swrast"));
    }

    SECTION("case-insensitive") {
        REQUIRE(gl_renderer_is_software("LLVMpipe"));
        REQUIRE(gl_renderer_is_software("KMS_SWRAST"));
    }

    SECTION("real GPUs are accepted") {
        REQUIRE_FALSE(gl_renderer_is_software("V3D 7.1.7"));
        REQUIRE_FALSE(gl_renderer_is_software("Mali-G31 (Panfrost)"));
        REQUIRE_FALSE(gl_renderer_is_software("Mali-G52 (Panfrost)"));
        REQUIRE_FALSE(gl_renderer_is_software("AMD Radeon Graphics (radeonsi)"));
        REQUIRE_FALSE(gl_renderer_is_software("VC4 V3D 2.1"));
    }

    SECTION("absent renderer string is not a software claim") {
        // A null string means the query failed, which the caller reports as a
        // failed probe on its own. Guessing "software" here would conflate the
        // two and hide a broken context behind a renderer verdict.
        REQUIRE_FALSE(gl_renderer_is_software(nullptr));
        REQUIRE_FALSE(gl_renderer_is_software(""));
    }
}

TEST_CASE("Software refusal and the 3D draw refusal are independent", "[gcode][gl_fallback][egl]") {
    using helix::gcode::DrawBounds;
    using helix::gcode::gl_renderer_is_refused;
    using helix::gcode::gl_renderer_is_software;

    // Panfrost is refused for unbounded 3D draws but presents through EGL
    // correctly: the measured CB1 gain is real. Folding these two questions into
    // one predicate would cost that board the presentation rung.
    REQUIRE(gl_renderer_is_refused(kCb1Renderer, kBookwormMesa, DrawBounds{}, nullptr));
    REQUIRE_FALSE(gl_renderer_is_software(kCb1Renderer));

    // And the inverse: llvmpipe is safe to draw 3D on, but must never be
    // chosen for presentation.
    REQUIRE_FALSE(gl_renderer_is_refused("llvmpipe (LLVM 15.0.6, 128 bits)",
                                         "OpenGL ES 3.2 Mesa 22.3.6", DrawBounds{}, nullptr));
    REQUIRE(gl_renderer_is_software("llvmpipe (LLVM 15.0.6, 128 bits)"));
}

// ---------------------------------------------------------------------------
// GPU triangle budget: slow render drivers cap geometry by triangle count
//
// Memory is not the only ceiling on 3D geometry. VideoCore IV (Pi 0-3) draws
// ~4M triangles/s, so a memory-approved tier whose frames take multiple
// seconds trips the kernel's GPU hang check and wedges the GPU until reboot.
// The budget is keyed off the kernel driver behind the DRM render node, not
// the GL_RENDERER string, because the tier is chosen before any GL context
// exists. These tests FAIL if the vc4 cap or its exclusions stop working.
// ---------------------------------------------------------------------------

TEST_CASE("gpu_triangle_budget caps vc4 render drivers", "[gcode][gl_fallback]") {
    using helix::gcode::gpu_triangle_budget;
    using helix::gcode::kVc4TriangleBudget;

    // "vc4-drm" is the kernel driver symlink target on a Pi 3B render node.
    REQUIRE(gpu_triangle_budget("vc4-drm") == kVc4TriangleBudget);
    REQUIRE(gpu_triangle_budget("VC4-DRM") == kVc4TriangleBudget);
    REQUIRE(gpu_triangle_budget("vc4") == kVc4TriangleBudget);
    REQUIRE(kVc4TriangleBudget == 1'000'000);
}

TEST_CASE("gpu_triangle_budget leaves every other driver uncapped", "[gcode][gl_fallback]") {
    using helix::gcode::gpu_triangle_budget;

    // v3d (Pi 4/5) and panfrost draw far faster than vc4; 0 means no cap.
    REQUIRE(gpu_triangle_budget("v3d") == 0);
    REQUIRE(gpu_triangle_budget("panfrost") == 0);
    REQUIRE(gpu_triangle_budget("") == 0);
    REQUIRE(gpu_triangle_budget(nullptr) == 0);
}

TEST_CASE("A measured render rate caps the build, whatever the driver", "[gcode][gl_fallback]") {
    using helix::gcode::build_triangle_cap;
    using helix::gcode::kVc4TriangleBudget;

    // llvmpipe on a 4-core A76 measured ~1,500 triangles/ms behind a v3d render
    // node: capped by the rate, though the driver rule leaves v3d uncapped.
    CHECK(build_triangle_cap(1500.0f, "v3d") == 375'000);
    // VC4's rate gives the cap the driver rule gives it.
    CHECK(build_triangle_cap(4000.0f, "vc4-drm") == kVc4TriangleBudget);
    // Nothing measured yet: the driver rule decides.
    CHECK(build_triangle_cap(0.0f, "vc4-drm") == kVc4TriangleBudget);
    CHECK(build_triangle_cap(0.0f, "v3d") == 0);
}

// ---------------------------------------------------------------------------
// Init-failure fallback: "no GL at all" must reach the viewer (issue #1555)
//
// The refusal and fatal-draw-error layers above only fire once a GL context
// exists. When the context itself cannot be created — a --test run under
// SDL_VIDEODRIVER=dummy has no GL, and headless/embedded boards can lack EGL
// devices — render() returns "GPU not available" every frame without drawing
// and without any signal the viewer can poll. The viewer's only fallback
// trigger is render_failed(), so an init failure must surface there too, or
// the pane stays blank for a whole print with the 2D CPU renderer idle.
//
// The test binary forces SDL's dummy video driver process-wide (static
// initializer in tests/helix_test_fixture.cpp), and SDL2 self-initializes
// video inside SDL_CreateWindow — so on a desktop with working GL the window
// would otherwise succeed and this test would spuriously fail. The dummy
// driver has no OpenGL, which is the same wall a --test run of the app hits.
// Escape hatch: SDL_VIDEODRIVER already set to something else wins (the
// fixture forces with overwrite=0), so a developer who exports x11 on a GL
// box gets a red here that is environmental, not a code bug.
// ---------------------------------------------------------------------------

#ifdef ENABLE_GLES_3D
#include "gcode_camera.h"
#include "gcode_gles_renderer.h"
#include "gcode_parser.h"

#include <SDL.h>

TEST_CASE("GLES init failure surfaces through render_failed", "[gcode][gl_fallback][1555]") {
    const Uint32 video_before = SDL_WasInit(SDL_INIT_VIDEO);
    helix::gcode::GCodeGLESRenderer renderer;
    const auto empty_gcode = std::make_shared<const helix::gcode::ParsedGCodeFile>();
    const helix::gcode::GCodeCamera camera;

    // render() attempts GL init first and returns before touching the layer
    // or geometry when init fails, so null layer/coords are safe here.
    renderer.render(nullptr, empty_gcode, camera, nullptr);

    REQUIRE(renderer.render_failed());
    // A failed init leaves SDL video as it found it, or later tests get an OS clipboard.
    CHECK(SDL_WasInit(SDL_INIT_VIDEO) == video_before);
}

#endif // ENABLE_GLES_3D
