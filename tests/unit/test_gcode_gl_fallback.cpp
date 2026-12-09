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

#include <algorithm>
#include <lvgl.h>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::gcode::gl_draw_error_is_fatal;
using helix::gcode::gl_renderer_is_panfrost;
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
// Layer 1: proactive GL_RENDERER denylist (issues #966 / #1084 / #1085)
//
// The reactive glGetError() guard above cannot catch an in-driver SIGSEGV:
// control never returns from glDrawArrays, so glGetError() never runs. The
// denylist gates the GPU path BEFORE the first draw, keying off the
// GL_RENDERER string that Panfrost/Mali drivers report. These tests FAIL if
// the predicate is weakened or removed.
// ---------------------------------------------------------------------------

TEST_CASE("gl_renderer_is_panfrost matches known-bad Panfrost GPUs", "[gcode][gl_fallback]") {
    // The exact GL_RENDERER strings from the crash reports.
    REQUIRE(gl_renderer_is_panfrost("Mali-G52 (Panfrost)"));
    REQUIRE(gl_renderer_is_panfrost("Mali-G31 (Panfrost)"));
    // Driver casing varies across Mesa versions — the match must not depend on it.
    REQUIRE(gl_renderer_is_panfrost("PANFROST"));
    REQUIRE(gl_renderer_is_panfrost("panfrost"));
}

TEST_CASE("gl_renderer_is_panfrost allows known-good GPUs", "[gcode][gl_fallback]") {
    // glGetString(GL_RENDERER) can return nullptr on a broken context.
    REQUIRE_FALSE(gl_renderer_is_panfrost(nullptr));
    REQUIRE_FALSE(gl_renderer_is_panfrost(""));
    // Software rasterizer and desktop GPUs render the 3D preview fine.
    REQUIRE_FALSE(gl_renderer_is_panfrost("llvmpipe (LLVM 15.0.0, 128 bits)"));
    REQUIRE_FALSE(gl_renderer_is_panfrost("Mesa Intel(R) UHD Graphics (ADL GT2)"));
    REQUIRE_FALSE(gl_renderer_is_panfrost("Apple M1"));
}

TEST_CASE("gl_renderer_is_panfrost does not match bare Mali without Panfrost",
          "[gcode][gl_fallback]") {
    // A bare "Mali-G52" (proprietary blob driver, not Panfrost) is intentionally
    // NOT denylisted — some Mali blobs render fine, and over-blocking would
    // needlessly force 2D. The crash-loop breaker (Layer 2) is the backstop for
    // any GPU the denylist misses: it promotes to a persistent block after one
    // real hard-fault, so we don't have to predict every bad string here.
    REQUIRE_FALSE(gl_renderer_is_panfrost("Mali-G52"));
}

TEST_CASE("Only panfrost before Mesa 25.0 with unbounded draws is refused",
          "[gcode][gl_fallback]") {
    using helix::gcode::gl_renderer_is_refused;

    struct Row {
        const char* gl_version;
        bool faults; // panfrost crashes on a failed allocation with this GL_VERSION
    };
    const Row rows[] = {
        {"OpenGL ES 3.1 Mesa 22.3.6", true},
        {"OpenGL ES 3.1 Mesa 24.1.7", true},
        {"OpenGL ES 3.1 Mesa 24.2.0", true},
        {"OpenGL ES 3.1 Mesa 24.3.4", true},
        {"OpenGL ES 3.1 Mesa 25.0.0", false},
        {"OpenGL ES 3.1 Mesa 25.0.7", false},
        {"OpenGL ES 3.1", true}, // names no Mesa release
        {nullptr, true},
    };
    // Every renderer x GL_VERSION x chunking cell is collected and compared once, so a
    // wrong cell names itself.
    std::vector<std::string> wrong;
    for (const char* renderer : {"Mali-G31 (Panfrost)", "V3D 4.2"}) {
        const bool panfrost = renderer[0] == 'M';
        for (const Row& row : rows) {
            for (bool bounded : {true, false}) {
                const bool expect = panfrost && row.faults && !bounded;
                if (gl_renderer_is_refused(renderer, row.gl_version, bounded, nullptr) != expect) {
                    wrong.push_back(std::string(renderer) + " | " +
                                    (row.gl_version ? row.gl_version : "(null)") + " | " +
                                    (bounded ? "chunked" : "unbounded"));
                }
            }
        }
    }
    REQUIRE(wrong.empty());
}

