// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen - Linux Framebuffer Display Backend Implementation

#ifdef HELIX_DISPLAY_FBDEV

#include "display_backend_fbdev.h"

#include "config.h"
#include "env_knobs.h"
#include "fbdev_signal_clear.h"
#include "fbdev_size_helper.h"
#include "fbdev_unblank.h"
#include "framebuffer_fill.h"
#include "input_device_scanner.h"
#include "pending_startup_warnings.h"
#include "render_scale.h"
#include "touch_calibration.h"
#include "touch_calibration_wrapper.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>

// System includes for device access checks
#include <algorithm>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// The kernel writes input_event with its timestamp as two native longs. A libc with a
// 64-bit time_t on a 32-bit target paired with pre-4.16 uapi headers gets a larger
// struct, and every evdev reader (LVGL's touch driver included) then decodes garbage.
static_assert(sizeof(struct input_event) == 2 * sizeof(long) + 8,
              "struct input_event does not match the kernel ABI: toolchain uapi headers "
              "must be 4.16+ when time_t is 64-bit on a 32-bit target");

// Weak: only the patched LVGL fbdev driver exports it. A build against a driver without
// the hook leaves the symbol null, and calling it would jump to address zero.
extern "C" void lv_linux_fbdev_set_skip_unblank(lv_display_t* disp, bool enabled)
    __attribute__((weak));

DisplayBackendFbdev::DisplayBackendFbdev() = default;

DisplayBackendFbdev::~DisplayBackendFbdev() {
    // Tear down the calibration read callback before calibration_context_ is
    // destroyed. If LVGL's indev timer fires between our destruction and
    // lv_deinit(), calibrated_read_cb would reach freed memory (use-after-free /
    // SIGSEGV). The pointer frame hook comes off first: where it fronts the
    // calibration wrapper that hands the wrapper back, and uninstall only
    // silences a device whose read callback is the wrapper itself.
    pointer_frames_.restore_all();
    helix::uninstall_calibration_wrapper(touch_, calibration_context_);

    restore_console();
}

DisplayBackendFbdev::DisplayBackendFbdev(const std::string& fb_device,
                                         const std::string& touch_device)
    : fb_device_(fb_device), touch_device_(touch_device) {}

bool DisplayBackendFbdev::is_available() const {
    struct stat st;

    // Check if framebuffer device exists and is accessible
    if (stat(fb_device_.c_str(), &st) != 0) {
        spdlog::debug("[Fbdev Backend] Framebuffer device {} not found", fb_device_);
        return false;
    }

    // Check if we can open it read/write (LVGL renders into the mmap, and the
    // blank, clear and pan paths write to the node)
    if (access(fb_device_.c_str(), R_OK | W_OK) != 0) {
        spdlog::debug("[Fbdev Backend] Framebuffer device {} not accessible (need R/W permissions)",
                      fb_device_);
        return false;
    }

    return true;
}

DetectedResolution DisplayBackendFbdev::detect_resolution() const {
    int fd = open(fb_device_.c_str(), O_RDONLY);
    if (fd < 0) {
        spdlog::debug("[Fbdev Backend] Cannot open {} for resolution detection: {}", fb_device_,
                      strerror(errno));
        return {};
    }

    struct fb_var_screeninfo vinfo;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
        spdlog::debug("[Fbdev Backend] Cannot get vscreeninfo for resolution detection: {}",
                      strerror(errno));
        close(fd);
        return {};
    }

    close(fd);

    if (vinfo.xres == 0 || vinfo.yres == 0) {
        spdlog::warn("[Fbdev Backend] Framebuffer reports 0x0 resolution");
        return {};
    }

    spdlog::debug("[Fbdev Backend] Detected resolution: {}x{}", vinfo.xres, vinfo.yres);
    return {static_cast<int>(vinfo.xres), static_cast<int>(vinfo.yres), true};
}

