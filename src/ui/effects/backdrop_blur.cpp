// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "backdrop_blur.h"

#include "config.h"
#include "core/data_root_resolver.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/src/misc/cache/instance/lv_image_cache.h" // not exported by lvgl.h
#include "scoped_guard_file.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef ENABLE_GLES_3D
#if LV_USE_SDL
// SDL desktop: CPU blur only (no GL context juggling needed)
#else
// DRM+EGL embedded: GPU blur path
#define BACKDROP_BLUR_GPU 1
#include "gles2_loader.h"
#include "gpu_libs.h"

#include <EGL/egl.h>
#include <fcntl.h>
#include <gbm.h>
#include <unistd.h>
using namespace helix::gles2;
#endif
#endif

namespace helix::ui {

// ============================================================================
// Circuit Breaker
// ============================================================================

static bool s_blur_disabled = false;

// The ESP32 has 8MB of PSRAM for everything, and a full-frame RGB565 snapshot is
// 768KB at 800x480: enough to starve the print thumbnail decode, all to show a
// dimmed copy of the navbar. A dim layer shows the same thing for free.
#ifdef ESP_PLATFORM
static bool s_snapshot_backdrops = false;
#else
static bool s_snapshot_backdrops = true;
#endif

namespace detail {

void reset_circuit_breaker() {
    s_blur_disabled = false;
}

bool is_blur_disabled() {
    return s_blur_disabled;
}

bool snapshot_backdrops_enabled() {
    return s_snapshot_backdrops;
}

void set_snapshot_backdrops_enabled(bool enabled) {
    s_snapshot_backdrops = enabled;
}

} // namespace detail

// ============================================================================
// CPU Box Blur (all platforms)
// ============================================================================

namespace detail {

void box_blur_argb8888(uint8_t* data, int width, int height, int iterations) {
    if (!data || width < 1 || height < 1 || iterations <= 0) {
        return;
    }

    const int stride = width * 4;
    std::vector<uint8_t> tmp(static_cast<size_t>(width) * height * 4);

    for (int iter = 0; iter < iterations; iter++) {
        // Horizontal pass: data -> tmp
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                int sum[4] = {0, 0, 0, 0};
                int count = 0;
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = x + dx;
                    if (nx >= 0 && nx < width) {
                        int idx = y * stride + nx * 4;
                        sum[0] += data[idx + 0];
                        sum[1] += data[idx + 1];
                        sum[2] += data[idx + 2];
                        sum[3] += data[idx + 3];
                        count++;
                    }
                }
                int out_idx = y * stride + x * 4;
                tmp[out_idx + 0] = static_cast<uint8_t>(sum[0] / count);
                tmp[out_idx + 1] = static_cast<uint8_t>(sum[1] / count);
                tmp[out_idx + 2] = static_cast<uint8_t>(sum[2] / count);
                tmp[out_idx + 3] = static_cast<uint8_t>(sum[3] / count);
            }
        }

        // Vertical pass: tmp -> data
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                int sum[4] = {0, 0, 0, 0};
                int count = 0;
                for (int dy = -1; dy <= 1; dy++) {
                    int ny = y + dy;
                    if (ny >= 0 && ny < height) {
                        int idx = ny * stride + x * 4;
                        sum[0] += tmp[idx + 0];
                        sum[1] += tmp[idx + 1];
                        sum[2] += tmp[idx + 2];
                        sum[3] += tmp[idx + 3];
                        count++;
                    }
                }
                int out_idx = y * stride + x * 4;
                data[out_idx + 0] = static_cast<uint8_t>(sum[0] / count);
                data[out_idx + 1] = static_cast<uint8_t>(sum[1] / count);
                data[out_idx + 2] = static_cast<uint8_t>(sum[2] / count);
                data[out_idx + 3] = static_cast<uint8_t>(sum[3] / count);
            }
        }
    }
}

void downscale_2x_argb8888(const uint8_t* src, uint8_t* dst, int src_width, int src_height,
                           int src_stride) {
    if (!src || !dst || src_width < 2 || src_height < 2) {
        return;
    }

    const int dst_width = src_width / 2;
    const int dst_height = src_height / 2;

    for (int dy = 0; dy < dst_height; dy++) {
        for (int dx = 0; dx < dst_width; dx++) {
            int sx = dx * 2;
            int sy = dy * 2;

            // Average 2x2 block (use src_stride for row offset, not width*4)
            const uint8_t* p00 = src + sy * src_stride + sx * 4;
            const uint8_t* p10 = p00 + 4;
            const uint8_t* p01 = p00 + src_stride;
            const uint8_t* p11 = p01 + 4;

            int out_idx = (dy * dst_width + dx) * 4;
            dst[out_idx + 0] = static_cast<uint8_t>((p00[0] + p10[0] + p01[0] + p11[0]) / 4);
            dst[out_idx + 1] = static_cast<uint8_t>((p00[1] + p10[1] + p01[1] + p11[1]) / 4);
            dst[out_idx + 2] = static_cast<uint8_t>((p00[2] + p10[2] + p01[2] + p11[2]) / 4);
            dst[out_idx + 3] = static_cast<uint8_t>((p00[3] + p10[3] + p01[3] + p11[3]) / 4);
        }
    }
}

