// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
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

/// Whether a GL_RENDERER names Mesa's panfrost driver (Mali Midgard and Bifrost).
///
/// Panfrost allocates each draw's vertex-shader outputs (varyings) as one buffer sized
/// by the draw's vertex count, from the batch's transient pool, and holds it until the
/// batch is submitted. Before Mesa 25.0 a failed allocation there crashes the process:
/// through 24.1 panfrost_bo_create() ends in unreachable(), and in 24.2 and 24.3 the pool
/// dereferences the NULL buffer it got back, both inside glDrawArrays (issues #966, #1084,
/// #1085: SIGSEGV at 0x28 on 22.3.6). From 25.0 the pool returns a null pointer and the
/// driver only logs the failure: the draw goes ahead with no varying buffer, no GL error
/// is raised, and the frame can come out wrong. glGetError() therefore sees none of it,
/// so the renderer bounds every draw and batch (kMaxDrawVertices, kFlushEveryVertices)
/// and refuses a crashing release only when those bounds are off (gl_renderer_is_refused()).
///
/// @param renderer  the value returned by glGetString(GL_RENDERER) (may be null)
inline bool gl_renderer_is_panfrost(const char* renderer) {
    static const char* const kDenylist[] = {"panfrost"};
    return gl_renderer_matches(renderer, kDenylist, sizeof(kDenylist) / sizeof(kDenylist[0]));
}

/// Environment variable that, set to "off", lets the 3D renderer draw on a GPU
/// gl_renderer_is_refused() refuses. A device-test diagnostic.
constexpr const char* kGpuDenylistEnv = "HELIX_GPU_DENYLIST";

/// Whether the value of kGpuDenylistEnv switches the refusal off. Only the exact
/// string "off" does; unset, empty or any other value keeps it on, so a typo never
/// sends a refused GPU down the path that crashed it.
inline bool gpu_denylist_disabled(const char* env_value) {
    return env_value != nullptr && std::strcmp(env_value, "off") == 0;
}

/// A Mesa release as GL_VERSION names it ("OpenGL ES 3.1 Mesa 22.3.6" is 22.3).
struct MesaVersion {
    int major = 0;
    int minor = 0;

    bool operator==(const MesaVersion& o) const {
        return major == o.major && minor == o.minor;
    }
};

/// Reads the Mesa major.minor from a GL_VERSION string ("OpenGL ES 3.2 Mesa 24.2.0-devel
/// (git-...)" is 24.2). Mesa panfrost before 25.0 crashes when a draw's buffer allocation
/// fails, and later releases log it and draw on, so the release decides how a failure ends.
///
/// @return nullopt for a null string, a driver that is not Mesa, or no "X.Y" after "Mesa "
inline std::optional<MesaVersion> parse_mesa_version(const char* gl_version) {
    if (gl_version == nullptr) {
        return std::nullopt;
    }
    const std::string v(gl_version);
    const auto at = v.find("Mesa ");
    if (at == std::string::npos) {
        return std::nullopt;
    }
    size_t i = at + 5;
    auto read_number = [&](int& out) {
        const size_t start = i;
        long value = 0;
        while (i < v.size() && std::isdigit(static_cast<unsigned char>(v[i])) && i - start < 6) {
            value = value * 10 + (v[i] - '0');
            ++i;
        }
        out = static_cast<int>(value);
        return i > start && (i >= v.size() || !std::isdigit(static_cast<unsigned char>(v[i])));
    };
    MesaVersion out;
    if (!read_number(out.major) || i >= v.size() || v[i] != '.') {
        return std::nullopt;
    }
    ++i;
    if (!read_number(out.minor)) {
        return std::nullopt;
    }
    return out;
}

/// Most vertices one glDrawArrays may draw. Mesa panfrost allocates a draw's varyings as
/// one buffer of vertices x stride (about 64 bytes here), so 256k keeps it near 16 MiB.
constexpr size_t kMaxDrawVertices = 256 * 1024 / 3 * 3;
/// Vertices a batch may submit before a glFlush. Panfrost holds every draw's varyings
/// until the batch is submitted, so this bounds their total (about 64 MiB). The flush
/// falls between layers, so one layer larger than this is a batch of its own.
constexpr size_t kFlushEveryVertices = 1024 * 1024;