lv_display_t* DisplayBackendFbdev::create_display(int width, int height) {
    spdlog::debug("[Fbdev Backend] Creating framebuffer display on {}", fb_device_);

    // Store screen dimensions for touch coordinate clamping
    screen_width_ = width;
    screen_height_ = height;

    // Query the kernel framebuffer's actual size. If the user explicitly
    // asked for a different size via -s, warn loudly — kernel fb size is
    // controlled by the kernel display driver and cannot be changed at
    // runtime. See prestonbrown/helixscreen#766.
    if (size_was_explicit_ && width > 0 && height > 0) {
        int fb_fd = open(fb_device_.c_str(), O_RDWR | O_CLOEXEC);
        if (fb_fd >= 0) {
            struct fb_var_screeninfo vinfo {};
            if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
                helix::FbSize actual = helix::fb_size_from_var_screeninfo(vinfo);
                if (actual.valid && (actual.width != static_cast<uint32_t>(width) ||
                                     actual.height != static_cast<uint32_t>(height))) {
                    spdlog::warn("[Fbdev Backend] Requested resolution {}x{} but kernel "
                                 "framebuffer is {}x{}. Framebuffer size is controlled "
                                 "by the kernel display driver and cannot be changed at "
                                 "runtime.",
                                 width, height, actual.width, actual.height);
                    spdlog::warn("[Fbdev Backend] To change: edit your HDMI/display "
                                 "kernel config (e.g. /boot/firmware/config.txt on "
                                 "Raspberry Pi / RatOS) and reboot.");
                    char toast_msg[160];
                    snprintf(toast_msg, sizeof(toast_msg),
                             "Configured resolution %dx%d is unavailable on this display; "
                             "using %ux%u instead.",
                             width, height, actual.width, actual.height);
                    helix::PendingStartupWarnings::instance().enqueue(
                        helix::PendingStartupWarnings::Severity::WARNING, toast_msg);
                }
            }
            close(fb_fd);
        }
    }

    // LVGL's framebuffer driver
    // Note: LVGL 9.x uses lv_linux_fbdev_create()
    display_ = lv_linux_fbdev_create();

    if (display_ == nullptr) {
        spdlog::error("[Fbdev Backend] Failed to create framebuffer display");
        return nullptr;
    }

    // A blank while the splash still owns the framebuffer would flash it off. An LVGL
    // without the skip hook blanks as usual.
    if (splash_active_) {
        if (lv_linux_fbdev_set_skip_unblank != nullptr) {
            lv_linux_fbdev_set_skip_unblank(display_, true);
            spdlog::debug("[Fbdev Backend] Splash active — FBIOBLANK skip enabled");
        } else {
            spdlog::debug("[Fbdev Backend] Splash active — skip-unblank hook unavailable");
        }
    }

    // Set the framebuffer device path (opens /dev/fb0 and mmaps it)
    lv_linux_fbdev_set_file(display_, fb_device_.c_str());

    // The SIGTERM fast exit skips the graceful clear, and the last frame would
    // otherwise survive into whatever draws next (a reboot's boot screen).
    if (int fb_fd = open(fb_device_.c_str(), O_RDONLY | O_CLOEXEC); fb_fd >= 0) {
        struct fb_fix_screeninfo finfo {};
        struct fb_var_screeninfo vinfo {};
        if (ioctl(fb_fd, FBIOGET_FSCREENINFO, &finfo) == 0 &&
            ioctl(fb_fd, FBIOGET_VSCREENINFO, &vinfo) == 0) {
            helix::cache_framebuffer_for_signal(
                fb_device_, finfo.smem_len,
                helix::framebuffer_fill_bpp(vinfo.xres, finfo.line_length));
        }
        close(fb_fd);
    }

    // AD5M's LCD controller interprets XRGB8888's X byte as alpha.
    // By default, LVGL uses XRGB8888 for 32bpp and sets X=0x00 (transparent).
    // We must use ARGB8888 format so LVGL sets alpha=0xFF (fully opaque).
    // Without this, the display shows pink/magenta ghost overlay.
    // Only apply this fix for 32bpp displays - 16bpp displays use RGB565.
    lv_color_format_t detected_format = lv_display_get_color_format(display_);
    if (detected_format == LV_COLOR_FORMAT_XRGB8888) {
        lv_display_set_color_format(display_, LV_COLOR_FORMAT_ARGB8888);
        spdlog::debug("[Fbdev Backend] Set color format to ARGB8888 (AD5M alpha fix)");
    } else {
        spdlog::info("[Fbdev Backend] Using detected color format ({}bpp)",
                     lv_color_format_get_size(detected_format) * 8);
    }

    // Check for R/B channel swap override. The LVGL fbdev driver auto-detects
    // BGR framebuffers from fb_var_screeninfo, but some drivers report incorrect
    // offsets. HELIX_COLOR_SWAP_RB=1 forces the swap on, =0 forces it off.
    const char* swap_rb_env = std::getenv("HELIX_COLOR_SWAP_RB");
    if (swap_rb_env != nullptr) {
        bool force_swap = helix::env_truthy(swap_rb_env);
        lv_linux_fbdev_set_swap_rb(display_, force_swap);
        spdlog::info("[Fbdev Backend] R/B channel swap {} (HELIX_COLOR_SWAP_RB={})",
                     force_swap ? "forced ON" : "forced OFF", swap_rb_env);
    } else {
        bool auto_swap = lv_linux_fbdev_get_swap_rb(display_);
        if (auto_swap) {
            spdlog::info("[Fbdev Backend] R/B channel swap auto-detected (BGR framebuffer)");
        }
    }

    // Off by default until hardware tests settle which panels gain from the wait: it blocks
    // the LVGL thread up to one refresh interval per frame.
    const bool fbdev_vsync = helix::env_flag("HELIX_FBDEV_VSYNC");
    lv_linux_fbdev_set_vsync(display_, fbdev_vsync);
    spdlog::debug("[Fbdev Backend] {} (HELIX_FBDEV_VSYNC)",
                  fbdev_vsync ? "Each frame waits for vertical blank"
                              : "Frames do not wait for vertical blank");

    apply_render_scale();

    // Suppress kernel console output to framebuffer.
    // Prevents dmesg/undervoltage warnings from bleeding through LVGL's partial repaints.
    suppress_console();

    spdlog::info("[Fbdev Backend] Framebuffer display created: {}x{} on {}", width, height,
                 fb_device_);
    return display_;
}

void DisplayBackendFbdev::apply_render_scale() {
    // lv_linux_fbdev_set_file() sized the display to the framebuffer.
    const int native_w = static_cast<int>(lv_display_get_horizontal_resolution(display_));
    const int native_h = static_cast<int>(lv_display_get_vertical_resolution(display_));
    const float scale = requested_render_scale();
    if (scale > 1.0f) {
        const int logical_w = helix_render_logical_size(native_w, scale);
        const int logical_h = helix_render_logical_size(native_h, scale);
        lv_linux_fbdev_set_render_scale(display_, logical_w, logical_h);
    }
    const int display_w = static_cast<int>(lv_display_get_horizontal_resolution(display_));
    const int display_h = static_cast<int>(lv_display_get_vertical_resolution(display_));
    const bool scaled = display_w != native_w || display_h != native_h;
    if (scaled) {
        set_applied_render_scale(scale);
        spdlog::info("[Fbdev Backend] Render scale {:.2f}: LVGL draws {}x{}, upscaled to the "
                     "{}x{} framebuffer on each flush",
                     scale, display_w, display_h, native_w, native_h);
    } else if (scale > 1.0f) {
        spdlog::warn("[Fbdev Backend] Render scale {:.2f} refused by the driver (its warning "
                     "says why); drawing at {}x{}",
                     scale, native_w, native_h);
    }
    panel_width_ = helix::touch_panel_extent(scaled, display_w, screen_width_);
    panel_height_ = helix::touch_panel_extent(scaled, display_h, screen_height_);
}

lv_indev_t* DisplayBackendFbdev::create_input_pointer() {
    // Determine touch device path
    std::string touch_path = touch_device_;
    if (touch_path.empty()) {
        touch_path = auto_detect_touch_device();
    }

    if (touch_path.empty()) {
        spdlog::warn("[Fbdev Backend] No touch device found - pointer input disabled");
        needs_calibration_ = false;
        supports_calibration_ = false;
        return nullptr;
    }

    if (!open_touch_device(touch_path, false)) {
        return nullptr;
    }
    open_mouse_device();
    return hook_pointer_devices();
}

