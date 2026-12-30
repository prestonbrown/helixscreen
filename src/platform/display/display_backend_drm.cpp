// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen - Linux DRM/KMS Display Backend Implementation

#ifdef HELIX_DISPLAY_DRM

#include "display_backend_drm.h"

#include "../../../include/drm_mode_matching.h"
#include "../../../include/pending_startup_warnings.h"
#include "config.h"
#include "drm_rotation_strategy.h"
#include "env_knobs.h"
#include "framebuffer_fill.h"
#include "gpu_libs.h"
#include "helix_display_telemetry.h"
#include "input_device_scanner.h"
#include "lvgl/src/indev/lv_indev_private.h"
#include "refresh_timing_env.h"
#include "render_scale.h"
#include "touch_calibration.h"
#include "touch_calibration_wrapper.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

// lv_conf_internal.h derives LV_LINUX_DRM_USE_EGL from LV_USE_OPENGLES and
// redefines it with no #ifndef guard, so a value set in lv_conf.h does not
// survive. Ask the preprocessor what it resolved to, never the header.
//
// Both directions are errors, and they fail differently. A request with no
// result gives a backend that believes it is GPU-accelerated and presents
// through dumb buffers. A result with no request is worse: mk/egl-link.mk
// compiles this file twice into one binary and tells the two apart by this
// macro alone, so LV_USE_OPENGLES turned on in lv_conf.h would make both of
// them EGL, leaving nothing to step down to when the probe declines.
#if defined(HELIX_ENABLE_OPENGLES) && !LV_LINUX_DRM_USE_EGL
#error "HELIX_ENABLE_OPENGLES set but LVGL resolved LV_LINUX_DRM_USE_EGL to 0"
#endif
#if !defined(HELIX_ENABLE_OPENGLES) && LV_LINUX_DRM_USE_EGL
#error "LVGL resolved LV_LINUX_DRM_USE_EGL to 1 without HELIX_ENABLE_OPENGLES: \
set ENABLE_OPENGLES in the build, do not edit LV_USE_OPENGLES in lv_conf.h"
#endif

// HELIX_EGL_XRGB leaves the X byte of an XRGB8888 display undefined, which is safe only
// while the display shader ignores it. The LVGL patch that makes it do so defines this.
#if LV_LINUX_DRM_USE_EGL && !defined(HELIX_LV_OPENGLES_XRGB_IGNORES_X)
#error "lib/lvgl lacks lvgl-egl-xrgb-shader.patch: HELIX_EGL_XRGB would present the X byte as alpha"
#endif

// System includes for device access checks and DRM capability detection
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <xf86drm.h>
#include <xf86drmMode.h>

namespace {

/// The libraries this compile of the backend calls into. The EGL presentation
/// path needs the GPU stack on top of libdrm.
bool drm_libs_present() {
    return helix::gpu_libs::drm_libs_present(LV_LINUX_DRM_USE_EGL != 0);
}

/// Whether this backend finds and opens its input devices through libinput.
bool use_libinput() {
    return helix::gpu_libs::input_discovery(LV_USE_LIBINPUT != 0) ==
           helix::gpu_libs::InputDiscovery::Libinput;
}

/**
 * @brief Check if a DRM device supports dumb buffers and has a connected display
 *
 * Pi 5 has multiple DRM cards:
 * - card0: v3d (3D only, no display output)
 * - card1: drm-rp1-dsi (DSI touchscreen)
 * - card2: vc4-drm (HDMI output)
 *
 * We need to find one that supports dumb buffers for framebuffer allocation.
 */
bool drm_device_supports_display(const std::string& device_path) {
    int fd = open(device_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    uint64_t has_dumb = 0;
    if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0 || !has_dumb) {
        close(fd);
        spdlog::debug("[DRM Backend] {}: no dumb buffer support", device_path);
        return false;
    }

    // Check driver name. simpledrm is the kernel fallback that presents the
    // firmware/bootloader framebuffer as a DRM device. It advertises dumb
    // buffer support but the buffers cannot be mmap'd into userspace, so
    // LVGL's drm_allocate_dumb() fails on the mmap() step. Skip simpledrm
    // entirely and let the backend fall back to fbdev.
    // See prestonbrown/helixscreen#766.
    drmVersionPtr version = drmGetVersion(fd);
    if (version && version->name && std::string(version->name) == "simpledrm") {
        drmFreeVersion(version);
        close(fd);
        spdlog::warn("[DRM Backend] {}: driver is 'simpledrm' (firmware framebuffer). "
                     "simpledrm cannot allocate renderable buffers; HelixScreen "
                     "will use the fbdev backend instead.",
                     device_path);
        spdlog::warn("[DRM Backend] To enable full DRM acceleration on Raspberry Pi / "
                     "RatOS: add 'dtoverlay=vc4-kms-v3d' to /boot/firmware/config.txt "
                     "and reboot.");
        helix::PendingStartupWarnings::instance().enqueue(
            helix::PendingStartupWarnings::Severity::WARNING,
            "DRM driver is 'simpledrm' — using framebuffer fallback. "
            "Add 'dtoverlay=vc4-kms-v3d' to your boot config for full DRM.");
        return false;
    }
    if (version) {
        drmFreeVersion(version);
    }

    // Check if there's at least one connected connector
    drmModeRes* resources = drmModeGetResources(fd);
    if (!resources) {
        close(fd);
        spdlog::debug("[DRM Backend] {}: failed to get DRM resources", device_path);
        return false;
    }

    bool has_connected = false;
    for (int i = 0; i < resources->count_connectors; i++) {
        drmModeConnector* connector = drmModeGetConnector(fd, resources->connectors[i]);
        if (connector) {
            if (connector->connection == DRM_MODE_CONNECTED) {
                has_connected = true;
                spdlog::debug("[DRM Backend] {}: found connected connector type {}", device_path,
                              connector->connector_type);
            }
            drmModeFreeConnector(connector);
            if (has_connected)
                break;
        }
    }

    drmModeFreeResources(resources);
    close(fd);

    if (!has_connected) {
        spdlog::debug("[DRM Backend] {}: no connected displays", device_path);
    }

    return has_connected;
}

/**
 * @brief Check if a path points to a valid DRM device (exists and responds to DRM ioctls)
 */
bool is_valid_drm_device(const std::string& path) {
    int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    drmVersionPtr version = drmGetVersion(fd);
    close(fd);
    if (!version) {
        return false;
    }
    drmFreeVersion(version);
    return true;
}

/**
 * @brief Auto-detect the best DRM device
 *
 * Priority order for device selection:
 * 1. Environment variable HELIX_DRM_DEVICE (for debugging/testing)
 * 2. Config file /display/drm_device (user preference)
 * 3. Auto-detection: scan /dev/dri/card* for first with dumb buffers + connected display
 *
 * Pi 5 has multiple DRM cards: card0 (v3d, 3D only), card1 (DSI), card2 (vc4/HDMI)
 */
std::string auto_detect_drm_device() {
    // Priority 1: Environment variable override (for debugging/testing)
    const char* env_device = std::getenv("HELIX_DRM_DEVICE");
    if (env_device && env_device[0] != '\0') {
        if (is_valid_drm_device(env_device)) {
            spdlog::info("[DRM Backend] Using DRM device from HELIX_DRM_DEVICE: {}", env_device);
            return env_device;
        }
        spdlog::warn("[DRM Backend] HELIX_DRM_DEVICE='{}' is not a valid DRM device, "
                     "falling back to auto-detection",
                     env_device);
    }

    // Priority 2: Config file override
    helix::Config* cfg = helix::Config::get_instance();
    std::string config_device = cfg->get<std::string>("/display/drm_device", "");
    if (!config_device.empty()) {
        if (is_valid_drm_device(config_device)) {
            spdlog::info("[DRM Backend] Using DRM device from config: {}", config_device);
            return config_device;
        }
        spdlog::warn("[DRM Backend] Config drm_device '{}' is not a valid DRM device, "
                     "falling back to auto-detection",
                     config_device);
    }

    // Priority 3: Auto-detection
    spdlog::debug("[DRM Backend] Auto-detecting DRM device...");

    // Scan /dev/dri/card* in order
    DIR* dir = opendir("/dev/dri");
    if (!dir) {
        spdlog::info("[DRM Backend] /dev/dri not found, DRM not available");
        return {};
    }

    std::vector<std::string> candidates;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, "card", 4) == 0) {
            candidates.push_back(std::string("/dev/dri/") + entry->d_name);
        }
    }
    closedir(dir);

    // Sort to ensure consistent order (card0, card1, card2...)
    std::sort(candidates.begin(), candidates.end());

    for (const auto& candidate : candidates) {
        spdlog::debug("[DRM Backend] Checking DRM device: {}", candidate);
        if (drm_device_supports_display(candidate)) {
            spdlog::info("[DRM Backend] Auto-detected DRM device: {}", candidate);
            return candidate;
        }
    }

    spdlog::info("[DRM Backend] No suitable DRM device found");
    return {};
}

} // namespace

// Without libdrm the device stays empty, which is_available() reports, so no
// call reaches the library on a system that lacks it.
DisplayBackendDRM::DisplayBackendDRM()
    : drm_device_(drm_libs_present() ? auto_detect_drm_device() : std::string()) {}

DisplayBackendDRM::DisplayBackendDRM(const std::string& drm_device) : drm_device_(drm_device) {}

DisplayBackendDRM::~DisplayBackendDRM() {
    // Tear down the calibration read callback before calibration_context_ (a value
    // member) is destroyed. Nothing deletes indevs until lv_deinit(), so the
    // pointer indev outlives this backend; if an indev read fired between our
    // destruction and lv_deinit(), calibrated_read_cb would reach the freed
    // calibration_context_ (use-after-free / SIGSEGV). Mirrors ~DisplayBackendFbdev.
    // The pointer frame hook comes off first. Where it fronts the calibration
    // wrapper that hands the wrapper back, and uninstall only silences a device
    // whose read callback is the wrapper itself.
    pointer_frames_.restore_all();
    helix::uninstall_calibration_wrapper(pointer_, calibration_context_);
    if (vt_switch_) {
        // Lets a switch the kernel is waiting on go ahead, then returns the VT to
        // VT_AUTO. Touches only the terminal: LVGL may already be past saving.
        vt_switch_->shutdown(helix::VtTerminal::take_pending().release);
        // The display outlives this backend until lv_deinit(); its callback must not.
        if (display_ != nullptr && lv_is_initialized()) {
            lv_display_remove_event_cb_with_user_data(
                display_, &DisplayBackendDRM::on_flush_finish_after_vt, this);
        }
    }
    restore_console();
}