TEST_CASE("HELIX_GPU_DENYLIST=off, exactly, lifts the refusal", "[gcode][gl_fallback]") {
    using helix::gcode::gl_renderer_is_refused;
    using helix::gcode::gpu_denylist_disabled;
    constexpr const char* kPanfrost = "Mali-G31 (Panfrost)";
    constexpr const char* kBookworm = "OpenGL ES 3.1 Mesa 22.3.6";

    REQUIRE(gl_renderer_is_refused(kPanfrost, kBookworm, false, nullptr));
    REQUIRE_FALSE(gl_renderer_is_refused(kPanfrost, kBookworm, false, "off"));
    for (const char* near : {"", "OFF", "0", "false", "off ", "of"}) {
        CAPTURE(near);
        REQUIRE_FALSE(gpu_denylist_disabled(near));
        REQUIRE(gl_renderer_is_refused(kPanfrost, kBookworm, false, near));
    }
}

TEST_CASE("parse_mesa_version reads major.minor from GL_VERSION", "[gcode][gl_fallback]") {
    using helix::gcode::MesaVersion;
    using helix::gcode::parse_mesa_version;

    REQUIRE(parse_mesa_version("OpenGL ES 3.1 Mesa 22.3.6") == MesaVersion{22, 3});
    REQUIRE(parse_mesa_version("OpenGL ES 3.2 Mesa 24.2.0-devel (git-1a2b3c4d)") ==
            MesaVersion{24, 2});
    REQUIRE(parse_mesa_version("OpenGL ES 3.1 Mesa 25.0") == MesaVersion{25, 0});
    REQUIRE(parse_mesa_version("OpenGL ES 3.2 Mesa 26.1.6-1pop0~1787580452~24.04~a5619ea") ==
            MesaVersion{26, 1});

    for (const char* bad : {static_cast<const char*>(nullptr), "", "OpenGL ES 3.2 NVIDIA 550.54",
                            "OpenGL ES 3.1 Mesa ", "OpenGL ES 3.1 Mesa 22",
                            "OpenGL ES 3.1 Mesa 22.", "Mesa x.y", "Mesa 1234567.1"}) {
        CAPTURE(bad ? bad : "(null)");
        REQUIRE_FALSE(parse_mesa_version(bad).has_value());
    }
}

// ---------------------------------------------------------------------------
// Bounded draws: Mesa panfrost allocates each draw's varyings as one buffer
// sized by its vertex count and holds them until the batch is submitted, so
// draws are split at kMaxDrawVertices and flushed every kFlushEveryVertices.
// ---------------------------------------------------------------------------

TEST_CASE("plan_draw_chunks splits a range at the cap", "[gcode][gl_fallback]") {
    using helix::gcode::DrawChunk;
    using helix::gcode::plan_draw_chunks;
    using V = std::vector<DrawChunk>;

    SECTION("an empty range makes no calls") {
        REQUIRE(plan_draw_chunks(9, 0, 30).empty());
    }
    SECTION("a range under or at the cap is one call") {
        REQUIRE(plan_draw_chunks(9, 12, 30) == V{{9, 12}});
        REQUIRE(plan_draw_chunks(9, 30, 30) == V{{9, 30}});
    }
    SECTION("an exact multiple of the cap splits evenly") {
        REQUIRE(plan_draw_chunks(3, 90, 30) == V{{3, 30}, {33, 30}, {63, 30}});
    }
    SECTION("a remainder becomes a shorter last call") {
        REQUIRE(plan_draw_chunks(0, 75, 30) == V{{0, 30}, {30, 30}, {60, 15}});
    }
    SECTION("a cap that is not a multiple of 3 rounds down, so no triangle splits") {
        REQUIRE(plan_draw_chunks(0, 20, 8) == V{{0, 6}, {6, 6}, {12, 6}, {18, 2}});
    }
    SECTION("a cap below one triangle leaves the range whole") {
        REQUIRE(plan_draw_chunks(0, 20, 2) == V{{0, 20}});
        REQUIRE(plan_draw_chunks(0, 20, 0) == V{{0, 20}});
    }
}

