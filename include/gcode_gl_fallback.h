// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cctype>
#include <cstddef>
#include <string>

namespace helix {
namespace gcode {

// GL error codes that warrant a permanent fall-back to the pure-CPU 2D
// renderer. These mirror the OpenGL ES values so this predicate stays
// header-only and free of any GL dependency (so it is unit-testable on
// targets built without ENABLE_GLES_3D).
//
// GL_OUT_OF_MEMORY (0x0505): the driver could not allocate memory for the
//   draw. On constrained Mali/Panfrost boards (e.g. Allwinner CB1) this can
//   fault inside the driver rather than returning cleanly, so the only safe
//   reaction is to stop issuing 3D draws entirely.
// GL_INVALID_OPERATION (0x0502): the command stream is in a state the driver
//   rejects. Continuing to draw risks undefined behaviour in the driver.
constexpr unsigned int kGlErrOutOfMemory = 0x0505;
constexpr unsigned int kGlErrInvalidOperation = 0x0502;

/// Decide whether a GL error observed after a draw batch should trigger a
/// permanent, session-sticky fall-back from the 3D GLES renderer to the
/// pure-CPU 2D renderer.
///
/// Pure function (no GL state, no side effects) so the fall-back decision is
/// unit-testable without a live GL context.
///
/// @param gl_error  the value returned by glGetError() (0 == GL_NO_ERROR)
/// @return true if the error is fatal enough to abandon GPU rendering
inline bool gl_draw_error_is_fatal(unsigned int gl_error) {
    return gl_error == kGlErrOutOfMemory || gl_error == kGlErrInvalidOperation;
}

/// Case-insensitive substring search of a GL_RENDERER string against a list of
/// needles. Both renderer predicates below key off the same driver-supplied
/// string, so they share one matcher rather than each lowering it themselves.
///
/// @param renderer  the value returned by glGetString(GL_RENDERER) (may be null)
/// @param needles   lowercase substrings to look for
/// @param count     number of entries in @p needles
/// @return true if any needle occurs in @p renderer
inline bool gl_renderer_matches(const char* renderer, const char* const* needles, size_t count) {
    if (renderer == nullptr || renderer[0] == '\0') {
        return false;
    }

    std::string lowered(renderer);
    for (char& c : lowered) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    for (size_t i = 0; i < count; ++i) {
        if (lowered.find(needles[i]) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// Whether a renderer's driver allocates each draw's vertex-shader outputs (varyings) in
/// memory, sized by that draw's vertex count, and holds them until the batch is submitted.
///
/// Mesa's panfrost (Mali Midgard and Bifrost) does: panfrost_emit_varyings() takes
/// stride x vertex_count bytes from the batch's transient pool for every draw. An
/// unbounded draw or batch therefore asks the kernel for an unbounded buffer.
///
/// @param renderer  the value returned by glGetString(GL_RENDERER) (may be null)
inline bool gl_renderer_sizes_varyings_by_draw(const char* renderer) {
    static const char* const kDrivers[] = {"panfrost"};
    return gl_renderer_matches(renderer, kDrivers, sizeof(kDrivers) / sizeof(kDrivers[0]));
}

/// A Mesa release number, as GL_VERSION reports it ("OpenGL ES 3.1 Mesa 22.3.6").
struct MesaVersion {
    int major = 0;
    int minor = 0;
    int patch = 0;

    bool at_least(int maj, int min) const {
        return major > maj || (major == maj && minor >= min);
    }
};

/// Reads the Mesa release from a GL_VERSION string. Accepts "Mesa X.Y" with an optional
/// ".Z" and any suffix ("-devel", " (git-...)").
///
/// @return false when @p gl_version is null or names no Mesa release
inline bool parse_mesa_version(const char* gl_version, MesaVersion& out) {
    if (gl_version == nullptr) {
        return false;
    }
    const std::string v(gl_version);
    const auto at = v.find("Mesa ");
    if (at == std::string::npos) {
        return false;
    }
    int parts[3] = {0, 0, 0};
    size_t i = at + 5;
    int n = 0;
    for (; n < 3; ++n) {
        if (i >= v.size() || !std::isdigit(static_cast<unsigned char>(v[i]))) {
            break;
        }
        int value = 0;
        while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i]))) {
            value = value * 10 + (v[i] - '0');
            if (value > 100000) {
                return false;
            }
            ++i;
        }
        parts[n] = value;
        if (i >= v.size() || v[i] != '.') {
            ++n;
            break;
        }
        ++i;
    }
    if (n < 2) {
        return false;
    }
    out = MesaVersion{parts[0], parts[1], parts[2]};
    return true;
}

/// First Mesa release whose panfrost returns a failed buffer allocation as an error.
constexpr int kPanfrostAllocFailureFixMajor = 24;
constexpr int kPanfrostAllocFailureFixMinor = 2;

/// Whether a driver crashes the process, rather than reporting GL_OUT_OF_MEMORY, when a
/// draw's buffer allocation fails.
///
/// Mesa panfrost before 24.2 ends panfrost_bo_create() in unreachable() when the kernel
/// refuses a buffer, and a release build then writes through a NULL pointer inside
/// glDrawArrays (issues #966, #1084, #1085: SIGSEGV at 0x28). glGetError() never runs, so
/// only keeping every allocation small, or not drawing, avoids it. A GL_VERSION that names
/// no Mesa release counts as affected.
///
/// @param renderer    glGetString(GL_RENDERER) (may be null)
/// @param gl_version  glGetString(GL_VERSION) (may be null)
inline bool gl_driver_faults_on_failed_allocation(const char* renderer, const char* gl_version) {
    if (!gl_renderer_sizes_varyings_by_draw(renderer)) {
        return false;
    }
    MesaVersion mesa;
    return !parse_mesa_version(gl_version, mesa) ||
           !mesa.at_least(kPanfrostAllocFailureFixMajor, kPanfrostAllocFailureFixMinor);
}

/// Upper bound on the varying bytes one vertex of the 3D preview's shaders costs a driver
/// that stores them in memory: gl_Position (16) plus v_normal, v_position and v_base_color
/// (12 each) plus v_outer_wall (4) is 56, rounded up for padding.
constexpr size_t kVaryingBytesPerVertex = 64;
/// Largest varying buffer one draw may ask for.
constexpr size_t kMaxDrawVaryingBytes = size_t{4} << 20;
/// Largest total of varying buffers one batch may hold before it is flushed.
constexpr size_t kMaxBatchVaryingBytes = size_t{16} << 20;
/// kMaxDrawVaryingBytes in whole triangles' worth of vertices.
constexpr size_t kMaxDrawVertices = kMaxDrawVaryingBytes / kVaryingBytesPerVertex / 3 * 3;
/// kMaxBatchVaryingBytes in vertices.
constexpr size_t kMaxBatchVertices = kMaxBatchVaryingBytes / kVaryingBytesPerVertex;

/// Environment variable that, set to "off", lets the 3D renderer draw on a GPU it would
/// refuse. A device-test diagnostic.
constexpr const char* kGpuDenylistEnv = "HELIX_GPU_DENYLIST";
/// Environment variable that, set to "off", draws every layer in one call and never
/// flushes mid-frame, to reproduce the unbounded allocation on a device.
constexpr const char* kGpuDrawChunksEnv = "HELIX_GPU_DRAW_CHUNKS";

/// Whether an environment value switches its feature off. Only the exact string "off"
/// does, so a typo never turns a safeguard off.
inline bool gpu_env_off(const char* env_value) {
    return env_value != nullptr && std::string(env_value) == "off";
}

/// How the renderer splits its triangle draws. 0 in a field means no limit.
struct DrawBounds {
    size_t max_draw_vertices = 0;
    size_t max_batch_vertices = 0;