bool DisplayBackendDRM::is_available() const {
    if (!drm_libs_present()) {
        return false;
    }
    if (drm_device_.empty()) {
        spdlog::debug("[DRM Backend] No DRM device configured");
        return false;
    }

    struct stat st;

    if (stat(drm_device_.c_str(), &st) != 0) {
        spdlog::debug("[DRM Backend] DRM device {} not found", drm_device_);
        return false;
    }

    if (access(drm_device_.c_str(), R_OK | W_OK) != 0) {
        spdlog::debug(
            "[DRM Backend] DRM device {} not accessible (need R/W permissions, check video group)",
            drm_device_);
        return false;
    }

    return true;
}

DetectedResolution DisplayBackendDRM::detect_resolution() const {
    int fd = open(drm_device_.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        spdlog::debug("[DRM Backend] Cannot open {} for resolution detection: {}", drm_device_,
                      strerror(errno));
        return {};
    }

    drmModeRes* resources = drmModeGetResources(fd);
    if (!resources) {
        spdlog::debug("[DRM Backend] Failed to get DRM resources for resolution detection");
        close(fd);
        return {};
    }

    DetectedResolution result;

    // Find first connected connector and get its preferred mode
    for (int i = 0; i < resources->count_connectors && !result.valid; i++) {
        drmModeConnector* connector = drmModeGetConnector(fd, resources->connectors[i]);
        if (!connector) {
            continue;
        }

        if (connector->connection == DRM_MODE_CONNECTED && connector->count_modes > 0) {
            // Find preferred mode, or use first mode as fallback
            drmModeModeInfo* preferred = nullptr;
            for (int m = 0; m < connector->count_modes; m++) {
                if (connector->modes[m].type & DRM_MODE_TYPE_PREFERRED) {
                    preferred = &connector->modes[m];
                    break;
                }
            }

            drmModeModeInfo* mode = preferred ? preferred : &connector->modes[0];
            result.width = static_cast<int>(mode->hdisplay);
            result.height = static_cast<int>(mode->vdisplay);
            result.valid = true;

            spdlog::info("[DRM Backend] Detected resolution: {}x{} ({})", result.width,
                         result.height, mode->name);
        }

        drmModeFreeConnector(connector);
    }

    drmModeFreeResources(resources);
    close(fd);

    if (!result.valid) {
        spdlog::debug("[DRM Backend] No connected display found for resolution detection");
    }

    return result;
}

void DisplayBackendDRM::wait_frame_shown() {
    lv_linux_drm_wait_flip(display_);
}

namespace {

/// Refresh rate in millihertz from the mode's clock (kHz) and total size.
uint32_t mode_refresh_mhz(const drmModeModeInfo& m) {
    const uint64_t total = uint64_t{m.htotal} * m.vtotal;
    return total == 0 ? 0 : static_cast<uint32_t>(uint64_t{m.clock} * 1'000'000U / total);
}

} // namespace

lv_display_t* DisplayBackendDRM::create_display(int width, int height) {
    spdlog::debug("[DRM Backend] Creating DRM display on {}", drm_device_);

    // Enumerate the connected connector's modes so we can honor a
    // user-requested resolution via -s. Mirrors the pattern in
    // detect_resolution() above.
    std::vector<helix::DrmModeInfo> modes;
    int enum_fd = open(drm_device_.c_str(), O_RDWR | O_CLOEXEC);
    if (enum_fd >= 0) {
        drmModeRes* resources = drmModeGetResources(enum_fd);
        if (resources) {
            for (int i = 0; i < resources->count_connectors; i++) {
                drmModeConnector* connector =
                    drmModeGetConnector(enum_fd, resources->connectors[i]);
                if (!connector)
                    continue;
                if (connector->connection == DRM_MODE_CONNECTED) {
                    for (int m = 0; m < connector->count_modes; m++) {
                        const auto& mm = connector->modes[m];
                        modes.push_back({mm.hdisplay, mm.vdisplay, mm.vrefresh,
                                         (mm.type & DRM_MODE_TYPE_PREFERRED) != 0,
                                         mode_refresh_mhz(mm)});
                    }
                    drmModeFreeConnector(connector);
                    break; // first connected connector only
                }
                drmModeFreeConnector(connector);
            }
            drmModeFreeResources(resources);
        }
        close(enum_fd);
    }

    // Auto-downscale: if the preferred EDID mode exceeds 1920px on either
    // axis, pick the highest sub-1920 mode available. This handles phone-class
    // panels (e.g. 5.5" QHD 1440x2560) that would otherwise render with
    // unreadably small text. Skip if the user explicitly requested a resolution
    // via -s. See prestonbrown/helixscreen#773, #774.
    static constexpr uint32_t kHighDpiThreshold = 1920;
    int downscale_idx = size_was_explicit_
                            ? helix::DrmModeMatch::kNoMatch
                            : helix::find_best_downscale_mode(modes, kHighDpiThreshold);
    if (downscale_idx != helix::DrmModeMatch::kNoMatch) {
        int pref_idx = helix::find_preferred_mode_index(modes);
        const auto& native = modes[pref_idx];
        const auto& target = modes[downscale_idx];
        spdlog::info("[DRM Backend] Native resolution {}x{} exceeds {}px threshold, "
                     "selecting {}x{}@{} mode",
                     native.hdisplay, native.vdisplay, kHighDpiThreshold, target.hdisplay,
                     target.vdisplay, target.vrefresh);
        width = static_cast<int>(target.hdisplay);
        height = static_cast<int>(target.vdisplay);
    }

    // Decide which mode to use based on the user's request.
    uint32_t chosen_w = 0, chosen_h = 0;
    bool mismatch_warned = false;
    if (width > 0 && height > 0) {
        int match_idx = helix::find_matching_mode(modes, static_cast<uint32_t>(width),
                                                  static_cast<uint32_t>(height));
        if (match_idx != helix::DrmModeMatch::kNoMatch) {
            chosen_w = modes[match_idx].hdisplay;
            chosen_h = modes[match_idx].vdisplay;
            spdlog::info("[DRM Backend] Using requested mode {}x{}", chosen_w, chosen_h);
        } else if (size_was_explicit_ && !modes.empty()) {
            int pref = helix::find_preferred_mode_index(modes);
            if (pref != helix::DrmModeMatch::kNoMatch) {
                chosen_w = modes[pref].hdisplay;
                chosen_h = modes[pref].vdisplay;
            }
            spdlog::warn("[DRM Backend] Requested resolution {}x{} not available "
                         "on the connected display. Available modes:",
                         width, height);
            for (const auto& m : modes) {
                spdlog::warn("[DRM Backend]   {}x{}@{}{}", m.hdisplay, m.vdisplay, m.vrefresh,
                             m.is_preferred ? " (preferred)" : "");
            }
            spdlog::warn("[DRM Backend] Falling back to preferred mode {}x{}.", chosen_w, chosen_h);

            char toast_msg[160];
            snprintf(toast_msg, sizeof(toast_msg),
                     "Configured resolution %dx%d is unavailable on this display; "
                     "using %ux%u instead.",
                     width, height, chosen_w, chosen_h);
            helix::PendingStartupWarnings::instance().enqueue(
                helix::PendingStartupWarnings::Severity::WARNING, toast_msg);
            mismatch_warned = true;
        }
    }

    display_ = lv_linux_drm_create();
    if (display_ == nullptr) {
        spdlog::error("[DRM Backend] Failed to create DRM display");
        return nullptr;
    }

    // Apply the preferred-mode override BEFORE lv_linux_drm_set_file picks a mode.
    // lv_linux_drm_set_preferred_mode() lives in the dumb-buffer driver, which
    // compiles to nothing when the EGL driver is selected, so the override is
    // unavailable there and the connector's own preferred mode is what we get.
    if (chosen_w > 0 && chosen_h > 0) {
#if LV_LINUX_DRM_USE_EGL
        spdlog::warn("[DRM Backend] Ignoring {}x{} mode override: not supported on the EGL path",
                     chosen_w, chosen_h);
#else
        lv_linux_drm_set_preferred_mode(display_, chosen_w, chosen_h);
#endif
    }

    lv_result_t result = lv_linux_drm_set_file(display_, drm_device_.c_str(), -1);
    if (result != LV_RESULT_OK) {
        spdlog::error("[DRM Backend] Failed to initialize DRM on {}", drm_device_);
        lv_display_delete(display_); // NOLINT(helix-shutdown) init error path, not shutdown
        display_ = nullptr;
        return nullptr;
    }

#if LV_LINUX_DRM_USE_EGL
    // LVGL's 32bpp native format is XRGB8888 and it leaves the X byte at 0x00. The EGL path
    // uploads that buffer as GL_RGBA, so X arrives as alpha.
    // By default (HELIX_EGL_XRGB) the display stays XRGB8888 and the display shader presents
    // it with the X byte ignored, so nothing depends on LVGL maintaining it. It must ignore the
    // byte outright: on aarch64 LVGL's NEON blends into XRGB8888 write 0 there.
    // HELIX_EGL_XRGB=0 switches the display to ARGB8888. There the fragment shader multiplies
    // RGB by the alpha byte, so LVGL must maintain it as a real alpha or every pixel it did not
    // make fully opaque loses its colour. Same defect the AD5M hit through its LCD controller
    // (see DisplayBackendFbdev::create_display), reached here through a different consumer. An
    // XRGB8888 image or canvas drawn into the ARGB8888 display is copied byte for byte, so
    // its X byte arrives as alpha too.
    if (lv_display_get_color_format(display_) == LV_COLOR_FORMAT_XRGB8888) {
        if (helix::egl_xrgb_from_env()) {
            spdlog::info("[DRM Backend] Color format stays XRGB8888 on the EGL path, X byte "
                         "ignored (HELIX_EGL_XRGB)");
        } else {
            lv_display_set_color_format(display_, LV_COLOR_FORMAT_ARGB8888);
            spdlog::info("[DRM Backend] Color format XRGB8888 -> ARGB8888 for the EGL path "
                         "(HELIX_EGL_XRGB=0)");
        }
    }

    if (helix::apply_egl_vsync_from_env(
            [this](bool vsync) { lv_linux_drm_egl_set_vsync(display_, vsync); })) {
        spdlog::info("[DRM Backend] EGL presentation waits for each page flip (HELIX_EGL_VSYNC)");
    } else {
        spdlog::info(
            "[DRM Backend] EGL presentation does not wait for page flips (HELIX_EGL_VSYNC=0)");
    }

    switch (helix::apply_egl_switch_from_env("HELIX_EGL_PARTIAL_UPLOAD", [this] {
        return lv_linux_drm_egl_set_partial_upload(display_, true);
    })) {
    case helix::EglSwitch::On:
        spdlog::info("[DRM Backend] EGL uploads only the flushed areas (HELIX_EGL_PARTIAL_UPLOAD)");
        break;
    case helix::EglSwitch::Declined:
        spdlog::warn("[DRM Backend] The EGL driver refused HELIX_EGL_PARTIAL_UPLOAD (its own "
                     "warning above says why); uploading whole frames");
        break;
    case helix::EglSwitch::Off:
        spdlog::info("[DRM Backend] EGL uploads whole frames (HELIX_EGL_PARTIAL_UPLOAD=0)");
        break;
    }
#endif

    // Belt and suspenders: after LVGL sets up, check the actual resolution
    // it landed on. If it differs from what the user asked for and we
    // haven't already warned, enqueue a warning now.
    if (size_was_explicit_ && width > 0 && height > 0 && !mismatch_warned) {
        int32_t actual_w = lv_display_get_horizontal_resolution(display_);
        int32_t actual_h = lv_display_get_vertical_resolution(display_);
        if (actual_w != width || actual_h != height) {
            spdlog::warn("[DRM Backend] LVGL ended up at {}x{} despite requested {}x{}", actual_w,
                         actual_h, width, height);
            char toast_msg[160];
            snprintf(toast_msg, sizeof(toast_msg),
                     "Configured resolution %dx%d is unavailable on this display; "
                     "using %dx%d instead.",
                     width, height, actual_w, actual_h);
            helix::PendingStartupWarnings::instance().enqueue(
                helix::PendingStartupWarnings::Severity::WARNING, toast_msg);
        }
    }

    using_egl_ = (LV_LINUX_DRM_USE_EGL != 0);
    if (using_egl_) {
        spdlog::info("[DRM Backend] GPU-accelerated display active (EGL/OpenGL ES)");
    } else {
        spdlog::info("[DRM Backend] DRM display active (dumb buffers, CPU rendering)");
    }

    // Every VT call names this VT, so a later switch never redirects them.
    startup_vt_ = helix::foreground_vt();
    suppress_console();

    screen_width_ = lv_display_get_horizontal_resolution(display_);
    screen_height_ = lv_display_get_vertical_resolution(display_);
    const int shown = helix::find_matching_mode(modes, static_cast<uint32_t>(screen_width_),
                                                static_cast<uint32_t>(screen_height_));
    panel_refresh_mhz_ = shown != helix::DrmModeMatch::kNoMatch ? modes[shown].refresh_mhz : 0;
    apply_render_scale();
    panel_width_ = lv_display_get_horizontal_resolution(display_);
    panel_height_ = lv_display_get_vertical_resolution(display_);

    return display_;
}