lv_indev_t* DisplayBackendFbdev::reopen_input_pointer() {
    if (touch_ == nullptr) {
        // The calibration wrapper went with the deleted device.
        calibration_wrapper_installed_ = false;
        const std::string override_path =
            touch_device_.empty() ? helix::input::touch_device_override().path : touch_device_;
        const auto touch_path = helix::input::find_touch_reopen_path(override_path);
        if (!touch_path || !open_touch_device(*touch_path, true)) {
            return nullptr;
        }
        spdlog::info("[Fbdev Backend] Touch device reopened on {}", *touch_path);
    }
    return hook_pointer_devices();
}

bool DisplayBackendFbdev::open_touch_device(const std::string& touch_path, bool reopening) {
    // A reopen retries every second while the device is away; only its success is news.
    spdlog::log(reopening ? spdlog::level::debug : spdlog::level::info,
                "[Fbdev Backend] Creating evdev touch input on {}", touch_path);

    // LVGL's evdev driver for touch input
    touch_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, touch_path.c_str());

    if (touch_ == nullptr) {
        spdlog::log(reopening ? spdlog::level::debug : spdlog::level::err,
                    "[Fbdev Backend] Failed to create evdev touch input on {}", touch_path);
        return false;
    }
    touch_path_ = touch_path;
    // Per device: only a transposed guess on this device sets it again below.
    calibration_context_.reprogram_range = nullptr;

    configure_touch_gestures(touch_);

    // Determine if touch calibration is needed using unified logic.
    // Reads device name, phys, and capabilities from sysfs.
    const int event_num = helix::input::event_number_for_device(touch_path);
    std::string dev_name = (event_num >= 0) ? helix::input::get_input_device_name(event_num) : "";
    std::string dev_phys;
    if (event_num >= 0) {
        dev_phys = helix::input::get_input_device_phys(event_num);
    }
    helix::AbsCapabilities abs_caps;
    bool has_abs =
        (event_num >= 0) && helix::input::get_input_touch_capabilities(event_num, &abs_caps);

    needs_calibration_ = helix::device_needs_calibration(dev_name, dev_phys, has_abs);
    supports_calibration_ = helix::device_supports_calibration(dev_name, has_abs);

    // Log classification reason for support diagnostics
    const char* cal_reason = "unknown";
    if (!has_abs) {
        cal_reason = "no ABS axes (not a touchscreen)";
    } else if (helix::is_usb_input_phys(dev_phys)) {
        cal_reason = "USB HID (mapped coordinates)";
    } else if (dev_name.find("virtual") != std::string::npos) {
        cal_reason = "virtual device";
    } else if (helix::is_resistive_touchscreen_name(dev_name)) {
        cal_reason = "resistive controller (needs affine calibration)";
    } else {
        cal_reason = "capacitive/unknown (assumed factory-calibrated)";
    }

    spdlog::info(
        "[Fbdev Backend] Input device '{}' phys='{}' abs={} (st={} mt={}) → calibration {} "
        "[{}], manual entry point {}",
        dev_name, dev_phys, has_abs, abs_caps.has_single_touch, abs_caps.has_multitouch,
        needs_calibration_ ? "needed" : "not needed", cal_reason,
        supports_calibration_ ? "available" : "hidden");

    if (helix::is_touch_debug_enabled()) {
        spdlog::warn("[TouchDebug] device detection: name='{}' phys='{}' event={}", dev_name,
                     dev_phys, event_num);
        spdlog::warn("[TouchDebug]   abs={} single_touch={} multitouch={}", has_abs,
                     abs_caps.has_single_touch, abs_caps.has_multitouch);
        spdlog::warn("[TouchDebug]   needs_calibration={} reason='{}'", needs_calibration_,
                     cal_reason);
    }

    // Read and log ABS ranges for diagnostic purposes, and check for mismatch
    // on capacitive screens that may report coordinates for a different resolution.
    // abs_x/abs_y/got_range are hoisted to this scope so the legacy calibration
    // recheck below can consult the (MT-fallback-resolved) range.
    struct input_absinfo abs_x = {};
    struct input_absinfo abs_y = {};
    bool got_range = false;
    // Hoisted alongside them so the touch diagnostics below can record whether the
    // declared range came from the MT axes rather than ABS_X/ABS_Y.
    bool used_mt_fallback = false;
    // The declared range is the display transposed, and the display size is
    // programmed in its place until a sample says otherwise.
    bool transposed_guess = false;
    if (has_abs) {
        int fd = open(touch_path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            bool got_x = (ioctl(fd, EVIOCGABS(ABS_X), &abs_x) == 0);
            bool got_y = (ioctl(fd, EVIOCGABS(ABS_Y), &abs_y) == 0);

            // MT-only devices (e.g., Goodix gt9xxnew_ts) don't have legacy ABS_X/ABS_Y.
            // Fall back to ABS_MT_POSITION_X/ABS_MT_POSITION_Y for range queries.
            // Also fall back when EVIOCGABS succeeds but returns zero range — some
            // MT-only controllers report ABS_X with all-zero data (not an error).
            bool range_is_zero = got_x && got_y && abs_x.maximum == 0 && abs_y.maximum == 0;
            if (abs_caps.has_multitouch && (!got_x || !got_y || range_is_zero)) {
                used_mt_fallback = true;
                spdlog::info("[Fbdev Backend] ABS_X/ABS_Y not available or zero-range, falling "
                             "back to MT axes");
                got_x = (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) == 0);
                got_y = (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) == 0);
            }
            close(fd);

            // When MT fallback provided valid ranges, propagate them into LVGL's
            // internal calibration so coordinate mapping works correctly even when
            // the driver's EVIOCGABS(ABS_X) returned zeros.
            if (used_mt_fallback && got_x && got_y && abs_x.maximum > abs_x.minimum) {
                lv_evdev_set_calibration(touch_, abs_x.minimum, abs_y.minimum, abs_x.maximum,
                                         abs_y.maximum);
                spdlog::info("[Fbdev Backend] Applied MT axis range to LVGL calibration: X({}..{}) "
                             "Y({}..{})",
                             abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum);
            }

            got_range = got_x && got_y;
            if (got_x && got_y) {
                spdlog::info(
                    "[Fbdev Backend] Touch ABS range: X({}..{}), Y({}..{}) — display: {}x{}",
                    abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum, screen_width_,
                    screen_height_);

                if (!needs_calibration_ && abs_x.maximum <= 0 && abs_y.maximum <= 0) {
                    // Zero ABS range means the kernel driver doesn't report proper
                    // coordinate bounds — LVGL can't map touch to screen without
                    // calibration (e.g., SonicPad gt9xxnew_ts).
                    needs_calibration_ = true;
                    spdlog::warn("[Fbdev Backend] ABS range is zero — LVGL cannot map "
                                 "coordinates to display ({}x{}), panel needs affine "
                                 "calibration",
                                 screen_width_, screen_height_);
                } else if (!needs_calibration_ &&
                           helix::has_transposed_abs_range(abs_x.maximum, abs_y.maximum,
                                                           screen_width_, screen_height_)) {
                    // The advertised range is the display's own dimensions with the
                    // axes swapped, while the coordinates the driver emits span the
                    // framebuffer the normal way round. Scaling by the advertised
                    // range compresses one axis and clamps the other, and no affine
                    // can un-clamp it, so scale by the display size and leave
                    // rotation to LVGL. The HELIX_TOUCH_MIN_X/MAX_X/MIN_Y/MAX_Y
                    // override below still replaces this when it is set.
                    lv_evdev_set_calibration(touch_, 0, 0, screen_width_, screen_height_);
                    transposed_guess = true;
                    spdlog::info("[Fbdev Backend] ABS range ({},{}) is the display ({}x{}) "
                                 "transposed — scaling touch by the display size",
                                 abs_x.maximum, abs_y.maximum, screen_width_, screen_height_);
                } else if (!needs_calibration_ &&
                           helix::has_abs_display_mismatch(abs_x.maximum, abs_y.maximum,
                                                           screen_width_, screen_height_)) {
                    // Detect capacitive panels reporting a different resolution than the
                    // display (e.g., Goodix 800x480 on a 480x272 screen). Generic HID
                    // ranges (4096, 32767, etc.) are excluded — those are
                    // resolution-independent and LVGL maps them correctly.
                    needs_calibration_ = true;
                    spdlog::warn("[Fbdev Backend] ABS range ({},{}) mismatches display "
                                 "({}x{}) — panel needs affine calibration",
                                 abs_x.maximum, abs_y.maximum, screen_width_, screen_height_);
                }
            } else {
                spdlog::warn("[Fbdev Backend] ABS range query failed for both legacy and MT axes");
            }
        } else {
            spdlog::warn("[Fbdev Backend] Could not open {} for ABS range query: {}", touch_path,
                         strerror(errno));
        }
    }

    // Check for touch axis configuration via environment variables
    // HELIX_TOUCH_SWAP_AXES=1 - swap X and Y axes
    const char* swap_axes = std::getenv("HELIX_TOUCH_SWAP_AXES");
    if (helix::env_truthy(swap_axes)) {
        spdlog::info("[Fbdev Backend] Touch axes swapped (HELIX_TOUCH_SWAP_AXES=1)");
        lv_evdev_set_swap_axes(touch_, true);
    }

    // Check for explicit touch calibration values
    // These override the kernel-reported EVIOCGABS values which may be incorrect
    // (e.g., kernel reports 0-4095 but actual hardware uses a subset)
    // To invert an axis, swap min and max values (e.g., MIN_Y=3200, MAX_Y=900)
    const char* env_min_x = std::getenv("HELIX_TOUCH_MIN_X");
    const char* env_max_x = std::getenv("HELIX_TOUCH_MAX_X");
    const char* env_min_y = std::getenv("HELIX_TOUCH_MIN_Y");
    const char* env_max_y = std::getenv("HELIX_TOUCH_MAX_Y");

    if (env_min_x && env_max_x && env_min_y && env_max_y) {
        int min_x = std::atoi(env_min_x);
        int max_x = std::atoi(env_max_x);
        int min_y = std::atoi(env_min_y);
        int max_y = std::atoi(env_max_y);

        spdlog::info("[Fbdev Backend] Touch calibration from env: X({}->{}) Y({}->{})", min_x,
                     max_x, min_y, max_y);
        lv_evdev_set_calibration(touch_, min_x, min_y, max_x, max_y);
    }

    // Which ABS range wins, loudest first: an explicit environment override, then
    // the range a three-point calibration solved for, then whatever the kernel (or
    // the MT fallback above) declared. A device that has never been calibrated has
    // no stored range, so it runs on the declared one (#1259, #1276).
    const bool env_range_override = env_min_x && env_max_x && env_min_y && env_max_y;
    const bool env_swap_override = swap_axes != nullptr;
    const helix::TouchRangeSettings stored_range = helix::load_touch_range();
    // Unknown under an environment range, so the stored one is not judged.
    const helix::TouchRangeSettings uncalibrated = helix::uncalibrated_touch_range(
        got_range && !env_range_override, abs_x.minimum, abs_x.maximum, abs_y.minimum,
        abs_y.maximum, helix::env_truthy(swap_axes), transposed_guess, screen_width_,
        screen_height_);
    // Asked of the display, not of `/display/rotate`, and via the same helper the
    // calibration solver gates on - the key is only the request, and it differs
    // from the applied rotation both ways (CLI/env rotation with no key; a failed
    // DRM->fbdev rotation fallback leaving the key set on an unrotated display).
    // This runs from create_input_pointer(), which DisplayManager calls after it
    // applies rotation, so the display is already at its final rotation.
    const int applied_rotation = display_rotation_degrees();
    const helix::TouchRangeSource range_source = helix::resolve_touch_range_source(
        env_range_override, stored_range, applied_rotation, uncalibrated);
    if (env_range_override) {
        spdlog::info("[Fbdev Backend] Touch range source: environment override{}",
                     stored_range.valid ? " (stored calibration range ignored)" : "");
    } else if (range_source == helix::TouchRangeSource::Stored) {
        if (!env_swap_override) {
            lv_evdev_set_swap_axes(touch_, stored_range.swap_axes);
        }
        lv_evdev_set_calibration(touch_, stored_range.min_x, stored_range.min_y, stored_range.max_x,
                                 stored_range.max_y);
        spdlog::info("[Fbdev Backend] Touch range source: stored calibration "
                     "X({}..{}) Y({}..{}) swap={}{}",
                     stored_range.min_x, stored_range.max_x, stored_range.min_y, stored_range.max_y,
                     stored_range.swap_axes,
                     env_swap_override ? " (swap held by environment override)" : "");
    } else if (stored_range.valid && applied_rotation != 0) {
        spdlog::warn("[Fbdev Backend] Ignoring stored touch range on a {}°-rotated display"
                     " - not stamped as solved unrotated (rotation={}), affine-only path applies",
                     applied_rotation, stored_range.capture_rotation);
    } else {
        spdlog::info("[Fbdev Backend] Touch range source: {}",
                     transposed_guess ? "display size (declared range is the display transposed)"
                                      : "kernel/MT-declared ABS range");
    }

    // Load affine calibration from config (saved by calibration wizard). A reopened
    // device keeps the one already live, which a calibration this session may have
    // replaced or cleared; a panel first seen on a reopen has none live yet.
    const bool first_device = !reopening || !calibration_context_.installed;
    if (first_device) {
        calibration_ = helix::load_touch_calibration(uncalibrated);
    }

    // An affine solved while MT-only digitizers got no evdev linear scaling (#943)
    // lives in unscaled coordinates. On a non-resistive panel whose ABS range
    // mismatches the display it fights the scaling applied above, so it is dropped.
    // The v17 to v18 config migration sets recheck_pending for that; decide it here,
    // where the device's resistive nature and live ABS range are known.
    helix::Config* cfg = helix::Config::get_instance();
    bool recheck_pending = cfg->get<bool>("/input/calibration/recheck_pending", false);
    if (recheck_pending && first_device) {
        bool is_resistive = helix::is_resistive_touchscreen_name(dev_name);
        bool abs_mismatch =
            got_range && helix::has_abs_display_mismatch(abs_x.maximum, abs_y.maximum,
                                                         screen_width_, screen_height_);
        if (helix::should_invalidate_legacy_calibration(recheck_pending, is_resistive,
                                                        abs_mismatch)) {
            spdlog::info("[Fbdev Backend] Invalidating legacy pre-#943 affine calibration "
                         "(non-resistive panel, ABS/display mismatch)");
            calibration_.valid = false;
            cfg->set<bool>("/input/calibration/valid", false);
        }
        // One-shot: clear the flag regardless of the decision above.
        cfg->set<bool>("/input/calibration/recheck_pending", false);
        cfg->save();
    }

    // needs_calibration_ stays a STABLE capability flag: "this panel uses affine
    // calibration" (true for resistive controllers). It must NOT be cleared just
    // because a valid calibration is already loaded — needs_touch_calibration()
    // also gates the manual Settings "Touch Calibration" button (visibility +
    // click), so clearing it here leaves the button dead on any already-calibrated
    // device (prestonbrown/helixscreen#943, prestonbrown/helixscreen#986). The
    // boot wizard does NOT re-fire on calibrated devices because its own gate
    // (WizardTouchCalibrationStep) independently skips when
    // /input/calibration/valid is set — so the user can still re-calibrate on
    // demand without the wizard forcing itself every boot.

    // Give the calibration path a way back to the untouched digitizer reading.
    // The evdev stage clamps to the display, so a wrong declared ABS range is
    // already unrecoverable by the time the coordinate reaches the affine (#1259,
    // #1276). A shim rather than a direct call because the wrapper translation
    // unit is compiled on desktop, where lv_evdev does not exist.
    lv_indev_t* raw_indev = touch_;
    calibration_context_.raw_source = [raw_indev](int& x, int& y) {
        return lv_evdev_get_last_raw(raw_indev, &x, &y);
    };
    // Only the transposed guess is ever re-programmed from a sample: the first
    // touch past the display edge, within the declared range, disproves it.
    const bool display_size_live =
        transposed_guess && range_source == helix::TouchRangeSource::Declared;
    if (display_size_live) {
        calibration_context_.reprogram_range = [raw_indev](int min_x, int min_y, int max_x,
                                                           int max_y) {
            lv_evdev_set_calibration(raw_indev, min_x, min_y, max_x, max_y);
        };
    }

    // Always install the calibrated read callback — it handles both rotation
    // transform and affine calibration independently. Without this, rotation
    // transform wouldn't be applied on devices that don't need affine cal. A reopened
    // device keeps the calibration live when the old one dropped, a capture's disabled
    // affine included.
    if (reopening) {
        helix::reinstall_calibration_wrapper(touch_, calibration_context_, calibration_,
                                             panel_width_, panel_height_, applied_render_scale());
    } else {
        helix::install_calibration_wrapper(touch_, calibration_context_, calibration_, panel_width_,
                                           panel_height_, applied_render_scale());
    }
    calibration_wrapper_installed_ = true;

    // Record the pipeline exactly as programmed above, so a debug bundle can put
    // it beside what the digitizer actually emits. Nothing downstream can
    // re-derive any of this: lv_evdev scales against the declared range and then
    // clamps to the display, which is what makes a lying declaration invisible
    // from the coordinate alone (#1259, #1276).
    {
        helix::TouchPipelineInfo pipeline;
        pipeline.known = true;
        pipeline.device_name = dev_name;
        pipeline.device_path = touch_path;
        pipeline.driver = "evdev";
        pipeline.declared_valid = got_range;
        pipeline.declared_mt_fallback = used_mt_fallback;
        pipeline.declared_min_x = abs_x.minimum;
        pipeline.declared_max_x = abs_x.maximum;
        pipeline.declared_min_y = abs_y.minimum;
        pipeline.declared_max_y = abs_y.maximum;
        pipeline.stored = stored_range;
        pipeline.uncalibrated = uncalibrated;
        // Mirrors the swap decision above: an environment variable that is present
        // at all holds the swap, even when it says 0.
        pipeline.swap_axes = env_swap_override ? helix::env_truthy(swap_axes)
                                               : (range_source == helix::TouchRangeSource::Stored &&
                                                  stored_range.swap_axes);
        if (env_range_override) {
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
        } else if (display_size_live) {
            pipeline.source = helix::TouchRangeSource::DisplaySize;
            pipeline.configured_valid = true;
            pipeline.min_x = 0;
            pipeline.max_x = screen_width_;
            pipeline.min_y = 0;
            pipeline.max_y = screen_height_;
        } else {
            // lv_evdev runs its own EVIOCGABS on open, so the effective range is
            // the declared one. When our query failed we do not know what it
            // settled on, and configured_valid stays false rather than guessing.
            pipeline.source = helix::TouchRangeSource::Declared;
            pipeline.configured_valid = got_range;
            pipeline.min_x = abs_x.minimum;
            pipeline.max_x = abs_x.maximum;
            pipeline.min_y = abs_y.minimum;
            pipeline.max_y = abs_y.maximum;
        }
        helix::set_touch_pipeline_info(pipeline);
    }

    spdlog::info("[Fbdev Backend] Evdev touch input created on {}", touch_path);
    return true;
}