void darken_argb8888_inplace(uint8_t* data, int width, int height, int stride,
                             lv_opa_t dim_opacity) {
    if (!data || width < 1 || height < 1) {
        return;
    }

    // Scale factor: (255 - dim_opacity). We multiply each RGB channel by this
    // and divide by 255 to darken the image as if a black overlay with
    // dim_opacity were composited on top.
    const uint32_t scale = 255 - dim_opacity;

    for (int y = 0; y < height; y++) {
        uint8_t* row = data + y * stride;
        for (int x = 0; x < width; x++) {
            uint8_t* pixel = row + x * 4;
            // LVGL ARGB8888 byte order: B=0, G=1, R=2, A=3
            pixel[0] = static_cast<uint8_t>((pixel[0] * scale) / 255);
            pixel[1] = static_cast<uint8_t>((pixel[1] * scale) / 255);
            pixel[2] = static_cast<uint8_t>((pixel[2] * scale) / 255);
            pixel[3] = 255; // Fully opaque
        }
    }
}

void darken_rgb565_inplace(uint8_t* data, int width, int height, int stride, lv_opa_t dim_opacity) {
    if (!data || width < 1 || height < 1) {
        return;
    }
    const uint32_t scale = 255 - dim_opacity;
    for (int y = 0; y < height; y++) {
        auto* row = reinterpret_cast<uint16_t*>(data + y * stride);
        for (int x = 0; x < width; x++) {
            const uint32_t px = row[x];
            const uint32_t r = (((px >> 11) & 0x1F) * scale) / 255;
            const uint32_t g = (((px >> 5) & 0x3F) * scale) / 255;
            const uint32_t b = ((px & 0x1F) * scale) / 255;
            row[x] = static_cast<uint16_t>((r << 11) | (g << 5) | b);
        }
    }
}

} // namespace detail

// ============================================================================
// GPU Blur (DRM+EGL only)
// ============================================================================

#ifdef BACKDROP_BLUR_GPU

namespace {

// Cached GL state for blur pipeline
struct GpuBlurState {
    EGLDisplay display = EGL_NO_DISPLAY;
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    struct gbm_device* gbm = nullptr;
    int drm_fd = -1;
    // False when display is the display backend's own EGLDisplay: blur only
    // adds a context to it, and terminating it would take the screen with it.
    bool owns_display = true;

    GLuint program = 0;
    GLuint vbo = 0;
    GLuint fbo[2] = {};
    GLuint tex[2] = {};

    GLint u_texture = -1;
    GLint u_texel_size = -1;
    GLint u_direction = -1;
    GLint a_position = -1;

    bool initialized = false;
    // Sticky after init_gpu_blur() returns false. Without this every backdrop
    // (modal open, overlay push) re-attempts EGL init and logs "Could not
    // initialize EGL" again on devices that don't have a usable GL stack
    // (Pi DSI dumb buffers, headless render nodes locked down by perms, etc.).
    bool init_failed = false;
};

static GpuBlurState s_gpu;

static const char* kBlurVertexShader = R"(
    attribute vec2 a_position;
    varying vec2 v_uv;
    void main() {
        v_uv = a_position * 0.5 + 0.5;
        gl_Position = vec4(a_position, 0.0, 1.0);
    }
)";

static const char* kBlurFragmentShader = R"(
    precision mediump float;
    uniform sampler2D u_texture;
    uniform vec2 u_texel_size;
    uniform vec2 u_direction;
    varying vec2 v_uv;

    void main() {
        // 9-tap Gaussian (sigma ~2.5)
        float weight[5];
        weight[0] = 0.2270270270;
        weight[1] = 0.1945945946;
        weight[2] = 0.1216216216;
        weight[3] = 0.0540540541;
        weight[4] = 0.0162162162;

        vec3 result = texture2D(u_texture, v_uv).rgb * weight[0];
        for (int i = 1; i < 5; i++) {
            vec2 offset = u_direction * u_texel_size * float(i);
            result += texture2D(u_texture, v_uv + offset).rgb * weight[i];
            result += texture2D(u_texture, v_uv - offset).rgb * weight[i];
        }
        gl_FragColor = vec4(result, 1.0);
    }
)";