void DisplayBackendDRM::apply_render_scale() {
    const float scale = requested_render_scale();
    if (scale <= 1.0f) {
        return;
    }
#if LV_LINUX_DRM_USE_EGL
    spdlog::warn("[DRM Backend] Render scale {:.2f} ignored: the EGL path draws at the mode's "
                 "size",
                 scale);
#else
    const int logical_w = helix_render_logical_size(screen_width_, scale);
    const int logical_h = helix_render_logical_size(screen_height_, scale);
    lv_linux_drm_set_render_scale(display_, logical_w, logical_h);
    const int display_w = lv_display_get_horizontal_resolution(display_);
    const int display_h = lv_display_get_vertical_resolution(display_);
    if (display_w == screen_width_ && display_h == screen_height_) {
        spdlog::warn("[DRM Backend] Render scale {:.2f} refused by the driver (its log says "
                     "why); drawing at {}x{}",
                     scale, screen_width_, screen_height_);
        return;
    }
    set_applied_render_scale(scale);
    spdlog::info("[DRM Backend] Render scale {:.2f}: LVGL draws {}x{}, upscaled to the {}x{} "
                 "mode on each frame",
                 scale, display_w, display_h, screen_width_, screen_height_);
#endif
}

void DisplayBackendDRM::request_full_upload() {
#if LV_LINUX_DRM_USE_EGL
    if (display_ != nullptr) {
        lv_linux_drm_egl_request_full_upload(display_);
    }
#endif
}

lv_indev_t* DisplayBackendDRM::create_input_pointer() {
    open_pointer_devices();
    return hook_pointer_devices(false);
}

lv_indev_t* DisplayBackendDRM::reopen_input_pointer() {
    if (pointer_ == nullptr) {
        // The calibration wrapper went with the deleted device, and so did its driver read.
        calibration_wrapper_installed_ = false;
        pointer_read_ = {};
        open_touch_device(true);
        if (pointer_ == nullptr) {
            return nullptr;
        }
        spdlog::info("[DRM Backend] Touch device reopened on {}", pointer_path_);
    }
    return hook_pointer_devices(true);
}

lv_indev_t* DisplayBackendDRM::hook_pointer_devices(bool reopening) {
    // Before any wrapper goes on, so a drain reads the driver alone.
    note_driver_read(pointer_read_, pointer_);
    note_driver_read(mouse_read_, mouse_);

    // The calibration wrapper places its affine on a panel-space sample, so it
    // has to sit beneath the pointer frame hook. Device opening installs it for a
    // discovered touch panel; every other path installs it here, a passthrough
    // until a valid calibration is set. A reopened device keeps the calibration
    // live when the old one dropped.
    if (pointer_ != nullptr && !calibration_wrapper_installed_) {
        if (reopening) {
            helix::reinstall_calibration_wrapper(pointer_, calibration_context_, calibration_,
                                                 panel_width_, panel_height_,
                                                 applied_render_scale());
        } else {
            helix::install_calibration_wrapper(pointer_, calibration_context_, calibration_,
                                               panel_width_, panel_height_, applied_render_scale());
        }
        calibration_wrapper_installed_ = true;
    }

    // LVGL rotates pointer input from the display's rotation, which the plane
    // path clears, so a touch panel's samples turn with the plane on the
    // device's own read instead. A relative pointer's position is already on
    // the picture, so it is never turned by either. Every device
    // open_pointer_devices() opens passes through here, whichever path found
    // it, and its kind comes from the device itself.
    if (pointer_ != nullptr) {
        if (const auto kind =
                pointer_frames_.install(pointer_, pointer_path_, pointer_is_evdev_, &pointer_)) {
            spdlog::debug(
                "[DRM Backend] Pointer frame hook installed on {} ({} device, plane at {}°)",
                pointer_path_, helix::input::pointer_kind_name(*kind), plane_rotation_degrees_);
        }
    }
    if (mouse_ != nullptr) {
        if (const auto kind = pointer_frames_.install(mouse_, mouse_path_, true, &mouse_)) {
            spdlog::info("[DRM Backend] Mouse frame hook installed on {} ({} device, plane at {}°)",
                         mouse_path_, helix::input::pointer_kind_name(*kind),
                         plane_rotation_degrees_);
        }
    }

    return pointer_;
}

void DisplayBackendDRM::open_pointer_devices() {
    if (!open_touch_device(false)) {
        open_mouse_device();
    }
    if (!pointer_ && !mouse_) {
        spdlog::error("[DRM Backend] Failed to create any input device");
    }
}

bool DisplayBackendDRM::open_touch_device(bool reopening) {
    // Reset per device: a reopen may land on another driver than the device it replaces.
    pointer_is_evdev_ = false;
    calibration_context_.raw_source = nullptr;
    // A reopen retries every second while the device is away; only its success is news.
    const auto announce = reopening ? spdlog::level::debug : spdlog::level::info;

    // Priority 1 and 2: HELIX_TOUCH_DEVICE (for debugging/testing), then the config file
    const helix::input::TouchDeviceOverride touch_override = helix::input::touch_device_override();
    const std::string& device_override = touch_override.path;
    if (!device_override.empty()) {
        spdlog::log(announce, "[DRM Backend] Using touch device from {}: {}", touch_override.source,
                    device_override);
    }

    // While a re-enumerating device is away its node is missing; trying to open
    // it would log a driver error every retry.
    if (reopening && !device_override.empty() &&
        !helix::input::find_touch_reopen_path(device_override)) {
        return true;
    }

    // If we have an explicit device, try it first
    if (!device_override.empty()) {
#if LV_USE_LIBINPUT
        if (use_libinput()) {
            pointer_ = lv_libinput_create(LV_INDEV_TYPE_POINTER, device_override.c_str());
        }
        if (pointer_ != nullptr) {
            pointer_path_ = device_override;
            spdlog::info("[DRM Backend] Libinput pointer device created on {}", device_override);
            return true;
        }
#endif
        // Try evdev as fallback for the specified device
        pointer_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, device_override.c_str());
        if (pointer_ != nullptr) {
            pointer_is_evdev_ = true;
            pointer_path_ = device_override;
            spdlog::info("[DRM Backend] Evdev pointer device created on {}", device_override);
            configure_touch_gestures(pointer_);
            return true;
        }
        spdlog::log(reopening ? spdlog::level::debug : spdlog::level::warn,
                    "[DRM Backend] Could not open specified touch device: {}", device_override);
    }

    // Priority 3: Auto-discover touch device
    spdlog::log(announce, "[DRM Backend] Auto-detecting touch/pointer device...");

    // libinput finds the touch device when the library is installed; the sysfs
    // scanner finds it otherwise. touch_path points into whichever owns it.
    const char* touch_path = nullptr;
    std::optional<helix::input::ScannedDevice> scanned_touch;
    if (use_libinput()) {
#if LV_USE_LIBINPUT
        // Prefer the evdev driver on the device libinput finds, for multi-touch
        // gesture recognition (pinch-to-zoom)
        char* found = lv_libinput_find_dev(LV_LIBINPUT_CAPABILITY_TOUCH, true);
        touch_path = found;
        if (found) {
            spdlog::info("[DRM Backend] Found touch device: {}", found);
            pointer_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, found);
            if (pointer_ != nullptr) {
                pointer_is_evdev_ = true;
                spdlog::info("[DRM Backend] Evdev touch device created on {} (multi-touch enabled)",
                             found);
                configure_touch_gestures(pointer_);
            } else {
                pointer_ = lv_libinput_create(LV_INDEV_TYPE_POINTER, found);
                if (pointer_ != nullptr) {
                    spdlog::info("[DRM Backend] Libinput touch device created on {}", found);
                } else {
                    spdlog::warn("[DRM Backend] Failed to create input device for: {}", found);
                }
            }
        }