void DisplayBackendFbdev::open_mouse_device() {
    // Detect USB HID mouse (in addition to touchscreen)
    const char* mouse_env = std::getenv("HELIX_MOUSE_DEVICE");
    if (mouse_env && mouse_env[0] != '\0') {
        mouse_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, mouse_env);
        if (mouse_) {
            mouse_path_ = mouse_env;
            spdlog::info("[Fbdev Backend] Mouse created on {} (env override)", mouse_env);
        }
    }

    if (!mouse_) {
        auto mouse_dev = helix::input::find_mouse_device();
        if (mouse_dev) {
            mouse_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_POINTER, mouse_dev->path.c_str());
            if (mouse_) {
                mouse_path_ = mouse_dev->path;
                spdlog::info("[Fbdev Backend] Mouse created on {} ({})", mouse_dev->path,
                             mouse_dev->name);
            }
        }
    }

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
        spdlog::info("[Fbdev Backend] Mouse cursor enabled");
    }
}

lv_indev_t* DisplayBackendFbdev::hook_pointer_devices() {
    // LVGL turns every pointer sample by the display's rotation. That is what a
    // touch panel's samples need, but a relative pointer's position is already
    // on the picture. The hook fronts both and takes each kind from the device.
    if (touch_ != nullptr) {
        if (const auto kind = pointer_frames_.install(touch_, touch_path_, true, &touch_)) {
            spdlog::debug("[Fbdev Backend] Pointer frame hook installed on {} ({} device)",
                          touch_path_, helix::input::pointer_kind_name(*kind));
        }
    }
    if (mouse_ != nullptr) {
        if (const auto kind = pointer_frames_.install(mouse_, mouse_path_, true, &mouse_)) {
            spdlog::info("[Fbdev Backend] Mouse frame hook installed on {} ({} device)",
                         mouse_path_, helix::input::pointer_kind_name(*kind));
        }
    }

    return touch_;
}