TEST_CASE("The production draw caps keep triangles whole and flush after several draws",
          "[gcode][gl_fallback]") {
    using namespace helix::gcode;
    STATIC_REQUIRE(kMaxDrawVertices % 3 == 0);
    STATIC_REQUIRE(kMaxDrawVertices <= 256 * 1024);
    STATIC_REQUIRE(kFlushEveryVertices >= kMaxDrawVertices);
    REQUIRE(plan_draw_chunks(0, 3 * kMaxDrawVertices + 3, kMaxDrawVertices).size() == 4);
}

TEST_CASE("BoundedDrawBatch splits a range into chunks and flushes only between ranges",
          "[gcode][gl_fallback]") {
    using helix::gcode::BoundedDrawBatch;
    using helix::gcode::DrawChunk;

    std::vector<DrawChunk> calls; // count 0 marks a flush
    auto draw = [&](size_t f, size_t n) { calls.push_back({f, n}); };
    auto flush = [&] { calls.push_back({0, 0}); };
    BoundedDrawBatch batch(30, 60);

    SECTION("flushes before a range that would take the batch past the threshold") {
        batch.draw(0, 45, draw, flush);   // 30, 15: batch 45
        batch.draw(100, 45, draw, flush); // 45 + 45 > 60: flush first, then 30, 15
        REQUIRE(calls == std::vector<DrawChunk>{{0, 30}, {30, 15}, {0, 0}, {100, 30}, {130, 15}});
        REQUIRE(batch.flushes() == 1);
    }
    SECTION("a range larger than the threshold is split but never flushed inside") {
        batch.draw(0, 15, draw, flush);  // batch 15
        batch.draw(50, 95, draw, flush); // flush first, then 30, 30, 30, 5 with no flush
        REQUIRE(calls ==
                std::vector<DrawChunk>{{0, 15}, {0, 0}, {50, 30}, {80, 30}, {110, 30}, {140, 5}});
        REQUIRE(batch.flushes() == 1);
    }
    SECTION("a batch that reaches the threshold exactly is not flushed early") {
        batch.draw(0, 60, draw, flush);
        REQUIRE(batch.flushes() == 0);
        batch.draw(0, 3, draw, flush);
        REQUIRE(batch.flushes() == 1);
    }
    SECTION("reset starts a new batch") {
        batch.draw(0, 45, draw, flush);
        batch.reset();
        batch.draw(0, 45, draw, flush);
        REQUIRE(batch.flushes() == 0);
    }
    SECTION("disabled, each range is one call and nothing flushes") {
        batch.set_enabled(false);
        batch.draw(6, 1000, draw, flush);
        REQUIRE(calls == std::vector<DrawChunk>{{6, 1000}});
    }
}

TEST_CASE("A batch exceeds kFlushEveryVertices only by one range larger than it",
          "[gcode][gl_fallback]") {
    using namespace helix::gcode;

    BoundedDrawBatch batch;
    size_t in_batch = 0;
    size_t largest_mixed = 0;
    std::vector<size_t> flushed_inside; // in_batch at a flush that split a range
    size_t drawn_in_range = 0;
    size_t range_size = 0;
    auto draw = [&](size_t, size_t n) {
        in_batch += n;
        drawn_in_range += n;
        if (range_size <= kFlushEveryVertices)
            largest_mixed = std::max(largest_mixed, in_batch);
    };
    auto flush = [&] {
        if (drawn_in_range != 0 && drawn_in_range != range_size)
            flushed_inside.push_back(in_batch);
        in_batch = 0;
    };
    // Layers from tiny to beyond the flush threshold, crossing it mid-range and between ranges.
    const size_t layers[] = {3,
                             kMaxDrawVertices - 3,
                             900'000,
                             kMaxDrawVertices * 3 + 6,
                             kFlushEveryVertices + 3,
                             120'000,
                             kFlushEveryVertices - 3,
                             6};
    for (size_t n : layers) {
        range_size = n;
        drawn_in_range = 0;
        batch.draw(0, n, draw, flush);
    }
    REQUIRE(flushed_inside.empty());
    REQUIRE(largest_mixed <= kFlushEveryVertices);
    REQUIRE(batch.flushes() > 0);
}