#endif
    } else {
        scanned_touch = helix::input::find_touch_device();
        if (scanned_touch) {
            touch_path = scanned_touch->path.c_str();
            spdlog::info("[DRM Backend] Found touch device via evdev scan: {} ({})",
                         scanned_touch->path, scanned_touch->name);
            pointer_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, touch_path);
            if (pointer_ != nullptr) {
                pointer_is_evdev_ = true;
                spdlog::info("[DRM Backend] Evdev touch device created on {}", scanned_touch->path);
                configure_touch_gestures(pointer_);
            }
        }
    }

    // Touch calibration detection
    if (pointer_ && touch_path) {
        pointer_path_ = touch_path;
        // Parse event number from path like "/dev/input/event0"
        int event_num = -1;
        const char* event_pos = strstr(touch_path, "event");
        if (event_pos) {
            sscanf(event_pos, "event%d", &event_num);
        }

        if (event_num >= 0) {
            std::string dev_name = helix::input::get_input_device_name(event_num);
            std::string dev_phys = helix::input::get_input_device_phys(event_num);
            helix::AbsCapabilities abs_caps;
            bool has_abs = helix::input::get_input_touch_capabilities(event_num, &abs_caps);

            needs_calibration_ = helix::device_needs_calibration(dev_name, dev_phys, has_abs);
            supports_calibration_ = helix::device_supports_calibration(dev_name, has_abs);

            // Query the touch controller's ABS range and propagate it into LVGL's
            // internal calibration. This runs unconditionally (not gated on
            // needs_calibration_) because MT-only digitizers report zero range for
            // the legacy ABS_X/ABS_Y axes: without a usable range lv_evdev skips
            // scaling and raw 0..max coords flow unscaled (touch lands only
            // top-left). lv_evdev runs its own MT fallback on open
            // (lvgl-evdev-protocol-a.patch); this programs the range explicitly as
            // well. The fbdev backend applies the same fallback (#943, #986).
            struct input_absinfo abs_x = {}, abs_y = {};
            bool got_range = false;
            // Hoisted so the touch diagnostics below can record whether the
            // declared range came from the MT axes rather than ABS_X/ABS_Y.
            bool used_mt_fallback = false;
            // #943 diagnostics: did we actually install the coarse down-scale, and
            // was calibration forced because the queried ABS range was unusable /
            // mismatched? Used below to emit a loud signal when the scale is skipped
            // on a panel that needs it.
            bool coarse_scale_installed = false;
            bool needs_cal_forced_by_abs = false;
            if (has_abs && screen_width_ > 0 && screen_height_ > 0) {
                int fd = open(touch_path, O_RDONLY | O_NONBLOCK);
                if (fd >= 0) {
                    bool got_x = (ioctl(fd, EVIOCGABS(ABS_X), &abs_x) == 0);
                    bool got_y = (ioctl(fd, EVIOCGABS(ABS_Y), &abs_y) == 0);

                    // MT-only devices (Goodix gt9xxnew_ts, Qidi Q2) don't have legacy
                    // ABS_X/ABS_Y, or report them all-zero. Fall back to MT axes.
                    bool range_is_zero = got_x && got_y && abs_x.maximum == 0 && abs_y.maximum == 0;
                    if (!got_x || abs_x.maximum <= 0 || range_is_zero) {
                        used_mt_fallback = true;
                        got_x = (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) == 0);
                    }
                    if (!got_y || abs_y.maximum <= 0 || range_is_zero) {
                        used_mt_fallback = true;
                        got_y = (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) == 0);
                    }
                    close(fd);
                    got_range = got_x && got_y;

                    // When the fallback provided a valid range, push it into LVGL's
                    // internal calibration so coordinate mapping works even though
                    // EVIOCGABS(ABS_X) returned zeros.
                    // pointer_is_evdev_ gates the write: auto-discovery falls back
                    // to libinput when evdev cannot open the device, and
                    // lv_evdev_set_calibration() would reinterpret that driver's
                    // private data as an lv_evdev_t and write through it.
                    if (used_mt_fallback && got_range && abs_x.maximum > abs_x.minimum &&
                        pointer_is_evdev_) {
                        lv_evdev_set_calibration(pointer_, abs_x.minimum, abs_y.minimum,
                                                 abs_x.maximum, abs_y.maximum);
                        coarse_scale_installed = true;
                        spdlog::info("[DRM Backend] Applied MT axis range to LVGL calibration: "
                                     "X({}..{}) Y({}..{})",
                                     abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum);
                    }

                    if (got_range) {
                        spdlog::info(
                            "[DRM Backend] Touch ABS range: X({}..{}), Y({}..{}) — display: {}x{}",
                            abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum,
                            screen_width_, screen_height_);

                        if (!needs_calibration_ && abs_x.maximum <= 0 && abs_y.maximum <= 0) {
                            needs_calibration_ = true;
                            needs_cal_forced_by_abs = true;
                            spdlog::warn(
                                "[DRM Backend] ABS range is zero — panel needs affine calibration");
                        } else if (!needs_calibration_ &&
                                   helix::has_abs_display_mismatch(abs_x.maximum, abs_y.maximum,
                                                                   screen_width_, screen_height_)) {
                            needs_calibration_ = true;
                            needs_cal_forced_by_abs = true;
                            spdlog::warn("[DRM Backend] ABS range ({},{}) mismatches display "
                                         "({}x{}) — panel needs affine calibration",
                                         abs_x.maximum, abs_y.maximum, screen_width_,
                                         screen_height_);
                        }
                    }
                }
            }

            // #943 diagnostic: our explicit lv_evdev_set_calibration call is
            // skipped here (only the MT-fallback and env-override paths make
            // it), but the panel is known to mismatch the digitizer.
            // Coordinates still flow coarse-SCALED, not raw: lv_evdev performs
            // its own EVIOCGABS query on open (legacy ABS_X/Y first, then MT
            // fallback, lv_evdev.c), and this warning can only fire when that
            // same query returned a usable range here. The hazard is a
            // controller that over-reports its emitted range: taps compress
            // toward the top-left until calibrated, and the calibration
            // span-check logs the captured/target ratio. Keep it loud and
            // grep-able either way.
            bool abs_mismatch =
                got_range && helix::has_abs_display_mismatch(abs_x.maximum, abs_y.maximum,
                                                             screen_width_, screen_height_);
            // pointer_is_evdev_ keeps this honest: on a libinput pointer there is no
            // evdev scaling stage at all, so neither the wording below nor the
            // telemetry slug would describe what happened.
            if (pointer_is_evdev_ && !coarse_scale_installed &&
                (abs_mismatch || needs_cal_forced_by_abs)) {
                spdlog::warn(
                    "[DRM Backend] Coarse touch scale not explicitly installed "
                    "(lv_evdev_set_calibration skipped) but ABS range mismatches the display — "
                    "lv_evdev's own open-time EVIOCGABS applies the same scaling, so coordinates "
                    "flow coarse-scaled, not raw. If the controller over-reports its emitted "
                    "range (Qidi Q2, #943), taps compress toward the top-left until calibrated "
                    "(the calibration span-check logs the captured/target ratio). ABS X({}..{}) "
                    "Y({}..{}) vs display {}x{} [abs_mismatch={} needs_cal_forced={} got_range={}]",
                    abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum, screen_width_,
                    screen_height_, abs_mismatch, needs_cal_forced_by_abs, got_range);

                // Report a telemetry anomaly (rate-limited, best-effort). Stable slug
                // so occurrences can be aggregated across devices/boots. Routed
                // through the C bridge rather than TelemetryManager directly so
                // this object (which is force-linked into helix-splash /
                // helix-watchdog via --whole-archive) does not drag the telemetry
                // singleton into those pipeline-less binaries. See
                // helix_display_telemetry.h.
                helix_display_telemetry_error("display", "touch-coarse-scale-skipped",
                                              "drm_abs_mismatch_evdev_self_scaling");
            }

            // Touch axis / range overrides via environment, the same as the fbdev
            // backend (#943). These override the kernel-reported EVIOCGABS range,
            // which some controllers over-report: the digitizer advertises a wider
            // ABS range than it actually emits, so the auto-installed coarse scale
            // over-divides and taps collapse into a fraction of the panel (Qidi Q2
            // class: the "captured/target ratio < 1.0" symptom from the span-check
            // log). Setting the true emitted range here restores 1:1 mapping. To
            // invert an axis, swap min/max (e.g. MIN_Y=3200 MAX_Y=900).
            const char* swap_axes = std::getenv("HELIX_TOUCH_SWAP_AXES");
            if (helix::env_truthy(swap_axes)) {
                if (pointer_is_evdev_) {
                    spdlog::info("[DRM Backend] Touch axes swapped (HELIX_TOUCH_SWAP_AXES=1)");
                    lv_evdev_set_swap_axes(pointer_, true);
                } else {
                    spdlog::warn("[DRM Backend] HELIX_TOUCH_SWAP_AXES ignored - the pointer "
                                 "device is libinput, which has no evdev swap stage");
                }
            }

            const char* env_min_x = std::getenv("HELIX_TOUCH_MIN_X");
            const char* env_max_x = std::getenv("HELIX_TOUCH_MAX_X");
            const char* env_min_y = std::getenv("HELIX_TOUCH_MIN_Y");
            const char* env_max_y = std::getenv("HELIX_TOUCH_MAX_Y");
            if (env_min_x && env_max_x && env_min_y && env_max_y) {
                int min_x = std::atoi(env_min_x);
                int max_x = std::atoi(env_max_x);
                int min_y = std::atoi(env_min_y);
                int max_y = std::atoi(env_max_y);
                spdlog::info("[DRM Backend] Touch calibration range from env: X({}->{}) Y({}->{}) "
                             "(overrides kernel EVIOCGABS)",
                             min_x, max_x, min_y, max_y);
                if (pointer_is_evdev_) {
                    lv_evdev_set_calibration(pointer_, min_x, min_y, max_x, max_y);
                } else {
                    // Auto-discovery fell back to libinput; the lv_evdev_* setters
                    // would write through that driver's private data.
                    spdlog::warn("[DRM Backend] Touch range env override ignored - the pointer "
                                 "device is libinput, which has no evdev range stage");
                }
            }

            // Which ABS range wins, loudest first: an explicit environment
            // override, then the range a three-point calibration solved for, then
            // whatever the kernel (or the MT fallback above) declared. A device that
            // has never been calibrated has no stored range, so it runs on the
            // declared one (#1259, #1276).
            const bool env_range_override = env_min_x && env_max_x && env_min_y && env_max_y;
            const bool env_swap_override = swap_axes != nullptr;
            const helix::TouchRangeSettings stored_range =
                pointer_is_evdev_ ? helix::load_touch_range() : helix::TouchRangeSettings{};
            // Unknown under an environment range, so the stored one is not judged.
            const helix::TouchRangeSettings uncalibrated = helix::uncalibrated_touch_range(
                got_range && pointer_is_evdev_ && !env_range_override, abs_x.minimum, abs_x.maximum,
                abs_y.minimum, abs_y.maximum, helix::env_truthy(swap_axes), false, screen_width_,
                screen_height_);
            // Asked of the display, not of `/display/rotate`, and via the same
            // helper the calibration solver gates on - the key is only the
            // request, and it differs from the applied rotation both ways
            // (CLI/env rotation with no key; a failed DRM->fbdev rotation
            // fallback leaving the key set on an unrotated display). This runs
            // from create_input_pointer(), which DisplayManager calls after it
            // applies rotation, so the display is already at its final rotation.
            const int applied_rotation = display_rotation_degrees();
            const helix::TouchRangeSource range_source = helix::resolve_touch_range_source(
                env_range_override, stored_range, applied_rotation, uncalibrated);
            if (env_range_override) {
                spdlog::info("[DRM Backend] Touch range source: environment override{}",
                             stored_range.valid ? " (stored calibration range ignored)" : "");
            } else if (range_source == helix::TouchRangeSource::Stored) {
                if (!env_swap_override) {
                    lv_evdev_set_swap_axes(pointer_, stored_range.swap_axes);
                }
                lv_evdev_set_calibration(pointer_, stored_range.min_x, stored_range.min_y,
                                         stored_range.max_x, stored_range.max_y);
                spdlog::info("[DRM Backend] Touch range source: stored calibration "
                             "X({}..{}) Y({}..{}) swap={}{}",
                             stored_range.min_x, stored_range.max_x, stored_range.min_y,
                             stored_range.max_y, stored_range.swap_axes,
                             env_swap_override ? " (swap held by environment override)" : "");
            } else if (stored_range.valid && applied_rotation != 0) {
                spdlog::warn("[DRM Backend] Ignoring stored touch range on a"
                             " {}°-rotated display - not stamped as solved unrotated"
                             " (rotation={}), affine-only path applies",
                             applied_rotation, stored_range.capture_rotation);
            } else {
                spdlog::info("[DRM Backend] Touch range source: kernel/MT-declared ABS range");
            }

            calibration_ = helix::load_touch_calibration(uncalibrated);

            // An affine solved while MT-only digitizers got no evdev linear scaling
            // (#943) lives in unscaled coordinates. On a non-resistive panel whose
            // ABS range mismatches the display it fights the scaling applied above,
            // so it is dropped. The v17 to v18 config migration sets recheck_pending
            // for that; decide it here, where the device's resistive nature and live
            // ABS range are known.
            helix::Config* cfg = helix::Config::get_instance();
            bool recheck_pending = cfg->get<bool>("/input/calibration/recheck_pending", false);
            bool changed = false;
            if (recheck_pending) {
                bool is_resistive = helix::is_resistive_touchscreen_name(dev_name);
                bool abs_mismatch =
                    got_range && helix::has_abs_display_mismatch(abs_x.maximum, abs_y.maximum,
                                                                 screen_width_, screen_height_);
                if (helix::should_invalidate_legacy_calibration(recheck_pending, is_resistive,
                                                                abs_mismatch)) {
                    spdlog::info("[DRM Backend] Invalidating legacy pre-#943 affine "
                                 "calibration (non-resistive panel, ABS/display mismatch)");
                    calibration_.valid = false;
                    cfg->set<bool>("/input/calibration/valid", false);
                    changed = true;
                }
                // One-shot: clear the flag regardless of the decision above.
                cfg->set<bool>("/input/calibration/recheck_pending", false);
                changed = true;
            }
            if (changed) {
                cfg->save();
            }

            // needs_calibration_ stays a STABLE capability flag: "this panel uses
            // affine calibration". It must NOT be cleared just because a valid
            // calibration is already loaded — needs_touch_calibration() also gates the
            // manual Settings "Touch Calibration" button (visibility + click), so
            // clearing it leaves the button dead on any already-calibrated device
            // (prestonbrown/helixscreen#943, prestonbrown/helixscreen#986). The boot
            // wizard does NOT re-fire on calibrated devices because its own gate
            // (WizardTouchCalibrationStep) independently skips when
            // /input/calibration/valid is set — so the user can still re-calibrate on
            // demand without the wizard forcing itself every boot.

            spdlog::info("[DRM Backend] Touch device '{}' phys='{}' — calibration {}", dev_name,
                         dev_phys, needs_calibration_ ? "needed" : "not needed");

            // Give the calibration path a way back to the untouched digitizer
            // reading. The evdev stage clamps to the display, so a wrong declared
            // ABS range is already unrecoverable by the time the coordinate reaches
            // the affine (#1259, #1276). A shim rather than a direct call because
            // the wrapper translation unit is compiled on desktop, where lv_evdev
            // does not exist.
            if (pointer_is_evdev_) {
                lv_indev_t* raw_indev = pointer_;
                calibration_context_.raw_source = [raw_indev](int& x, int& y) {
                    return lv_evdev_get_last_raw(raw_indev, &x, &y);
                };
            }

            note_driver_read(pointer_read_, pointer_);

            // A reopened device keeps the calibration live when the old one dropped,
            // a capture's disabled affine included.
            if (reopening) {
                helix::reinstall_calibration_wrapper(pointer_, calibration_context_, calibration_,
                                                     panel_width_, panel_height_,
                                                     applied_render_scale());
            } else {
                helix::install_calibration_wrapper(pointer_, calibration_context_, calibration_,
                                                   panel_width_, panel_height_,
                                                   applied_render_scale());
            }
            calibration_wrapper_installed_ = true;

            // Record the pipeline exactly as programmed above, so a debug bundle
            // can put it beside what the digitizer actually emits. Nothing
            // downstream can re-derive it: lv_evdev scales against the declared
            // range and then clamps to the display, which is what makes a lying
            // declaration invisible from the coordinate alone (#1259, #1276).
            {
                helix::TouchPipelineInfo pipeline;
                pipeline.known = true;
                pipeline.device_name = dev_name;
                pipeline.device_path = touch_path;
                pipeline.driver = pointer_is_evdev_ ? "evdev" : "libinput";
                pipeline.declared_valid = got_range;
                pipeline.declared_mt_fallback = used_mt_fallback;
                pipeline.declared_min_x = abs_x.minimum;
                pipeline.declared_max_x = abs_x.maximum;
                pipeline.declared_min_y = abs_y.minimum;
                pipeline.declared_max_y = abs_y.maximum;
                pipeline.stored = stored_range;
                pipeline.uncalibrated = uncalibrated;
                pipeline.swap_axes = env_swap_override
                                         ? helix::env_truthy(swap_axes)
                                         : (range_source == helix::TouchRangeSource::Stored &&
                                            stored_range.swap_axes);
                if (!pointer_is_evdev_) {
                    // A libinput pointer has no evdev range stage at all, so
                    // neither a range nor a swap describes what happens to a
                    // coordinate here.
                    pipeline.source = helix::TouchRangeSource::None;
                    pipeline.configured_valid = false;
                    pipeline.swap_axes = false;
                } else if (env_range_override) {
                    pipeline.source = helix::TouchRangeSource::Environment;
                    pipeline.configured_valid = true;
                    pipeline.min_x = std::atoi(env_min_x);
                    pipeline.max_x = std::atoi(env_max_x);
                    pipeline.min_y = std::atoi(env_min_y);
                    pipeline.max_y = std::atoi(env_max_y);
                } else if (range_source == helix::TouchRangeSource::Stored) {
                    pipeline.source = helix::TouchRangeSource::Stored;
                    pipeline.configured_valid = true;
                    pipeline.min_x = stored_range.min_x;
                    pipeline.max_x = stored_range.max_x;
                    pipeline.min_y = stored_range.min_y;
                    pipeline.max_y = stored_range.max_y;
                } else {
                    // lv_evdev runs its own EVIOCGABS on open, so the effective
                    // range is the declared one. When our query failed we do not
                    // know what it settled on, and configured_valid stays false
                    // rather than guessing.
                    pipeline.source = helix::TouchRangeSource::Declared;
                    pipeline.configured_valid = got_range;
                    pipeline.min_x = abs_x.minimum;
                    pipeline.max_x = abs_x.maximum;
                    pipeline.min_y = abs_y.minimum;
                    pipeline.max_y = abs_y.maximum;
                }
                helix::set_touch_pipeline_info(pipeline);
            }
        }
    }

    // A reopen waits for a real touch panel: the fallbacks below would settle
    // on whatever pointer or event node exists and stop the retry.
    if (reopening) {
        return false;
    }

    // If no touch was found, try pointer devices
