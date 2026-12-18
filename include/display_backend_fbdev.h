// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen - Linux Framebuffer Display Backend
//
// Embedded Linux backend using /dev/fb0 for direct framebuffer access.
// Used for AD5M and as fallback on Raspberry Pi.

#pragma once

#ifdef HELIX_DISPLAY_FBDEV

#include "display_backend.h"
#include "input_wake_source_list.h"
#include "pointer_frame_hook.h"
#include "touch_calibration.h"
#include "touch_calibration_wrapper.h"

#include <string>

/**
 * @brief Linux framebuffer display backend for embedded systems
 *
 * Uses LVGL's Linux framebuffer driver (lv_linux_fbdev_create) to
 * render directly to /dev/fb0 without X11/Wayland.
 *
 * Features:
 * - Direct framebuffer access (no compositor overhead)
 * - Works on minimal embedded Linux systems
 * - Touch input via evdev (/dev/input/eventN)
 * - Automatic display size detection from fb0
 *
 * Requirements:
 * - /dev/fb0 must exist and be accessible
 * - Touch device at /dev/input/eventN (configurable)
 */
class DisplayBackendFbdev : public DisplayBackend {
  public:
    /**
     * @brief Construct framebuffer backend with default paths
     *
     * Defaults:
     * - Framebuffer: /dev/fb0
     * - Touch device: HELIX_TOUCH_DEVICE, else the config's /input/touch_device,
     *   else auto-detect
     */
    DisplayBackendFbdev();

    /**
     * @brief Construct framebuffer backend with custom paths
     *
     * @param fb_device Path to framebuffer device (e.g., "/dev/fb0")
     * @param touch_device Path to touch input device (e.g., "/dev/input/event4")
     */
    DisplayBackendFbdev(const std::string& fb_device, const std::string& touch_device);

    ~DisplayBackendFbdev() override;

    // Display creation
    lv_display_t* create_display(int width, int height) override;

    // Input device creation
    lv_indev_t* create_input_pointer() override;
    std::vector<helix::InputWakeSource> input_wake_sources() const override {
        return input_wake_sources_.sources();
    }
    void add_input_wake_source(lv_indev_t* indev, int fd) override {
        input_wake_sources_.add(indev, fd);
    }
    lv_indev_t* reopen_input_pointer() override;
    bool can_reopen_input_pointer() const override {
        return true;
    }
    lv_indev_t* create_input_keyboard() override;
    bool has_hardware_keyboard() const override {
        return keyboard_ != nullptr;
    }

    // Backend info
    DisplayBackendType type() const override {
        return DisplayBackendType::FBDEV;
    }
    const char* name() const override {
        return "Linux Framebuffer";
    }
    bool is_available() const override;

    /// A CPU-blitted framebuffer: a full-screen blend per frame is the slow case.
    bool full_redraw_is_cheap() const override {
        return false;
    }
    DetectedResolution detect_resolution() const override;

    // Framebuffer operations
    bool clear_framebuffer(uint32_t color) override;
    bool unblank_display() override;
    bool blank_display() override;

    // Real panel power-off for HDMI/fbdev devices without a sysfs/ioctl backlight
    // (#1049). Uses FBIOBLANK FB_BLANK_POWERDOWN; power_on() restores via
    // FB_BLANK_UNBLANK + pan reset (see unblank_display()).
    bool supports_power_off() const override;
    bool power_off() override;
    bool power_on() override;

    // Configuration
    void set_fb_device(const std::string& path) {
        fb_device_ = path;
    }
    void set_touch_device(const std::string& path) {
        touch_device_ = path;
    }

    /**
     * @brief Tell the backend the user explicitly requested a size via -s.
     *
     * When true, the backend will log warnings and enqueue toasts if the
     * requested resolution cannot be honored. Must be called before
     * create_display().
     */
    void set_size_was_explicit(bool explicit_size) override {
        size_was_explicit_ = explicit_size;
    }

    /**
     * @brief Apply touch calibration at runtime
     *
     * Sets the affine transform coefficients used to convert raw touch
     * coordinates to screen coordinates. Called by the calibration wizard
     * after the user accepts calibration.
     *
     * @param cal Valid calibration coefficients
     * @return true if applied successfully, false if validation failed
     */
    bool set_calibration(const helix::TouchCalibration& cal) override;

    /**
     * @brief Temporarily disable affine calibration for recalibration
     *
     * Sets ctx->calibration.valid = false so calibrated_read_cb passes through
     * raw coordinates. The stored calibration_ member is preserved for restore.
     */
    void disable_affine_calibration() override;

    /**
     * @brief Re-enable affine calibration after recalibration
     *
     * Restores ctx->calibration from stored calibration_ member.
     */
    void enable_affine_calibration() override;

    /**
     * @brief Discard the stored calibration, leaving the device uncalibrated
     *
     * Clears both calibration_ and the live context, so a later
     * enable_affine_calibration() cannot reinstate a matrix the user never
     * accepted.
     */
    void clear_calibration() override;
    bool apply_touch_range(bool swap_axes, int min_x, int min_y, int max_x, int max_y,
                           helix::TouchRangeSource source) override;