    bool bounded() const {
        return max_draw_vertices != 0;
    }
};

/// The draw bounds for @p renderer: kMaxDrawVertices per call and kMaxBatchVertices per
/// batch on a driver that sizes varyings by the draw, none elsewhere or when
/// @p chunks_env (kGpuDrawChunksEnv) is "off".
inline DrawBounds gl_draw_bounds(const char* renderer, const char* chunks_env) {
    if (!gl_renderer_sizes_varyings_by_draw(renderer) || gpu_env_off(chunks_env)) {
        return {};
    }
    return {kMaxDrawVertices, kMaxBatchVertices};
}

/// Decide, before the first GPU draw, whether the 3D renderer refuses this GPU: a driver
/// that crashes on a failed allocation, drawing with no bounds on what it allocates,
/// unless @p denylist_env (kGpuDenylistEnv) is "off". A refused GPU gets the CPU 2D
/// renderer. GPUs this misses are still covered by the crash-loop breaker (a guard file
/// promoted to a persistent block after one fault inside the driver).
///
/// Pure function (no GL state, no side effects) so the decision is unit-testable
/// without a live GL context.
inline bool gl_renderer_is_refused(const char* renderer, const char* gl_version,
                                   const DrawBounds& bounds, const char* denylist_env) {
    return gl_driver_faults_on_failed_allocation(renderer, gl_version) && !bounds.bounded() &&
           !gpu_env_off(denylist_env);
}

/// Triangle budget a GPU can draw per frame in the 3D gcode preview without
/// tripping the kernel's GPU hang check.
///
/// VideoCore IV (Mesa "vc4", Pi 0-3) draws ~4M triangles/s, so a budget of
/// kVc4TriangleBudget keeps a frame near 250 ms. Multi-second frames make the
/// kernel's GPU hang check fire ("[drm] Resetting GPU") and wedge the GPU until
/// reboot, so geometry for that driver must be capped by triangle count, not
/// just by memory. On Pi 4/5 the render node is served by v3d (vc4 drives only
/// the display there), so only Pi 0-3 match.
constexpr size_t kVc4TriangleBudget = 1'000'000;

/// Cap on per-frame triangle count a render driver imposes on the 3D gcode
/// preview, keyed off the kernel driver name backing the DRM render node
/// (basename of the `<renderDn>/device/driver` symlink, e.g. "vc4-drm").
///
/// Pure function (no filesystem access, no side effects) so the budget lookup
/// is unit-testable without a Pi attached.
///
/// @param render_driver  kernel driver name, or "" / null when unknown
/// @return max triangles per frame, 0 for no cap
inline size_t gpu_triangle_budget(const char* render_driver) {
    static const char* const kCapped[] = {"vc4"};
    if (gl_renderer_matches(render_driver, kCapped, sizeof(kCapped) / sizeof(kCapped[0]))) {
        return kVc4TriangleBudget;
    }
    return 0;
}

/// Draw time the whole model may take at one frame of the measured rate. VC4's
/// ~4,000 triangles/ms over this is kVc4TriangleBudget, so a measured rate and
/// the driver rule agree on the board the rule was made for.
constexpr float kBuildFrameMs = 250.0f;

/// The triangle cap a 3D build gets: what @p measured_rate (triangles per ms this
/// board's renderer measured, 0 = none yet) draws in kBuildFrameMs, or, before
/// anything has been measured, gpu_triangle_budget() of @p render_driver. A
/// software renderer (llvmpipe) is capped here by the rate it measures, whatever
/// GPU the render node's kernel driver names.
///
/// @return max triangles per frame, 0 for no cap
inline size_t build_triangle_cap(float measured_rate, const char* render_driver) {
    if (measured_rate > 0.0f) {
        return static_cast<size_t>(measured_rate * kBuildFrameMs);
    }
    return gpu_triangle_budget(render_driver);
}

/// Decide whether a GL_RENDERER string names a software rasterizer rather than
/// a GPU.
///
/// Mesa answers with one of these when it cannot reach the hardware — a stale
/// or mismatched userspace, a missing kernel driver, a render node the process
/// cannot open. The context creates successfully and every GL call works, so
/// nothing fails; the drawing simply happens on the CPU.
///
/// For a presentation path that exists to move work OFF the CPU, that outcome
/// is worse than no GPU at all: it pays context setup, buffer handoff and a
/// copy to spend more CPU than it saves. Callers choosing between a GPU path
/// and a CPU path must treat a software renderer as a refusal.
///
/// This asks a different question from gl_renderer_is_refused() above.
/// That one names drivers that fault during 3D draws; this one names
/// the absence of hardware. A renderer can be neither, either, or both:
/// Panfrost before Mesa 24.2 is refused for unbounded 3D draws yet presents through EGL correctly.
///
/// Pure function (no GL state, no side effects) so the decision is unit-testable
/// without a live GL context.
///
/// @param renderer  the value returned by glGetString(GL_RENDERER) (may be null)
/// @return true if the renderer is a software rasterizer (case-insensitive)
inline bool gl_renderer_is_software(const char* renderer) {
    // "swrast" also covers Mesa's "kms_swrast", which is the one that appears
    // on an SBC whose GPU kernel driver is missing but whose KMS node works.
    static const char* const SOFTWARE[] = {"llvmpipe", "softpipe", "swrast", "swiftshader"};
    return gl_renderer_matches(renderer, SOFTWARE, sizeof(SOFTWARE) / sizeof(SOFTWARE[0]));
}

} // namespace gcode
} // namespace helix