#if LV_USE_LIBINPUT
    if (!pointer_ && use_libinput()) {
        // Try pointer devices via libinput (mouse, trackpad)
        // Don't free pointer_path — points into LVGL's internal devices[] array
        char* pointer_path = lv_libinput_find_dev(LV_LIBINPUT_CAPABILITY_POINTER, false);
        if (pointer_path) {
            spdlog::info("[DRM Backend] Found pointer device: {}", pointer_path);
            pointer_ = lv_libinput_create(LV_INDEV_TYPE_POINTER, pointer_path);
            if (pointer_ != nullptr) {
                pointer_path_ = pointer_path;
                spdlog::info("[DRM Backend] Libinput pointer device created on {}", pointer_path);
            } else {
                spdlog::warn("[DRM Backend] Failed to create libinput device for: {}",
                             pointer_path);
            }
        }
    }
#endif

    // No guess at a bare event node: the first one is often a power key or a
    // GPIO button, and holding it as the pointer hides a touch panel that
    // enumerates later. DisplayManager waits for the panel instead.
    if (!pointer_) {
        spdlog::warn("[DRM Backend] No touch device found");
    }
    return false;
}

void DisplayBackendDRM::open_mouse_device() {
    // Mouse detection (independent of touch)
    // A USB HID mouse can coexist with the touchscreen as a separate input device.
    std::string mouse_override;
    const char* env_mouse = std::getenv("HELIX_MOUSE_DEVICE");
    if (env_mouse && env_mouse[0] != '\0') {
        mouse_override = env_mouse;
        spdlog::info("[DRM Backend] Using mouse device from HELIX_MOUSE_DEVICE: {}",
                     mouse_override);
    }

    if (!mouse_override.empty()) {
        mouse_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, mouse_override.c_str());
        if (mouse_) {
            mouse_path_ = mouse_override;
            spdlog::info("[DRM Backend] Mouse created on {} (env override)", mouse_override);
        } else {
            spdlog::warn("[DRM Backend] Could not open specified mouse device: {}", mouse_override);
        }
    }

    if (!mouse_) {
        // Use sysfs evdev scanning — libinput's POINTER capability is too broad
        // (matches HDMI CEC devices like vc4-hdmi which report REL_X/REL_Y but
        // are not mice). The sysfs scanner checks REL_X+REL_Y+BTN_LEFT and
        // excludes touchscreens (ABS_X+ABS_Y).
        auto mouse_dev = helix::input::find_mouse_device();
        if (mouse_dev) {
            mouse_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, mouse_dev->path.c_str());
            if (mouse_) {
                mouse_path_ = mouse_dev->path;
                spdlog::info("[DRM Backend] Mouse created on {} via evdev ({})", mouse_dev->path,
                             mouse_dev->name);
            } else {
                spdlog::warn("[DRM Backend] Failed to create evdev mouse on {}", mouse_dev->path);
            }
        }
    }

    // Set up a cursor for the mouse so it is visible on screen
    if (mouse_) {
        lv_obj_t* cursor_obj = lv_obj_create(lv_screen_active());
        lv_obj_set_size(cursor_obj, 12, 12);
        lv_obj_set_style_radius(cursor_obj, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(cursor_obj, lv_color_white(), 0);
        lv_obj_set_style_bg_opa(cursor_obj, LV_OPA_80, 0);
        lv_obj_set_style_border_width(cursor_obj, 1, 0);
        lv_obj_set_style_border_color(cursor_obj, lv_color_black(), 0);
        lv_obj_set_clickable(cursor_obj, false);
        lv_indev_set_cursor(mouse_, cursor_obj);
        spdlog::info("[DRM Backend] Mouse cursor enabled");
    }
}