/// Environment variable that, set to "off", draws every layer in one call with no
/// mid-frame flush: the unbounded allocation, for reproducing it on a device.
constexpr const char* kGpuDrawChunksEnv = "HELIX_GPU_DRAW_CHUNKS";

/// Whether the value of kGpuDrawChunksEnv switches chunked draws off. Only the exact
/// string "off" does.
inline bool gpu_draw_chunks_disabled(const char* env_value) {
    return env_value != nullptr && std::strcmp(env_value, "off") == 0;
}

/// First Mesa release whose panfrost survives a failed draw allocation (it logs the failure
/// and draws without the buffer) instead of crashing.
constexpr MesaVersion kPanfrostAllocFailureFixed{25, 0};

/// Whether a driver crashes the process when a draw's buffer allocation fails: panfrost
/// on a Mesa older than 25.0, or on a GL_VERSION that names no Mesa release.
inline bool gl_driver_faults_on_failed_allocation(const char* renderer, const char* gl_version) {
    if (!gl_renderer_is_panfrost(renderer)) {
        return false;
    }
    const auto mesa = parse_mesa_version(gl_version);
    if (!mesa) {
        return true;
    }
    return mesa->major < kPanfrostAllocFailureFixed.major ||
           (mesa->major == kPanfrostAllocFailureFixed.major &&
            mesa->minor < kPanfrostAllocFailureFixed.minor);
}

/// Decide, before the first GPU draw, whether the 3D renderer refuses this GPU and draws
/// the CPU 2D preview instead: a driver that crashes on a failed allocation
/// (gl_driver_faults_on_failed_allocation()) with draws unbounded
/// (HELIX_GPU_DRAW_CHUNKS=off), unless @p denylist_env (kGpuDenylistEnv) is "off".
/// With bounded draws every allocation stays small, so no GPU is refused. GPUs this misses
/// are still covered by the crash-loop breaker (a guard file promoted to a persistent
/// block after one fault inside the driver).
///
/// Pure function (no GL state, no side effects) so the decision is unit-testable
/// without a live GL context.
///
/// @param renderer       glGetString(GL_RENDERER) (may be null)
/// @param gl_version     glGetString(GL_VERSION) (may be null)
/// @param draws_bounded  whether draws are split and flushed (BoundedDrawBatch enabled)
/// @param denylist_env   the value of kGpuDenylistEnv (may be null)
inline bool gl_renderer_is_refused(const char* renderer, const char* gl_version, bool draws_bounded,
                                   const char* denylist_env) {
    return gl_driver_faults_on_failed_allocation(renderer, gl_version) && !draws_bounded &&
           !gpu_denylist_disabled(denylist_env);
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

/// The cap after a pin (HELIX_GCODE_TRI_CAP): a whole number that can only
/// LOWER @p derived, so a desktop can show what a slower board builds but no
/// setting can lift the cap that keeps a vc4 or panfrost GPU from hanging on
/// a large draw. A derived 0 (uncapped) takes the pin. A missing, empty, zero
/// or non-numeric pin leaves @p derived as it is.
inline size_t pinned_triangle_cap(size_t derived, const char* pin) {
    if (!pin || !*pin) {
        return derived;
    }
    size_t value = 0;
    for (const char* c = pin; *c; ++c) {
        if (*c < '0' || *c > '9' || value > (SIZE_MAX - 9) / 10) {
            return derived;
        }
        value = value * 10 + static_cast<size_t>(*c - '0');
    }
    if (value == 0) {
        return derived;
    }
    return (derived == 0 || value < derived) ? value : derived;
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
/// That one names drivers that crash during unbounded 3D draws; this one names
/// the absence of hardware. A renderer can be neither, either, or both:
/// panfrost before Mesa 25.0 is refused for unbounded 3D draws yet presents
/// through EGL correctly.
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