lv_indev_t* DisplayBackendFbdev::create_input_keyboard() {
    // Priority 1: Environment variable override
    const char* env_device = std::getenv("HELIX_KEYBOARD_DEVICE");
    if (env_device && env_device[0] != '\0') {
        keyboard_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_KEYPAD, env_device);
        if (keyboard_) {
            spdlog::info("[Fbdev Backend] Keyboard created on {} (env override)", env_device);
            return keyboard_;
        }
        spdlog::warn("[Fbdev Backend] Could not open specified keyboard device: {}", env_device);
    }

    // Priority 2: Auto-detect via sysfs scanning
    auto kb_dev = helix::input::find_keyboard_device();
    if (kb_dev) {
        keyboard_ = input_wake_sources_.open_evdev(LV_INDEV_TYPE_KEYPAD, kb_dev->path.c_str());
        if (keyboard_) {
            spdlog::info("[Fbdev Backend] Keyboard created on {} ({})", kb_dev->path, kb_dev->name);
            return keyboard_;
        }
    }

    spdlog::debug("[Fbdev Backend] No keyboard device found");
    return nullptr;
}

std::string DisplayBackendFbdev::auto_detect_touch_device() const {
    // Priority 1 and 2: HELIX_TOUCH_DEVICE, then the config file
    const helix::input::TouchDeviceOverride device_override = helix::input::touch_device_override();
    if (!device_override.path.empty()) {
        spdlog::info("[Fbdev Backend] Using touch device from {}: {}", device_override.source,
                     device_override.path);
        return device_override.path;
    }
    helix::Config* cfg = helix::Config::get_instance();

    // Check for common misconfiguration: touch_device at root or display level
    // instead of under /input/
    auto root_touch = cfg->get<std::string>("/touch_device", "");
    auto display_touch = cfg->get<std::string>("/display/touch_device", "");
    if (!root_touch.empty() || !display_touch.empty()) {
        spdlog::warn("[Fbdev Backend] Found 'touch_device' at config root or display section, "
                     "but it should be under 'input'. "
                     "See docs/user/CONFIGURATION.md");
    }

    // Priority 3: the first device that reports absolute X/Y axes, found by scanning
    // sysfs. The fallback below it only keeps pointer sources without a touchscreen
    // (VNC through uinput) working.
    const char* input_dir = "/dev/input";
    auto touch = helix::input::find_touch_device(input_dir, "/sys/class/input");

    if (!touch) {
        // No device with ABS_X/ABS_Y found. Fall back to first accessible event device
        // so VNC mouse input (uinput) or other pointer sources still work.
        DIR* fallback_dir = opendir(input_dir);
        if (fallback_dir) {
            struct dirent* fb_entry;
            while ((fb_entry = readdir(fallback_dir)) != nullptr) {
                if (strncmp(fb_entry->d_name, "event", 5) != 0)
                    continue;
                std::string fallback_path = std::string(input_dir) + "/" + fb_entry->d_name;
                if (access(fallback_path.c_str(), R_OK) == 0) {
                    std::string fb_name =
                        helix::input::get_input_device_name(atoi(fb_entry->d_name + 5));
                    spdlog::info(
                        "[Fbdev Backend] No touchscreen found, using fallback input: {} ({})",
                        fallback_path, fb_name);
                    closedir(fallback_dir);
                    return fallback_path;
                }
            }
            closedir(fallback_dir);
        }
        spdlog::debug("[Fbdev Backend] No input devices found at all");
        return "";
    }

    spdlog::info("[Fbdev Backend] Selected touchscreen: {} ({})", touch->path, touch->name);
    return touch->path;
}