    /**
     * @brief Get current touch calibration
     * @return Current calibration coefficients (may be invalid if not calibrated)
     */
    helix::TouchCalibration get_calibration() const override {
        return calibration_;
    }

    /**
     * @brief Check if the detected touch device needs calibration
     *
     * USB HID touchscreens (HDMI displays) report mapped coordinates natively
     * and do not need affine calibration. Only resistive touchscreens (e.g.,
     * sun4i_ts on AD5M) need the calibration wizard.
     *
     * @return true if calibration is needed, false for USB HID devices
     */
    bool needs_touch_calibration() const override {
        return needs_calibration_;
    }

    /**
     * @brief Whether the manual Settings entry point should be offered
     *
     * True for any real touch panel, including the capacitive ones that
     * needs_touch_calibration() deliberately skips.
     */
    bool supports_touch_calibration() const override {
        return supports_calibration_;
    }

    void set_splash_active(bool active) override {
        splash_active_ = active;
    }

  private:
    std::string fb_device_ = "/dev/fb0";
    std::string touch_device_; // Empty = auto-detect
    lv_display_t* display_ = nullptr;
    lv_indev_t* touch_ = nullptr;
    lv_indev_t* mouse_ = nullptr;
    /// The nodes touch_ and mouse_ were opened on, for the pointer frame hook.
    std::string touch_path_;
    std::string mouse_path_;
    lv_indev_t* keyboard_ = nullptr;
    /// Every evdev device this backend opened that LVGL has not deleted, with its fd
    helix::InputWakeSourceList input_wake_sources_;

    /// Affine touch calibration coefficients
    helix::TouchCalibration calibration_;

    /// The size create_display() was asked for: the native framebuffer, the unit a
    /// digitizer's declared range is compared against.
    int screen_width_ = 800;
    int screen_height_ = 480;
    /// The display LVGL lays out on, unrotated: the framebuffer divided by the render
    /// scale. lv_evdev scales touch into it, so the calibration wrapper works in it.
    int panel_width_ = 800;
    int panel_height_ = 480;

    /// Calibration context for touch input (member to avoid memory leak)
    helix::CalibrationContext calibration_context_;

    /// Fronts the touch device and the mouse, each with the evdev read callback
    /// it replaced. LVGL rotates every pointer sample by the display's rotation,
    /// which a relative pointer's position must not get.
    helix::PointerFrameHook pointer_frames_;

    /// True once install_calibration_wrapper() has wired calibrated_read_cb onto
    /// touch_ with user_data = &calibration_context_. Tracks install state so
    /// calibration updates never re-probe the indev's user_data (which can be
    /// stale/corrupted — bundle LG9X482B) to decide whether to install.
    bool calibration_wrapper_installed_ = false;

    /// Auto-fire the first-run wizard (resistive controllers, broken ABS ranges)
    bool needs_calibration_ = false;
    /// Offer the manual Settings entry point (any real touch panel)
    bool supports_calibration_ = false;

    /// TTY file descriptor for KDSETMODE console suppression (-1 = not acquired)
    int tty_fd_ = -1;

    /// External splash process owns framebuffer — skip FBIOBLANK in create_display
    bool splash_active_ = false;

    /// True if the user explicitly requested a resolution via -s
    bool size_was_explicit_ = false;

    /**
     * @brief Suppress kernel console text output to framebuffer
     *
     * Switches the VT to KD_GRAPHICS mode so the kernel stops rendering
     * dmesg/undervoltage warnings directly to /dev/fb0. Without this,
     * kernel messages bleed through in areas LVGL hasn't repainted
     * (due to partial render mode).
     */
    void suppress_console();

    /// Shrinks the display to the framebuffer divided by requested_render_scale(),
    /// and records the size LVGL lays out on.
    void apply_render_scale();

    /**
     * @brief Restore kernel console text output
     *
     * Switches VT back to KD_TEXT mode and closes the tty fd.
     * Called by destructor to ensure console is restored on exit.
     */
    void restore_console();

    /**
     * @brief Auto-detect touch input device
     *
     * HELIX_TOUCH_DEVICE or the config's /input/touch_device wins. Otherwise
     * scans /dev/input/event* by sysfs capabilities and falls back to the first
     * readable event node.
     *
     * @return Path to touch device
     */
    std::string auto_detect_touch_device() const;

    /// Opens touch_ on @p touch_path with the coordinate mapping, gestures and
    /// calibration wrapper startup gives it. A reopen keeps the calibration already
    /// live and logs its misses at debug. False when the device would not open.
    bool open_touch_device(const std::string& touch_path, bool reopening);
    void open_mouse_device();
    /// Installs the pointer frame hook on whichever devices lack it and returns
    /// touch_. Every path that opens a device ends here.
    lv_indev_t* hook_pointer_devices();
};

#endif // HELIX_DISPLAY_FBDEV