static bool check_gl(const char* op) {
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        spdlog::error("[Backdrop Blur] GL error after {}: 0x{:04X}", op, err);
        return false;
    }
    return true;
}

static GLuint compile_shader(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);

    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        spdlog::error("[Backdrop Blur] Shader compile error: {}", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

// Create the blur context on an initialized display and make it current.
// Returns false with nothing left allocated on @p display.
static bool create_blur_context(EGLDisplay display) {
    eglBindAPI(EGL_OPENGL_ES_API);

    EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config;
    EGLint num_configs;
    if (!eglChooseConfig(display, config_attribs, &config, 1, &num_configs) || num_configs == 0) {
        return false;
    }

    EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    auto context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attribs);
    if (context == EGL_NO_CONTEXT) {
        return false;
    }

    // Try surfaceless first, then PBuffer
    EGLSurface egl_surface = EGL_NO_SURFACE;
    const char* exts = eglQueryString(display, EGL_EXTENSIONS);
    bool has_surfaceless = exts && strstr(exts, "EGL_KHR_surfaceless_context") != nullptr;

    if (has_surfaceless) {
        if (!eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context)) {
            has_surfaceless = false;
        }
    }

    if (!has_surfaceless) {
        EGLint pbuf_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
        egl_surface = eglCreatePbufferSurface(display, config, pbuf_attribs);
        if (egl_surface == EGL_NO_SURFACE ||
            !eglMakeCurrent(display, egl_surface, egl_surface, context)) {
            if (egl_surface != EGL_NO_SURFACE)
                eglDestroySurface(display, egl_surface);
            eglDestroyContext(display, context);
            return false;
        }
    }

    s_gpu.display = display;
    s_gpu.context = context;
    s_gpu.surface = egl_surface;
    return true;
}