void DisplayBackendFbdev::suppress_console() {
    // Switch the VT to KD_GRAPHICS mode so the kernel stops rendering console text
    // (dmesg, undervoltage warnings, etc.) directly to the framebuffer.
    // LVGL uses partial render mode and only repaints dirty regions, so any kernel
    // text written to /dev/fb0 persists in areas that haven't been invalidated.
    // This is the standard approach used by X11, Weston, and other fbdev applications.
    //
    // Use O_WRONLY: under systemd with SupplementaryGroups=tty, the tty group
    // only has write permission (crw--w----). O_RDWR fails with EACCES.
    static const char* tty_paths[] = {"/dev/tty0", "/dev/tty1", "/dev/tty", nullptr};

    for (int i = 0; tty_paths[i] != nullptr; ++i) {
        tty_fd_ = open(tty_paths[i], O_WRONLY | O_CLOEXEC);
        if (tty_fd_ >= 0) {
            if (ioctl(tty_fd_, KDSETMODE, KD_GRAPHICS) == 0) {
                spdlog::debug("[Fbdev Backend] Console suppressed via KDSETMODE KD_GRAPHICS on {}",
                              tty_paths[i]);
                return;
            }
            spdlog::debug("[Fbdev Backend] KDSETMODE failed on {}: {}", tty_paths[i],
                          strerror(errno));
            close(tty_fd_);
            tty_fd_ = -1;
        }
    }

    spdlog::debug("[Fbdev Backend] Could not suppress console — kernel messages may bleed through");
}