TEST_CASE("HELIX_GPU_DRAW_CHUNKS=off, exactly, switches chunking off", "[gcode][gl_fallback]") {
    using helix::gcode::gpu_draw_chunks_disabled;
    REQUIRE(gpu_draw_chunks_disabled("off"));
    for (const char* other : {static_cast<const char*>(nullptr), "", "OFF", "0", "off "}) {
        CAPTURE(other ? other : "(null)");
        REQUIRE_FALSE(gpu_draw_chunks_disabled(other));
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

TEST_CASE("Software refusal and the 3D draw denylist are independent",
          "[gcode][gl_fallback][egl]") {
    using helix::gcode::gl_renderer_is_panfrost;
    using helix::gcode::gl_renderer_is_software;

    // Panfrost faults inside glDrawArrays but presents through EGL correctly:
    // the measured CB1 gain is real. Folding these two questions into one
    // predicate would cost that board the presentation rung.
    REQUIRE(gl_renderer_is_panfrost("Mali-G31 (Panfrost)"));
    REQUIRE_FALSE(gl_renderer_is_software("Mali-G31 (Panfrost)"));

    // And the inverse: llvmpipe is safe to draw 3D on, but must never be
    // chosen for presentation.
    REQUIRE_FALSE(gl_renderer_is_panfrost("llvmpipe (LLVM 15.0.6, 128 bits)"));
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

TEST_CASE("A pinned triangle cap only lowers the derived one", "[gcode][gl_fallback]") {
    using helix::gcode::kVc4TriangleBudget;
    using helix::gcode::pinned_triangle_cap;

    CHECK(pinned_triangle_cap(kVc4TriangleBudget, "324000") == 324'000);
    // Above the vc4 hang guard: ignored, the guard stands.
    CHECK(pinned_triangle_cap(kVc4TriangleBudget, "9000000") == kVc4TriangleBudget);
    // 0 does not mean uncapped any more.
    CHECK(pinned_triangle_cap(kVc4TriangleBudget, "0") == kVc4TriangleBudget);
    // An uncapped GPU takes the pin.
    CHECK(pinned_triangle_cap(0, "100000") == 100'000);
    // Not a whole number, empty, unset: the derived cap.
    CHECK(pinned_triangle_cap(kVc4TriangleBudget, "1e5") == kVc4TriangleBudget);
    CHECK(pinned_triangle_cap(kVc4TriangleBudget, "") == kVc4TriangleBudget);
    CHECK(pinned_triangle_cap(kVc4TriangleBudget, nullptr) == kVc4TriangleBudget);
}

// ---------------------------------------------------------------------------
// Init-failure fallback: "no GL at all" must reach the viewer (issue #1555)
//
// The denylist and fatal-draw-error layers above only fire once a GL context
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

TEST_CASE("the lit shader falls back to the plain source when the highp variant fails",
          "[gcode][gl_fallback]") {
    using helix::gcode::lit_fragment_shader_sources;
    const auto with_highp = lit_fragment_shader_sources(true);
    REQUIRE(with_highp.size() == 2);
    CHECK(with_highp[0].find("#define HELIX_FS_HIGHP") != std::string::npos);
    CHECK(with_highp[1].find("#define HELIX_FS_HIGHP") == std::string::npos);

    const auto without = lit_fragment_shader_sources(false);
    REQUIRE(without.size() == 1);
    CHECK(without[0] == with_highp[1]);
}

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