lv_indev_t* DisplayBackendDRM::create_input_keyboard() {
    keyboard_ = open_keyboard_device();
    note_driver_read(keyboard_read_, keyboard_);
    return keyboard_;
}

lv_indev_t* DisplayBackendDRM::open_keyboard_device() {
    // Priority 1: Environment variable override
    const char* env_device = std::getenv("HELIX_KEYBOARD_DEVICE");
    if (env_device && env_device[0] != '\0') {
#if LV_USE_LIBINPUT
        if (use_libinput()) {
            keyboard_ = lv_libinput_create(LV_INDEV_TYPE_KEYPAD, env_device);
        }
        if (keyboard_) {
            spdlog::info("[DRM Backend] Keyboard created on {} (env override)", env_device);
            return keyboard_;
        }
#endif
        // Try evdev fallback
        keyboard_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_KEYPAD, env_device);
        if (keyboard_) {
            spdlog::info("[DRM Backend] Evdev keyboard created on {} (env override)", env_device);
            return keyboard_;
        }
        spdlog::warn("[DRM Backend] Could not open specified keyboard device: {}", env_device);
    }

    // Priority 2: sysfs evdev scanning (bypasses libinput which has heap
    // corruption bugs in _reset_scanned_devices — see issue #648)
    auto kb_dev = helix::input::find_keyboard_device();
    if (kb_dev) {
        keyboard_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_KEYPAD, kb_dev->path.c_str());
        if (keyboard_) {
            spdlog::info("[DRM Backend] Keyboard created on {} via evdev ({})", kb_dev->path,
                         kb_dev->name);
            return keyboard_;
        }
        spdlog::warn("[DRM Backend] Failed to create evdev keyboard on {}", kb_dev->path);
    }

    spdlog::debug("[DRM Backend] No keyboard device found");
    return nullptr;
}

void DisplayBackendDRM::set_display_rotation(lv_display_t* disp, lv_display_rotation_t rot,
                                             int phys_w, int phys_h) {
    (void)phys_w;
    (void)phys_h;

    if (disp == nullptr) {
        spdlog::warn("[DRM Backend] Cannot set rotation — display not created");
        return;
    }

    // Map LVGL rotation enum to DRM plane rotation constants
    uint64_t drm_rot = DRM_MODE_ROTATE_0;
    switch (rot) {
    case LV_DISPLAY_ROTATION_0:
        drm_rot = DRM_MODE_ROTATE_0;
        break;
    case LV_DISPLAY_ROTATION_90:
        drm_rot = DRM_MODE_ROTATE_90;
        break;
    case LV_DISPLAY_ROTATION_180:
        drm_rot = DRM_MODE_ROTATE_180;
        break;
    case LV_DISPLAY_ROTATION_270:
        drm_rot = DRM_MODE_ROTATE_270;
        break;
    }

    // Plane capabilities are queried and the cheapest available strategy chosen.
    // EGL rotates the completed display texture in its OpenGL ES presentation
    // pass, so it does not need the plane's rotation property (the plane entry
    // points compile only under the dumb-buffer driver).
    constexpr bool kEglPresentation = LV_LINUX_DRM_USE_EGL != 0;
#if LV_LINUX_DRM_USE_EGL
    const uint64_t supported_mask = 0;
#else
    const uint64_t supported_mask = lv_linux_drm_get_plane_rotation_mask(disp);
#endif
    auto strategy = choose_drm_rotation_strategy(drm_rot, supported_mask, kEglPresentation);

    if (drm_rotation_needs_full_render(strategy)) {
        lv_display_set_render_mode(disp, LV_DISPLAY_RENDER_MODE_FULL);
    }

    if (lvgl_rotation_action_for(strategy) == LvglRotationAction::CLEAR_TO_ZERO) {
        lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);
#if LV_DRAW_TRANSFORM_USE_MATRIX
        lv_display_set_matrix_rotation(disp, false);
#endif
    } else {
        lv_display_set_rotation(disp, rot);
    }

    // Only the plane path leaves a non-zero angle here: on every other path
    // (GPU included) LVGL carries the rotation and transforms pointer input itself.
    plane_rotation_degrees_ = 0;
    if (strategy == DrmRotationStrategy::HARDWARE) {
#if !LV_LINUX_DRM_USE_EGL
        lv_linux_drm_set_rotation(disp, drm_rot);
        plane_rotation_degrees_ = static_cast<int>(rot) * 90;
        // Touch turns in the panel LVGL lays out on, which a render scale shrinks.
        const bool scaled = applied_render_scale() > 1.0f;
        panel_w_ = helix::touch_panel_extent(scaled, panel_width_, phys_w);
        panel_h_ = helix::touch_panel_extent(scaled, panel_height_, phys_h);
        spdlog::info("[DRM Backend] Plane rotation {}° (LVGL left unrotated, touch follows)",
                     plane_rotation_degrees_);
#endif
    } else if (strategy == DrmRotationStrategy::GPU) {
        spdlog::info("[DRM Backend] GPU presentation rotation {}° (OpenGL ES)",
                     static_cast<int>(rot) * 90);
    } else if (strategy == DrmRotationStrategy::SOFTWARE) {
        spdlog::info("[DRM Backend] Software rotation {}° (plane supports 0x{:X})",
                     static_cast<int>(rot) * 90, supported_mask);
    } else {
        spdlog::debug("[DRM Backend] No rotation needed");
    }
    pointer_frames_.set_plane_rotation(plane_rotation_degrees_, panel_w_, panel_h_);
}

int DisplayBackendDRM::applied_rotation_degrees(lv_display_t* disp) const {
    if (plane_rotation_degrees_ != 0) {
        return plane_rotation_degrees_;
    }
    return DisplayBackend::applied_rotation_degrees(disp);
}

bool DisplayBackendDRM::supports_hardware_rotation(lv_display_rotation_t rot) const {
    if (rot == LV_DISPLAY_ROTATION_0) {
        return true;
    }

    uint64_t drm_rot = DRM_MODE_ROTATE_0;
    switch (rot) {
    case LV_DISPLAY_ROTATION_90:
        drm_rot = DRM_MODE_ROTATE_90;
        break;
    case LV_DISPLAY_ROTATION_180:
        drm_rot = DRM_MODE_ROTATE_180;
        break;
    case LV_DISPLAY_ROTATION_270:
        drm_rot = DRM_MODE_ROTATE_270;
        break;
    default:
        return true;
    }

#if LV_LINUX_DRM_USE_EGL
    return choose_drm_rotation_strategy(drm_rot, 0, true) == DrmRotationStrategy::GPU;
#else
    if (!plane_may_own_rotation() || display_ == nullptr) {
        return false;
    }
    const uint64_t supported_mask =
        lv_linux_drm_get_plane_rotation_mask(const_cast<lv_display_t*>(display_));
    return choose_drm_rotation_strategy(drm_rot, supported_mask) == DrmRotationStrategy::HARDWARE;
#endif
}