// @p current_display is the caller's bound EGLDisplay (the display backend's,
// on an EGL screen), or EGL_NO_DISPLAY.
static bool init_gpu_blur(EGLDisplay current_display) {
    if (s_gpu.initialized)
        return true;

    // Persistent crash-loop block: a prior session that hard-faulted inside the
    // Mali/EGL init promoted /display/gpu_blur_blocked. Honor it before touching
    // any DRM device and stay on the CPU blur path for the whole session.
    if (Config::get_instance()->get<bool>("/display/gpu_blur_blocked", false)) {
        spdlog::warn("[Backdrop Blur] GPU blur blocked by /display/gpu_blur_blocked (prior driver "
                     "crash) — using CPU blur");
        s_gpu.init_failed = true;
        return false;
    }

    // DRM device paths to try
    static constexpr const char* kDrmDevices[] = {"/dev/dri/renderD128", "/dev/dri/card1",
                                                  "/dev/dri/card0"};

    // Crash-loop guard around the risky Mali/EGL init. A graceful failure (no
    // usable GL device, EGL init error, shader/link failure) removes it on return
    // and must not promote: the caller already sets init_failed and falls back to
    // CPU blur this session. Only an in-driver SIGSEGV leaves it for the next launch.
    const helix::ScopedGuardFile guard(helix::writable_path("gpu_blur_guard"));
    if (guard.armed()) {
        spdlog::debug("[Backdrop Blur] Armed GPU crash-loop guard: {}", guard.path());
    } else {
        spdlog::warn("[Backdrop Blur] Could not write GPU crash-loop guard: {}", guard.path());
    }

    // An EGL screen already has the GPU driver loaded and a display up. Opening
    // a second device beside it loads the driver a second time, which faults
    // inside the dynamic loader on some Mesa stacks (prestonbrown/helixscreen#1742).
    if (current_display != EGL_NO_DISPLAY) {
        if (create_blur_context(current_display)) {
            s_gpu.owns_display = false;
            spdlog::info("[Backdrop Blur] EGL context ready on the display's EGLDisplay");
        } else {
            spdlog::debug("[Backdrop Blur] No blur context on the display's EGLDisplay "
                          "(EGL error 0x{:04X}) - probing DRM devices",
                          eglGetError());
        }
    }

    for (const char* path : kDrmDevices) {
        if (s_gpu.context != EGL_NO_CONTEXT)
            break;
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0)
            continue;

        auto* gbm = gbm_create_device(fd);
        if (!gbm) {
            close(fd);
            continue;
        }

        auto display = eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(gbm));
        if (display == EGL_NO_DISPLAY) {
            gbm_device_destroy(gbm);
            close(fd);
            continue;
        }

        EGLint major, minor;
        if (!eglInitialize(display, &major, &minor)) {
            gbm_device_destroy(gbm);
            close(fd);
            continue;
        }

        if (!create_blur_context(display)) {
            eglTerminate(display);
            gbm_device_destroy(gbm);
            close(fd);
            continue;
        }

        s_gpu.gbm = gbm;
        s_gpu.drm_fd = fd;

        spdlog::info("[Backdrop Blur] EGL context ready via {}", path);
        break;
    }

    if (s_gpu.context == EGL_NO_CONTEXT) {
        spdlog::warn("[Backdrop Blur] Could not initialize EGL — falling back to CPU blur");
        return false;
    }

    // Helper: clean up partially-initialized GPU state on failure
    auto cleanup_on_fail = []() {
        if (s_gpu.program) {
            glDeleteProgram(s_gpu.program);
            s_gpu.program = 0;
        }
        if (s_gpu.vbo) {
            glDeleteBuffers(1, &s_gpu.vbo);
            s_gpu.vbo = 0;
        }
        glDeleteFramebuffers(2, s_gpu.fbo);
        glDeleteTextures(2, s_gpu.tex);
        s_gpu.fbo[0] = s_gpu.fbo[1] = 0;
        s_gpu.tex[0] = s_gpu.tex[1] = 0;

        eglMakeCurrent(s_gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (s_gpu.surface != EGL_NO_SURFACE)
            eglDestroySurface(s_gpu.display, s_gpu.surface);
        eglDestroyContext(s_gpu.display, s_gpu.context);
        if (s_gpu.owns_display)
            eglTerminate(s_gpu.display);
        if (s_gpu.gbm)
            gbm_device_destroy(s_gpu.gbm);
        if (s_gpu.drm_fd >= 0)
            close(s_gpu.drm_fd);
        s_gpu = {};
    };

    GLuint vs = compile_shader(GL_VERTEX_SHADER, kBlurVertexShader);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kBlurFragmentShader);
    if (!vs || !fs) {
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        cleanup_on_fail();
        return false;
    }

    s_gpu.program = glCreateProgram();
    glAttachShader(s_gpu.program, vs);
    glAttachShader(s_gpu.program, fs);
    glLinkProgram(s_gpu.program);

    GLint ok = 0;
    glGetProgramiv(s_gpu.program, GL_LINK_STATUS, &ok);
    glDeleteShader(vs);
    glDeleteShader(fs);

    if (!ok) {
        char log[512];
        glGetProgramInfoLog(s_gpu.program, sizeof(log), nullptr, log);
        spdlog::error("[Backdrop Blur] Program link error: {}", log);
        cleanup_on_fail();
        return false;
    }

    s_gpu.u_texture = glGetUniformLocation(s_gpu.program, "u_texture");
    s_gpu.u_texel_size = glGetUniformLocation(s_gpu.program, "u_texel_size");
    s_gpu.u_direction = glGetUniformLocation(s_gpu.program, "u_direction");
    s_gpu.a_position = glGetAttribLocation(s_gpu.program, "a_position");

    // Fullscreen quad VBO
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-c-arrays)
    static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glGenBuffers(1, &s_gpu.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, s_gpu.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

    // Create 2 FBOs + textures for ping-pong blur
    glGenFramebuffers(2, s_gpu.fbo);
    glGenTextures(2, s_gpu.tex);

    for (int i = 0; i < 2; i++) {
        glBindTexture(GL_TEXTURE_2D, s_gpu.tex[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        glBindFramebuffer(GL_FRAMEBUFFER, s_gpu.fbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_gpu.tex[i],
                               0);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    if (!check_gl("init_gpu_blur setup")) {
        cleanup_on_fail();
        return false;
    }

    // Release context (will re-acquire via guard when blurring)
    eglMakeCurrent(s_gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    s_gpu.initialized = true;

    // Pipeline is up. The guard above is removed as this function returns, so a
    // clean run doesn't look like a mid-init fault on the next launch.
    spdlog::debug("[Backdrop Blur] GPU blur pipeline initialized");
    return true;
}

static void destroy_gpu_blur() {
    if (!s_gpu.initialized || s_gpu.display == EGL_NO_DISPLAY)
        return;

    // Acquire context for cleanup
    auto surface = s_gpu.surface != EGL_NO_SURFACE ? s_gpu.surface : EGL_NO_SURFACE;
    eglMakeCurrent(s_gpu.display, surface, surface, s_gpu.context);

    if (s_gpu.vbo)
        glDeleteBuffers(1, &s_gpu.vbo);
    glDeleteFramebuffers(2, s_gpu.fbo);
    glDeleteTextures(2, s_gpu.tex);
    if (s_gpu.program)
        glDeleteProgram(s_gpu.program);

    eglMakeCurrent(s_gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

    if (s_gpu.surface != EGL_NO_SURFACE)
        eglDestroySurface(s_gpu.display, s_gpu.surface);
    eglDestroyContext(s_gpu.display, s_gpu.context);
    if (s_gpu.owns_display)
        eglTerminate(s_gpu.display);

    if (s_gpu.gbm)
        gbm_device_destroy(s_gpu.gbm);
    if (s_gpu.drm_fd >= 0)
        close(s_gpu.drm_fd);

    s_gpu = {};
    spdlog::debug("[Backdrop Blur] GPU resources cleaned up");
}

/// Run 2-pass Gaussian blur on the GPU. Returns true on success.
/// Input: ARGB8888 buffer. Output: same buffer, blurred.
static bool gpu_blur(uint8_t* data, int width, int height) {
    if (s_gpu.init_failed)
        return false;

    // Nothing below may run without the GPU stack: every EGL, GBM and GL call
    // is a trampoline into a library this system may not have.
    using helix::gpu_libs::Lib;
    if (!s_gpu.initialized &&
        (!helix::gpu_libs::available_all({Lib::Egl, Lib::Gles2, Lib::Gbm, Lib::Drm}) ||
         !helix::gles2::load(helix::gpu_libs::gles2_proc))) {
        s_gpu.init_failed = true;
        return false;
    }

    // Save before init: init_gpu_blur() binds and then releases its own context, which
    // unbinds the caller's (LVGL's display context on the EGL backend). Losing it fails
    // every later eglSwapBuffers and freezes the screen.
    auto saved_display = eglGetCurrentDisplay();
    auto saved_context = eglGetCurrentContext();
    auto saved_draw = eglGetCurrentSurface(EGL_DRAW);
    auto saved_read = eglGetCurrentSurface(EGL_READ);

    if (!s_gpu.initialized && !init_gpu_blur(saved_display)) {
        s_gpu.init_failed = true;
        if (saved_context != EGL_NO_CONTEXT)
            eglMakeCurrent(saved_display, saved_draw, saved_read, saved_context);
        return false;
    }

    if (saved_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(saved_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }

    auto egl_surface = s_gpu.surface != EGL_NO_SURFACE ? s_gpu.surface : EGL_NO_SURFACE;
    if (!eglMakeCurrent(s_gpu.display, egl_surface, egl_surface, s_gpu.context)) {
        spdlog::error("[Backdrop Blur] Failed to acquire EGL context for blur");
        if (saved_context != EGL_NO_CONTEXT)
            eglMakeCurrent(saved_display, saved_draw, saved_read, saved_context);
        return false;
    }

    // Upload source data to texture 0
    glBindTexture(GL_TEXTURE_2D, s_gpu.tex[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, data);

    // Also allocate texture 1 at the same size
    glBindTexture(GL_TEXTURE_2D, s_gpu.tex[1]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

    glUseProgram(s_gpu.program);
    glViewport(0, 0, width, height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);

    glUniform1i(s_gpu.u_texture, 0);
    glUniform2f(s_gpu.u_texel_size, 1.0f / width, 1.0f / height);

    glBindBuffer(GL_ARRAY_BUFFER, s_gpu.vbo);
    glEnableVertexAttribArray(static_cast<GLuint>(s_gpu.a_position));
    glVertexAttribPointer(static_cast<GLuint>(s_gpu.a_position), 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    // 2 iterations (4 passes) for stronger blur
    for (int iter = 0; iter < 2; iter++) {
        // Horizontal: tex[0] -> fbo[1]/tex[1]
        glBindFramebuffer(GL_FRAMEBUFFER, s_gpu.fbo[1]);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_gpu.tex[0]);
        glUniform2f(s_gpu.u_direction, 1.0f, 0.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        // Vertical: tex[1] -> fbo[0]/tex[0]
        glBindFramebuffer(GL_FRAMEBUFFER, s_gpu.fbo[0]);
        glBindTexture(GL_TEXTURE_2D, s_gpu.tex[1]);
        glUniform2f(s_gpu.u_direction, 0.0f, 1.0f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    // Read back result from tex[0] (bound to fbo[0])
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, data);

    bool ok = check_gl("gpu_blur");

    // Cleanup state
    glDisableVertexAttribArray(static_cast<GLuint>(s_gpu.a_position));
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    // Restore previous EGL context
    eglMakeCurrent(s_gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (saved_context != EGL_NO_CONTEXT) {
        eglMakeCurrent(saved_display, saved_draw, saved_read, saved_context);
    }

    return ok;
}

} // anonymous namespace

#endif // BACKDROP_BLUR_GPU

// ============================================================================
// Snapshot + Blur Pipeline
// ============================================================================

/// Event callback to free the draw_buf when the image widget is deleted.
/// The render thread may still be blending this very image when the modal
/// teardown deletes it, so the free must drain the draw units first.
static void on_backdrop_image_deleted(lv_event_t* e) {
    auto* buf = static_cast<lv_draw_buf_t*>(lv_event_get_user_data(e));
    if (buf) {
        helix::safe_draw_buf_destroy(buf, "bd_img");
        spdlog::trace("[Backdrop Blur] Freed backdrop draw buffer");
    }
}

/// The delete hook of a blurred backdrop: the same free, under a name of its own
/// so a re-take can tell a blurred image from a darkened one.
static void on_blurred_image_deleted(lv_event_t* e) {
    on_backdrop_image_deleted(e);
}

static bool is_blurred_backdrop(lv_obj_t* obj) {
    const uint32_t count = lv_obj_get_event_count(obj);
    for (uint32_t i = 0; i < count; i++) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc && lv_event_dsc_get_cb(dsc) == on_blurred_image_deleted)
            return true;
    }
    return false;
}

namespace {

/// A blurred, dimmed picture of the screen, tight-stride ARGB8888.
struct BlurredShot {
    std::vector<uint8_t> pixels;
    int w = 0;
    int h = 0;
};

/// Snapshot @p screen, then downscale, blur and dim it. The full-size snapshot is
/// freed before returning, so it is the only full frame this ever holds. False
/// when that snapshot cannot be taken.
bool render_blurred(lv_obj_t* screen, lv_opa_t dim_opacity, BlurredShot& out) {
    lv_draw_buf_t* snapshot = lv_snapshot_take(screen, LV_COLOR_FORMAT_ARGB8888);
    if (!snapshot) {
        return false;
    }

    const int snap_w = static_cast<int>(snapshot->header.w);
    const int snap_h = static_cast<int>(snapshot->header.h);
    const auto* snap_data = static_cast<const uint8_t*>(snapshot->data);
    const uint32_t snap_stride = snapshot->header.stride;
    spdlog::debug("[Backdrop Blur] Snapshot {}x{}", snap_w, snap_h);

    out.w = snap_w / 2;
    out.h = snap_h / 2;
    if (out.w < 2 || out.h < 2) {
        // Too small to downscale: blur the original.
        out.w = snap_w;
        out.h = snap_h;
    }

    out.pixels.resize(static_cast<size_t>(out.w) * out.h * 4);
    if (out.w != snap_w) {
        detail::downscale_2x_argb8888(snap_data, out.pixels.data(), snap_w, snap_h,
                                      static_cast<int>(snap_stride));
    } else {
        // box_blur works in width*4 rows, whatever the snapshot's stride.
        const uint32_t tight_stride = static_cast<uint32_t>(snap_w) * 4;
        for (int y = 0; y < snap_h; y++) {
            std::memcpy(out.pixels.data() + y * tight_stride, snap_data + y * snap_stride,
                        tight_stride);
        }
    }
    lv_draw_buf_destroy(snapshot);

    bool blurred = false;
#ifdef BACKDROP_BLUR_GPU
    blurred = gpu_blur(out.pixels.data(), out.w, out.h);
    if (!blurred) {
        spdlog::debug("[Backdrop Blur] GPU blur failed, falling back to CPU");
    }
#endif
    if (!blurred) {
        detail::box_blur_argb8888(out.pixels.data(), out.w, out.h, 3);
    }

    // Dimmed in the pixels: no per-frame opacity overlay.
    detail::darken_argb8888_inplace(out.pixels.data(), out.w, out.h, out.w * 4, dim_opacity);
    return true;
}

/// Copy @p shot into @p dst row by row: LVGL rounds a draw buffer's stride up to
/// LV_DRAW_BUF_STRIDE_ALIGN, and a flat copy across differing strides shifts
/// every row into a diagonal smear.
void copy_shot(const BlurredShot& shot, lv_draw_buf_t* dst) {
    const uint32_t tight_stride = static_cast<uint32_t>(shot.w) * 4;
    const uint32_t stride = dst->header.stride;
    auto* out = static_cast<uint8_t*>(dst->data);
    for (int y = 0; y < shot.h; y++) {
        std::memcpy(out + y * stride, shot.pixels.data() + y * tight_stride, tight_stride);
    }
}

} // namespace

lv_obj_t* create_blurred_backdrop(lv_obj_t* parent, lv_opa_t dim_opacity) {
    if (s_blur_disabled) {
        return nullptr;
    }

    if (!parent) {
        spdlog::warn("[Backdrop Blur] Null parent — disabling blur permanently");
        s_blur_disabled = true;
        return nullptr;
    }

#if LV_COLOR_DEPTH == 16
    // RGB565 devices: skip blur — use darkened snapshot instead.
    // lv_snapshot_take with ARGB8888 works on all color depths.
    return create_darkened_backdrop(parent, dim_opacity);
#endif

    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        spdlog::warn("[Backdrop Blur] No active screen — disabling blur permanently");
        s_blur_disabled = true;
        return nullptr;
    }

    BlurredShot shot;
    if (!render_blurred(screen, dim_opacity, shot)) {
        spdlog::warn("[Backdrop Blur] Snapshot failed — disabling blur permanently");
        s_blur_disabled = true;
        return nullptr;
    }

    // Smaller than the screen: the full-screen image widget stretches it.
    lv_draw_buf_t* result_buf = lv_draw_buf_create(
        static_cast<uint32_t>(shot.w), static_cast<uint32_t>(shot.h), LV_COLOR_FORMAT_ARGB8888, 0);
    if (!result_buf) {
        spdlog::warn("[Backdrop Blur] Failed to allocate result buffer — disabling blur");
        s_blur_disabled = true;
        return nullptr;
    }
    copy_shot(shot, result_buf);

    lv_obj_t* img = lv_image_create(parent);
    lv_obj_set_size(img, LV_PCT(100), LV_PCT(100));
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    lv_image_set_src(img, result_buf);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_set_clickable(img, true);
    lv_obj_set_scrollable(img, false);

    // Free draw buffer when image is deleted
    lv_obj_add_event_cb(img, on_blurred_image_deleted, LV_EVENT_DELETE, result_buf);

    spdlog::debug("[Backdrop Blur] Created blurred backdrop ({}x{} blur, dim_opacity={})", shot.w,
                  shot.h, dim_opacity);
    return img;
}

lv_obj_t* create_dim_layer(lv_obj_t* parent, lv_opa_t dim_opacity) {
    lv_obj_t* layer = lv_obj_create(parent);
    lv_obj_set_size(layer, LV_PCT(100), LV_PCT(100));
    lv_obj_align(layer, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_bg_color(layer, lv_color_black(), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(layer, dim_opacity, LV_PART_MAIN);
    lv_obj_set_style_border_width(layer, 0, LV_PART_MAIN);
    lv_obj_set_style_radius(layer, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(layer, 0, LV_PART_MAIN);
    lv_obj_set_clickable(layer, true);
    lv_obj_set_scrollable(layer, false);
    return layer;
}

static void darken_inplace(lv_draw_buf_t* buf, lv_opa_t dim_opacity) {
    const int w = static_cast<int>(buf->header.w);
    const int h = static_cast<int>(buf->header.h);
    const int stride = static_cast<int>(buf->header.stride);
    if (buf->header.cf == LV_COLOR_FORMAT_RGB565) {
        detail::darken_rgb565_inplace(buf->data, w, h, stride, dim_opacity);
    } else {
        detail::darken_argb8888_inplace(buf->data, w, h, stride, dim_opacity);
    }
}

lv_obj_t* create_darkened_backdrop(lv_obj_t* parent, lv_opa_t dim_opacity) {
    if (!parent) {
        spdlog::warn("[Backdrop Darken] Null parent");
        return nullptr;
    }

    // Step 1: Snapshot current screen
    lv_obj_t* screen = lv_screen_active();
    if (!screen) {
        spdlog::warn("[Backdrop Darken] No active screen");
        return nullptr;
    }

    // Measurement spike: HELIX_SNAPSHOT_BACKDROPS=0 selects the live dim layer.
    static const bool s_env_applied = [] {
        const char* v = std::getenv("HELIX_SNAPSHOT_BACKDROPS");
        if (v && v[0] == '0') {
            s_snapshot_backdrops = false;
        }
        spdlog::info("[Backdrop Darken] HELIX_SNAPSHOT_BACKDROPS={} -> {}", v ? v : "(unset)",
                     s_snapshot_backdrops ? "snapshot" : "dim layer");
        return true;
    }();
    (void)s_env_applied;

    if (!s_snapshot_backdrops) {
        spdlog::info("[Backdrop Darken] Path: dim layer");
        return create_dim_layer(parent, dim_opacity);
    }
    spdlog::info("[Backdrop Darken] Path: snapshot");

    // A 16-bit display snapshots in its own format: half the memory of ARGB8888
    // (768KB rather than 1.5MB at 800x480) and a plain copy to draw. The
    // snapshot buffer itself becomes the image source.
    lv_display_t* disp = lv_obj_get_display(screen);
    const bool rgb565 = disp && lv_display_get_color_format(disp) == LV_COLOR_FORMAT_RGB565;
    lv_draw_buf_t* snapshot =
        lv_snapshot_take(screen, rgb565 ? LV_COLOR_FORMAT_RGB565 : LV_COLOR_FORMAT_ARGB8888);
    if (!snapshot) {
        // A full frame that did not fit once will not fit on the next overlay
        // either, and every attempt fragments the heap a little more.
        spdlog::warn("[Backdrop Darken] Snapshot failed: every later backdrop is a plain dim "
                     "layer until restart");
        s_snapshot_backdrops = false;
        return create_dim_layer(parent, dim_opacity);
    }

    spdlog::debug("[Backdrop Darken] Snapshot {}x{} (stride={}, {})",
                  static_cast<uint32_t>(snapshot->header.w),
                  static_cast<uint32_t>(snapshot->header.h),
                  static_cast<uint32_t>(snapshot->header.stride), rgb565 ? "RGB565" : "ARGB8888");

    // Step 2: Darken the snapshot pixels in-place
    darken_inplace(snapshot, dim_opacity);

    // Step 3: Create image widget
    lv_obj_t* img = lv_image_create(parent);
    lv_obj_set_size(img, LV_PCT(100), LV_PCT(100));
    lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    lv_image_set_src(img, snapshot);
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
    lv_obj_set_clickable(img, true);
    lv_obj_set_scrollable(img, false);

    // Free draw buffer when image is deleted
    lv_obj_add_event_cb(img, on_backdrop_image_deleted, LV_EVENT_DELETE, snapshot);

    spdlog::debug("[Backdrop Darken] Created darkened backdrop (dim_opacity={})", dim_opacity);
    return img;
}

bool retake_darkened_backdrop(lv_obj_t* backdrop, lv_opa_t dim_opacity) {
    if (!backdrop || !lv_obj_check_type(backdrop, &lv_image_class))
        return false;
    auto* buf = static_cast<lv_draw_buf_t*>(const_cast<void*>(lv_image_get_src(backdrop)));
    lv_obj_t* screen = lv_screen_active();
    if (!buf || !screen)
        return false;

    // A draw unit may still be blending the old pixels on the render thread.
    lv_draw_wait_for_finish();
    if (lv_snapshot_take_to_draw_buf(screen, static_cast<lv_color_format_t>(buf->header.cf), buf) !=
        LV_RESULT_OK)
        return false;
    darken_inplace(buf, dim_opacity);
    lv_image_cache_drop(buf);
    lv_obj_invalidate(backdrop);
    return true;
}

static bool retake_blurred_backdrop(lv_obj_t* backdrop, lv_opa_t dim_opacity) {
    if (s_blur_disabled)
        return false;
    auto* buf = static_cast<lv_draw_buf_t*>(const_cast<void*>(lv_image_get_src(backdrop)));
    lv_obj_t* screen = lv_screen_active();
    if (!buf || !screen)
        return false;

    // A re-take runs on every navigation under a modal while that modal already
    // holds its own picture, so one refused frame keeps the old pixels and leaves
    // blur on; the breaker is for a new backdrop that cannot get a frame at all.
    BlurredShot shot;
    if (!render_blurred(screen, dim_opacity, shot)) {
        spdlog::debug("[Backdrop Blur] Re-take snapshot failed — keeping the old picture");
        return false;
    }
    if (static_cast<uint32_t>(shot.w) != buf->header.w ||
        static_cast<uint32_t>(shot.h) != buf->header.h)
        return false; // the screen was resized under it

    // A draw unit may still be blending the old pixels on the render thread.
    lv_draw_wait_for_finish();
    copy_shot(shot, buf);
    lv_image_cache_drop(buf);
    lv_obj_invalidate(backdrop);
    return true;
}

bool retake_backdrop(lv_obj_t* backdrop, lv_opa_t dim_opacity) {
    if (!backdrop || !lv_obj_check_type(backdrop, &lv_image_class))
        return false;
    if (is_blurred_backdrop(backdrop))
        return retake_blurred_backdrop(backdrop, dim_opacity);
    return retake_darkened_backdrop(backdrop, dim_opacity);
}

void backdrop_blur_cleanup() {
#ifdef BACKDROP_BLUR_GPU
    destroy_gpu_blur();
#endif
    // Backdrop blur disabled pending stability testing
    s_blur_disabled = true;
    spdlog::debug("[Backdrop Blur] Cleanup complete");
}

} // namespace helix::ui