void DisplayBackendFbdev::restore_console() {
    if (tty_fd_ >= 0) {
        if (ioctl(tty_fd_, KDSETMODE, KD_TEXT) != 0) {
            spdlog::warn("[Fbdev Backend] KDSETMODE KD_TEXT failed: {}", strerror(errno));
        }
        close(tty_fd_);
        tty_fd_ = -1;
        spdlog::debug("[Fbdev Backend] Console restored to KD_TEXT mode");
    }
}

bool DisplayBackendFbdev::clear_framebuffer(uint32_t color) {
    int fd = open(fb_device_.c_str(), O_RDWR);
    if (fd < 0) {
        spdlog::error("[Fbdev Backend] Cannot open {} for clearing: {}", fb_device_,
                      strerror(errno));
        return false;
    }

    struct fb_var_screeninfo vinfo;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) < 0) {
        spdlog::error("[Fbdev Backend] Cannot get vscreeninfo: {}", strerror(errno));
        close(fd);
        return false;
    }

    struct fb_fix_screeninfo finfo;
    if (ioctl(fd, FBIOGET_FSCREENINFO, &finfo) < 0) {
        spdlog::error("[Fbdev Backend] Cannot get fscreeninfo: {}", strerror(errno));
        close(fd);
        return false;
    }

    size_t screensize = finfo.smem_len;

    void* fbp = mmap(nullptr, screensize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fbp == MAP_FAILED) {
        spdlog::error("[Fbdev Backend] Cannot mmap framebuffer: {}", strerror(errno));
        close(fd);
        return false;
    }

    const uint32_t bpp = helix::framebuffer_fill_bpp(vinfo.xres, finfo.line_length);
    helix::fill_framebuffer(fbp, screensize, bpp, color);

    spdlog::debug("[Fbdev Backend] Cleared framebuffer to 0x{:08X} ({}x{}, {}bpp)", color,
                  vinfo.xres, vinfo.yres, bpp);

    munmap(fbp, screensize);
    close(fd);

    return true;
}

bool DisplayBackendFbdev::unblank_display() {
    // Unblank the display using standard Linux framebuffer ioctls.
    // This approach is borrowed from GuppyScreen's lv_drivers patch.
    // Essential on AD5M where other processes may blank the display during boot.

    int fd = open(fb_device_.c_str(), O_RDWR);
    if (fd < 0) {
        spdlog::warn("[Fbdev Backend] Cannot open {} for unblank: {}", fb_device_, strerror(errno));
        return false;
    }

    helix::fbdev::unblank(fd);
    close(fd);

    // NOTE: Allwinner backlight control is NOT done here!
    // BacklightBackend handles all backlight control via /dev/disp ioctls.
    // Having duplicate ioctl calls here and in BacklightBackend can put the
    // Allwinner DISP2 driver into an inverted state where higher values = dimmer.
    // Let DisplayManager's m_backlight->set_brightness() handle backlight.

    return true;
}

bool DisplayBackendFbdev::blank_display() {
    // Blank the display using standard Linux framebuffer ioctl.
    // Counterpart to unblank_display() for proper display sleep.

    int fd = open(fb_device_.c_str(), O_RDWR);
    if (fd < 0) {
        spdlog::warn("[Fbdev Backend] Cannot open {} for blank: {}", fb_device_, strerror(errno));
        return false;
    }

    if (ioctl(fd, FBIOBLANK, FB_BLANK_NORMAL) != 0) {
        spdlog::warn("[Fbdev Backend] FBIOBLANK blank failed: {}", strerror(errno));
        close(fd);
        return false;
    }

    spdlog::info("[Fbdev Backend] Display blanked via FBIOBLANK");
    close(fd);
    return true;
}