bool DisplayBackendDRM::clear_framebuffer(uint32_t color) {
    // For DRM, we can try to clear via /dev/fb0 if it exists (legacy fbdev emulation)
    // Many DRM systems provide /dev/fb0 as a compatibility layer
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) {
        spdlog::debug("[DRM Backend] Cannot open /dev/fb0 for clearing (DRM-only system)");
        return false;
    }

    struct fb_var_screeninfo vinfo;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
        spdlog::warn("[DRM Backend] Cannot get vscreeninfo from /dev/fb0");
        close(fd);
        return false;
    }

    struct fb_fix_screeninfo finfo;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        spdlog::warn("[DRM Backend] Cannot get fscreeninfo from /dev/fb0");
        close(fd);
        return false;
    }

    size_t screensize = finfo.smem_len;

    void* fbp = mmap(nullptr, screensize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fbp == MAP_FAILED) {
        spdlog::warn("[DRM Backend] Cannot mmap /dev/fb0 for clearing");
        close(fd);
        return false;
    }

    helix::fill_framebuffer(fbp, screensize,
                            helix::framebuffer_fill_bpp(vinfo.xres, finfo.line_length), color);

    spdlog::debug("[DRM Backend] Cleared framebuffer via /dev/fb0 to 0x{:08X}", color);

    munmap(fbp, screensize);
    close(fd);
    return true;
}

// Real panel power-off via DRM connector DPMS (#1049)

bool DisplayBackendDRM::set_connector_dpms(bool on) {
    if (!display_) {
        spdlog::debug("[DRM Backend] DPMS: no display");
        return false;
    }
    if (!owns_screen()) {
        spdlog::debug("[DRM Backend] DPMS: another VT owns the screen");
        return false;
    }

    // Use the DRM master fd LVGL already owns. DPMS modesetting requires DRM
    // master; LVGL acquired it via drmSetMaster() when it set up the display.
    // Opening a second (non-master) fd here would be rejected for modesetting.
    int fd = lv_linux_drm_get_fd(display_);
    if (fd < 0) {
        spdlog::warn("[DRM Backend] DPMS: could not obtain DRM master fd from LVGL");
        return false;
    }

    drmModeRes* resources = drmModeGetResources(fd);
    if (!resources) {
        spdlog::warn("[DRM Backend] DPMS: drmModeGetResources failed: {}", strerror(errno));
        return false;
    }

    bool applied = false;
    for (int i = 0; i < resources->count_connectors && !applied; i++) {
        drmModeConnector* connector = drmModeGetConnector(fd, resources->connectors[i]);
        if (!connector) {
            continue;
        }

        if (connector->connection == DRM_MODE_CONNECTED) {
            // Find this connector's "DPMS" property id by enumerating its props.
            drmModePropertyPtr dpms_prop = nullptr;
            uint32_t dpms_prop_id = 0;
            for (int p = 0; p < connector->count_props; p++) {
                drmModePropertyPtr prop = drmModeGetProperty(fd, connector->props[p]);
                if (!prop) {
                    continue;
                }
                if (strcmp(prop->name, "DPMS") == 0) {
                    dpms_prop = prop;
                    dpms_prop_id = prop->prop_id;
                    break;
                }
                drmModeFreeProperty(prop);
            }

            if (dpms_prop_id != 0) {
                uint64_t value = on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF;
                int rc =
                    drmModeConnectorSetProperty(fd, connector->connector_id, dpms_prop_id, value);
                if (rc == 0) {
                    applied = true;
                    spdlog::info("[DRM Backend] Connector {} DPMS set to {}",
                                 connector->connector_id, on ? "ON" : "OFF");
                } else {
                    spdlog::warn("[DRM Backend] DPMS set on connector {} failed: {}",
                                 connector->connector_id, strerror(errno));
                }
            } else {
                spdlog::warn("[DRM Backend] Connected connector {} has no DPMS property",
                             connector->connector_id);
            }

            if (dpms_prop) {
                drmModeFreeProperty(dpms_prop);
            }
        }

        drmModeFreeConnector(connector);
    }

    drmModeFreeResources(resources);
    return applied;
}

bool DisplayBackendDRM::supports_power_off() const {
    // Capable when we hold a DRM master fd (we render via LVGL's DRM driver, which
    // is master). DisplayManager only consults this when there is no hardware
    // backlight blank; if it returns false the software overlay remains the
    // fallback. We can't cheaply pre-check the DPMS property here (const, and it
    // requires enumerating connectors), so report capable whenever the master fd
    // exists; power_off() returns false and falls back to overlay if DPMS is
    // actually absent.
    return display_ != nullptr && lv_linux_drm_get_fd(display_) >= 0;
}

bool DisplayBackendDRM::power_off() {
    return set_connector_dpms(false);
}

bool DisplayBackendDRM::power_on() {
    // Must run BEFORE the post-wake lv_refr_now() so the panel is live when LVGL
    // paints — same #303 ordering as the fbdev unblank path. DisplayManager
    // guarantees this by calling power_on() before lv_refr_now().
    return set_connector_dpms(true);
}

/**
 * @brief Check if fbcon is actively bound to a framebuffer vtconsole.
 *
 * On kernel 6.x, sun4i-drm (and other DRM drivers) register DRM fbdev
 * emulation via drm_fbdev_dma_setup(), causing fbcon to paint the text
 * console over DRM/EGL output.  On older kernels (5.x) the DRM driver
 * doesn't register fbdev emulation, so fbcon isn't an issue and calling
 * KD_GRAPHICS actually blanks the display.
 *
 * We detect this by checking /sys/class/vtconsole/vtcon* — if a "frame
 * buffer" vtconsole exists and is bound, fbcon is active and we need to
 * suppress it.
 */
static bool is_fbcon_bound() {
    DIR* dir = opendir("/sys/class/vtconsole");
    if (!dir) {
        return false;
    }

    bool found = false;
    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (strncmp(entry->d_name, "vtcon", 5) != 0) {
            continue;
        }

        // Check if this vtconsole is a framebuffer type
        std::string name_path = std::string("/sys/class/vtconsole/") + entry->d_name + "/name";
        std::string bind_path = std::string("/sys/class/vtconsole/") + entry->d_name + "/bind";

        // Read name — look for "frame buffer"
        int name_fd = open(name_path.c_str(), O_RDONLY);
        if (name_fd < 0) {
            continue;
        }
        char name_buf[128] = {};
        auto nr = read(name_fd, name_buf, sizeof(name_buf) - 1);
        close(name_fd);
        if (nr <= 0 || strstr(name_buf, "frame buffer") == nullptr) {
            continue;
        }

        // Check if it's bound (bind == "1\n" or "Y\n")
        int bind_fd = open(bind_path.c_str(), O_RDONLY);
        if (bind_fd < 0) {
            continue;
        }
        char bind_buf[8] = {};
        auto br = read(bind_fd, bind_buf, sizeof(bind_buf) - 1);
        close(bind_fd);
        if (br > 0 && (bind_buf[0] == '1' || bind_buf[0] == 'Y')) {
            found = true;
            spdlog::debug("[DRM Backend] fbcon bound on {}", entry->d_name);
            break;
        }
    }

    closedir(dir);
    return found;
}

void DisplayBackendDRM::suppress_console() {
    // Only suppress if fbcon is actively bound to a framebuffer vtconsole.
    // On kernel 5.x the old sun4i driver doesn't register DRM fbdev emulation,
    // so fbcon isn't painting over us.  Calling KD_GRAPHICS on those kernels
    // blanks the display entirely.  On kernel 6.x, DRM fbdev emulation causes
    // fbcon to bind and paint the text console over DRM/EGL output.
    if (!is_fbcon_bound()) {
        spdlog::info("[DRM Backend] fbcon not bound — skipping console suppression");
        return;
    }

    // Switch the VT to KD_GRAPHICS mode so the kernel stops rendering console
    // text on the framebuffer.  Standard approach used by X11, Weston, SDL2.
    //
    // Use O_WRONLY: under systemd with SupplementaryGroups=tty, the tty group
    // only has write permission (crw--w----). O_RDWR fails with EACCES.
    std::vector<std::string> tty_paths;
    if (startup_vt_ > 0) {
        tty_paths.push_back(helix::vt_device_path(startup_vt_));
    }
    for (const char* fallback : {"/dev/tty0", "/dev/tty1", "/dev/tty"}) {
        tty_paths.emplace_back(fallback);
    }

    for (const std::string& path : tty_paths) {
        tty_fd_ = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (tty_fd_ >= 0) {
            if (ioctl(tty_fd_, KDSETMODE, KD_GRAPHICS) == 0) {
                spdlog::debug("[DRM Backend] Console suppressed via KDSETMODE KD_GRAPHICS on {}",
                              path);
                helix::publish_graphics_console_fd(tty_fd_);
                return;
            }
            spdlog::debug("[DRM Backend] KDSETMODE failed on {}: {}", path, strerror(errno));
            close(tty_fd_);
            tty_fd_ = -1;
        }
    }

    spdlog::debug("[DRM Backend] Could not suppress console — kernel messages may bleed through");
}

void DisplayBackendDRM::restore_console() {
    if (tty_fd_ >= 0) {
        helix::publish_graphics_console_fd(-1);
        if (ioctl(tty_fd_, KDSETMODE, KD_TEXT) != 0) {
            spdlog::warn("[DRM Backend] KDSETMODE KD_TEXT failed: {}", strerror(errno));
        }
        close(tty_fd_);
        tty_fd_ = -1;
        spdlog::debug("[DRM Backend] Console restored to KD_TEXT mode");
    }
}