bool DisplayBackendFbdev::supports_power_off() const {
    // The framebuffer node must be readable+writable for FBIOBLANK to work.
    // We can't reliably detect ahead of time whether the panel driver honors
    // FB_BLANK_POWERDOWN, but on real fbdev HDMI/DSI panels it is the standard
    // power-down request (#1049). A driver that ignores it leaves the panel lit
    // and still reports success, and sleep then stops all flushes, so the lit
    // panel holds its last frame until a wake. That is worse than the software
    // overlay, which stays black. /display/panel_power_off = 0 selects the
    // overlay on such hardware.
    return access(fb_device_.c_str(), R_OK | W_OK) == 0;
}

bool DisplayBackendFbdev::power_off() {
    // Power the panel down via FB_BLANK_POWERDOWN — a deeper state than the
    // FB_BLANK_NORMAL used by blank_display(): it requests the driver to drop
    // the panel's backlight/transceiver entirely. Used on HDMI/fbdev devices
    // with no sysfs/ioctl backlight where a software overlay leaves the panel
    // fully powered (#1049).
    int fd = open(fb_device_.c_str(), O_RDWR);
    if (fd < 0) {
        spdlog::warn("[Fbdev Backend] Cannot open {} for power-off: {}", fb_device_,
                     strerror(errno));
        return false;
    }

    if (ioctl(fd, FBIOBLANK, FB_BLANK_POWERDOWN) != 0) {
        spdlog::warn("[Fbdev Backend] FBIOBLANK power-down failed: {}", strerror(errno));
        close(fd);
        return false;
    }

    spdlog::info("[Fbdev Backend] Display powered down via FBIOBLANK FB_BLANK_POWERDOWN");
    close(fd);
    return true;
}

bool DisplayBackendFbdev::power_on() {
    // Counterpart to power_off(): unblank and reset pan position so the next
    // render lands on the visible portion of the framebuffer. Mirrors
    // unblank_display() so the #303 wake ordering holds on this path too.
    return unblank_display();
}

bool DisplayBackendFbdev::set_calibration(const helix::TouchCalibration& cal) {
    if (!helix::is_calibration_valid(cal)) {
        spdlog::warn("[Fbdev Backend] Invalid calibration rejected");
        return false;
    }

    // Update stored calibration
    calibration_ = cal;
    // Update the owned context directly — calibrated_read_cb reads this same
    // member. Never round-trip through lv_indev_get_user_data(touch_): that slot
    // can be stale or corrupted (it has held XML string bytes), and writing cal
    // through a non-null garbage pointer faults.
    calibration_context_.calibration = cal;

    if (touch_ && !calibration_wrapper_installed_) {
        // Need to install the callback wrapper for the first time.
        // In practice this branch is unreachable because create_input_pointer()
        // always installs the calibrated callback, but we handle it defensively.
        spdlog::warn("[Fbdev Backend] Calibrated callback was not pre-installed — "
                     "installing at runtime (unexpected code path)");

        helix::install_calibration_wrapper(touch_, calibration_context_, calibration_, panel_width_,
                                           panel_height_, applied_render_scale());
        calibration_wrapper_installed_ = true;

        spdlog::info("[Fbdev Backend] Calibration callback installed at runtime: "
                     "a={:.4f} b={:.4f} c={:.4f} d={:.4f} e={:.4f} f={:.4f}",
                     cal.a, cal.b, cal.c, cal.d, cal.e, cal.f);
    } else {
        spdlog::info("[Fbdev Backend] Calibration updated at runtime: "
                     "a={:.4f} b={:.4f} c={:.4f} d={:.4f} e={:.4f} f={:.4f}",
                     cal.a, cal.b, cal.c, cal.d, cal.e, cal.f);
    }

    return true;
}

void DisplayBackendFbdev::disable_affine_calibration() {
    // Operate on the owned member, not lv_indev_get_user_data(touch_): the
    // indev's user_data can be stale/corrupted and slip past an "if (ctx)" guard
    // as a non-null garbage pointer, faulting on the write.
    calibration_context_.calibration.valid = false;
    spdlog::debug("[Fbdev Backend] Affine calibration disabled for recalibration");
}

void DisplayBackendFbdev::enable_affine_calibration() {
    calibration_context_.calibration = calibration_;
    spdlog::debug("[Fbdev Backend] Affine calibration re-enabled (valid={})", calibration_.valid);
}

bool DisplayBackendFbdev::apply_touch_range(bool swap_axes, int min_x, int min_y, int max_x,
                                            int max_y, helix::TouchRangeSource source) {
    if (!touch_) {
        return false;
    }
    if (min_x == max_x || min_y == max_y) {
        // lv_evdev skips the scale when min == max but still clamps, collapsing
        // every coordinate onto one pixel. Never install that.
        spdlog::warn("[Fbdev Backend] Refusing degenerate touch range X({}..{}) Y({}..{})", min_x,
                     max_x, min_y, max_y);
        return false;
    }
    lv_evdev_set_swap_axes(touch_, swap_axes);
    lv_evdev_set_calibration(touch_, min_x, min_y, max_x, max_y);
    helix::set_touch_configured_range(swap_axes, min_x, min_y, max_x, max_y, source);
    spdlog::info("[Fbdev Backend] Touch range re-programmed: swap={} X({}..{}) Y({}..{})",
                 swap_axes, min_x, max_x, min_y, max_y);
    return true;
}

void DisplayBackendFbdev::clear_calibration() {
    // Both slots, so enable_affine_calibration() cannot bring the old matrix
    // back. Operates on owned members for the same reason set_calibration does.
    calibration_ = helix::TouchCalibration{};
    calibration_context_.calibration = calibration_;
    spdlog::info("[Fbdev Backend] Stored calibration cleared — device is uncalibrated");
}

#endif // HELIX_DISPLAY_FBDEV