bool DisplayBackendDRM::set_calibration(const helix::TouchCalibration& cal) {
    if (!helix::is_calibration_valid(cal)) {
        spdlog::warn("[DRM Backend] Invalid calibration rejected");
        return false;
    }

    calibration_ = cal;
    // Update the owned context directly — calibrated_read_cb reads this same
    // member. Never round-trip through lv_indev_get_user_data(pointer_): that
    // slot can be stale or corrupted (it has held XML string bytes), and writing
    // cal through a non-null garbage pointer faults.
    calibration_context_.calibration = cal;

    // Never installs the wrapper: installing it now would put it above the
    // pointer frame hook. create_input_pointer() installs it beneath the hook, and a
    // calibration set before any pointer exists reaches it through calibration_.
    spdlog::info("[DRM Backend] Calibration updated: a={:.4f} b={:.4f} c={:.4f} d={:.4f} "
                 "e={:.4f} f={:.4f}",
                 cal.a, cal.b, cal.c, cal.d, cal.e, cal.f);

    return true;
}

void DisplayBackendDRM::disable_affine_calibration() {
    // Operate on the owned member, not lv_indev_get_user_data(pointer_): the
    // indev's user_data can be stale/corrupted and slip past an "if (ctx)" guard
    // as a non-null garbage pointer, faulting on the write.
    calibration_context_.calibration.valid = false;
    spdlog::debug("[DRM Backend] Affine calibration disabled for recalibration");
}

void DisplayBackendDRM::enable_affine_calibration() {
    calibration_context_.calibration = calibration_;
    spdlog::debug("[DRM Backend] Affine calibration re-enabled (valid={})", calibration_.valid);
}

bool DisplayBackendDRM::apply_touch_range(bool swap_axes, int min_x, int min_y, int max_x,
                                          int max_y, helix::TouchRangeSource source) {
    if (!pointer_ || !pointer_is_evdev_) {
        return false;
    }
    if (min_x == max_x || min_y == max_y) {
        // lv_evdev skips the scale when min == max but still clamps, collapsing
        // every coordinate onto one pixel. Never install that.
        spdlog::warn("[DRM Backend] Refusing degenerate touch range X({}..{}) Y({}..{})", min_x,
                     max_x, min_y, max_y);
        return false;
    }
    lv_evdev_set_swap_axes(pointer_, swap_axes);
    lv_evdev_set_calibration(pointer_, min_x, min_y, max_x, max_y);
    helix::set_touch_configured_range(swap_axes, min_x, min_y, max_x, max_y, source);
    spdlog::info("[DRM Backend] Touch range re-programmed: swap={} X({}..{}) Y({}..{})", swap_axes,
                 min_x, max_x, min_y, max_y);
    return true;
}

void DisplayBackendDRM::clear_calibration() {
    // Both slots, so enable_affine_calibration() cannot bring the old matrix
    // back. Operates on owned members for the same reason set_calibration does.
    calibration_ = helix::TouchCalibration{};
    calibration_context_.calibration = calibration_;
    spdlog::info("[DRM Backend] Stored calibration cleared — device is uncalibrated");
}

// VT switching (#955)

namespace helix {
namespace {

/// VtSwitchOps over the VT terminal and the backend's display half.
class DrmVtSwitchOps final : public VtSwitchOps {
  public:
    struct Display {
        std::function<void()> suspend;
        std::function<bool()> drop_master;
        std::function<bool()> set_master;
        std::function<void()> resume;
    };

    DrmVtSwitchOps(VtTerminal& terminal, VtTerminal::WakeFn wake, Display display)
        : terminal_(terminal), wake_(wake), display_(std::move(display)) {}

    bool enter_process_mode() override {
        return terminal_.enter_process_mode(wake_);
    }
    void restore_auto_mode() override {
        terminal_.restore_auto_mode();
    }
    void allow_release() override {
        terminal_.allow_release();
    }
    void ack_acquire() override {
        terminal_.ack_acquire();
    }
    void suspend_display() override {
        display_.suspend();
    }
    bool drop_master() override {
        return display_.drop_master();
    }
    bool set_master() override {
        return display_.set_master();
    }
    void resume_display() override {
        display_.resume();
    }

  private:
    VtTerminal& terminal_;
    VtTerminal::WakeFn wake_;
    Display display_;
};

} // namespace
} // namespace helix

namespace {

constexpr int kMaxDrainReads = 512;

bool indev_is_live(const lv_indev_t* indev) {
    for (lv_indev_t* i = lv_indev_get_next(nullptr); i != nullptr; i = lv_indev_get_next(i)) {
        if (i == indev) {
            return true;
        }
    }
    return false;
}

// Milliseconds since start, with a fraction: a flip wait is often under 1 ms.
double elapsed_ms(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}

} // namespace

void DisplayBackendDRM::enable_vt_switching(void (*wake)() noexcept) {
    if (vt_switch_ || display_ == nullptr) {
        return;
    }
    auto terminal = std::make_unique<helix::VtTerminal>();
    if (!terminal->open(startup_vt_)) {
        return;
    }
    vt_terminal_ = std::move(terminal);
    vt_ops_ = std::make_unique<helix::DrmVtSwitchOps>(
        *vt_terminal_, wake,
        helix::DrmVtSwitchOps::Display{
            [this] { suspend_for_vt_switch(); }, [this] { return drop_drm_master(); },
            [this] { return set_drm_master(); }, [this] { resume_after_vt_switch(); }});
    vt_switch_ = std::make_unique<helix::VtSwitchController>(*vt_ops_);
    vt_switch_->start();
    lv_display_add_event_cb(display_, &DisplayBackendDRM::on_flush_finish_after_vt,
                            LV_EVENT_FLUSH_FINISH, this);
}

void DisplayBackendDRM::on_flush_finish_after_vt(lv_event_t* e) {
    auto* self = static_cast<DisplayBackendDRM*>(lv_event_get_user_data(e));
    // The frame's last area is the flush that commits or flips it to the panel.
    if (!self->vt_first_frame_pending_ || !lv_display_flush_is_last(self->display_)) {
        return;
    }
    self->vt_first_frame_pending_ = false;
    spdlog::info("[VtSwitch] Acquire: first frame sent to the panel {:.1f} ms after resume",
                 elapsed_ms(self->vt_resumed_at_));
}

helix::VtTransition DisplayBackendDRM::service_vt_switch() {
    if (!vt_switch_) {
        return helix::VtTransition::None;
    }
    const helix::VtTerminal::Pending pending = helix::VtTerminal::take_pending();
    return vt_switch_->service(pending.release, pending.acquire);
}

void DisplayBackendDRM::note_driver_read(DriverRead& slot, lv_indev_t* indev) {
    // A device already noted keeps its first callback: by now a wrapper may sit on top.
    if (indev == nullptr || slot.indev == indev) {
        return;
    }
    slot.indev = indev;
    slot.read = lv_indev_get_read_cb(indev);
}

void DisplayBackendDRM::drain_driver_read(const DriverRead& slot, const lv_indev_t* current) {
    if (slot.indev == nullptr || slot.read == nullptr || slot.indev != current ||
        !indev_is_live(slot.indev)) {
        return;
    }
    // evdev empties its fd in one read; libinput hands back one queued event per read.
    for (int i = 0; i < kMaxDrainReads; ++i) {
        lv_indev_data_t data{};
        slot.read(slot.indev, &data);
        if (!data.continue_reading) {
            break;
        }
    }
}

void DisplayBackendDRM::suspend_for_vt_switch() {
    // Draw what is already invalid while master is still ours, then take no more.
    auto start = std::chrono::steady_clock::now();
    lv_display_enable_invalidation(display_, false);
    lv_refr_now(display_);
    spdlog::info("[VtSwitch] Release: rendering stopped in {:.1f} ms", elapsed_ms(start));
    start = std::chrono::steady_clock::now();
    lv_linux_drm_wait_flip(display_);
    spdlog::info("[VtSwitch] Release: page flip settled in {:.1f} ms", elapsed_ms(start));
    // Key presses on the console reach these devices too; they must not reach the UI.
    vt_disabled_indevs_.clear();
    for (lv_indev_t* i = lv_indev_get_next(nullptr); i != nullptr; i = lv_indev_get_next(i)) {
        if (lv_indev_get_display(i) == display_ && i->enabled != 0) {
            lv_indev_reset(i, nullptr);
            lv_indev_enable(i, false);
            vt_disabled_indevs_.push_back(i);
        }
    }
}

void DisplayBackendDRM::resume_after_vt_switch() {
    const auto start = std::chrono::steady_clock::now();
    vt_resumed_at_ = start;
    vt_first_frame_pending_ = true;
    lv_linux_drm_request_modeset(display_);
    drain_driver_read(pointer_read_, pointer_);
    drain_driver_read(mouse_read_, mouse_);
    drain_driver_read(keyboard_read_, keyboard_);
    for (lv_indev_t* i : vt_disabled_indevs_) {
        if (indev_is_live(i)) {
            lv_indev_reset(i, nullptr);
            lv_indev_enable(i, true);
        }
    }
    vt_disabled_indevs_.clear();

    lv_display_enable_invalidation(display_, true);
    lv_obj_invalidate(lv_display_get_screen_active(display_));
    request_full_upload();
    spdlog::info("[VtSwitch] Acquire: modeset and full redraw requested in {:.1f} ms",
                 elapsed_ms(start));
}

bool DisplayBackendDRM::drop_drm_master() {
    const auto start = std::chrono::steady_clock::now();
    const int fd = lv_linux_drm_get_fd(display_);
    if (fd < 0 || drmDropMaster(fd) != 0) {
        spdlog::warn("[VtSwitch] drmDropMaster failed: {}", strerror(errno));
        return false;
    }
    spdlog::info("[VtSwitch] Release: DRM master dropped in {:.1f} ms", elapsed_ms(start));
    return true;
}

bool DisplayBackendDRM::set_drm_master() {
    const auto start = std::chrono::steady_clock::now();
    const int fd = lv_linux_drm_get_fd(display_);
    const bool ok = fd >= 0 && drmSetMaster(fd) == 0;
    // The controller retries a refused set; each try logs at debug so a retry loop stays quiet.
    if (ok) {
        spdlog::info("[VtSwitch] Acquire: DRM master set in {:.1f} ms", elapsed_ms(start));
    } else {
        spdlog::debug("[VtSwitch] Acquire: drmSetMaster refused: {}", strerror(errno));
    }
    return ok;
}

#if LV_LINUX_DRM_USE_EGL
std::unique_ptr<DisplayBackend> helix::make_drm_egl_backend() {
    return std::make_unique<DisplayBackendDRM>();
}
#endif

#endif // HELIX_DISPLAY_DRM
