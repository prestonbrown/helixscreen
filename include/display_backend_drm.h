// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// HelixScreen - Linux DRM/KMS Display Backend
//
// Modern Linux display backend using Direct Rendering Manager (DRM)
// with Kernel Mode Setting (KMS). Preferred for Raspberry Pi.

#pragma once

#ifdef HELIX_DISPLAY_DRM

#include "display_backend.h"
#include "input_wake_source_list.h"
#include "pointer_frame_hook.h"
#include "touch_calibration_wrapper.h"
#include "vt_switch_controller.h"
#include "vt_terminal.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

/**
 * @brief Linux DRM/KMS display backend for modern embedded systems
 *
 * Uses LVGL's DRM driver for hardware-accelerated rendering on
 * systems with GPU support (like Raspberry Pi 4/5).
 *
 * Advantages over framebuffer:
 * - Better performance with GPU acceleration
 * - Proper vsync support
 * - Multiple display support
 * - Modern display pipeline
 *
 * Features:
 * - Direct DRM/KMS access to a /dev/dri/card* device
 * - Touch input via libinput (preferred) or evdev
 * - Automatic display mode detection
 *
 * Requirements:
 * - A /dev/dri/card* device must exist and be accessible
 * - User must be in 'video' and 'input' groups
 * - libdrm and libinput libraries
 *
 * Which of LVGL's two DRM drivers the class presents through is fixed when it
 * compiles: dumb buffers, or EGL/OpenGL ES when LV_LINUX_DRM_USE_EGL. A Pi
 * build compiles it once each way into the same binary, so each compile puts
 * the class in its own inline namespace. Code that names DisplayBackendDRM gets
 * the dumb-buffer one; the EGL one is reached only through
 * make_drm_egl_backend().
 */
#if LV_LINUX_DRM_USE_EGL
#define HELIX_DRM_PRESENT_NS drm_present_egl
#else
#define HELIX_DRM_PRESENT_NS drm_present_dumb
#endif
inline namespace HELIX_DRM_PRESENT_NS {
class DisplayBackendDRM : public DisplayBackend {
  public:
    /**
     * @brief Construct DRM backend with default settings
     *
     * Defaults:
     * - DRM device: HELIX_DRM_DEVICE, else /display/drm_device, else the first
     *   /dev/dri/card* with dumb buffers and a connected display
     * - Connector: auto-detect first connected
     */
    DisplayBackendDRM();

    /**
     * @brief Construct DRM backend with custom device path
     *
     * @param drm_device Path to DRM device (e.g., "/dev/dri/card0")
     */
    explicit DisplayBackendDRM(const std::string& drm_device);

    ~DisplayBackendDRM() override;

    // Display creation
    lv_display_t* create_display(int width, int height) override;

    // Input device creation
    lv_indev_t* create_input_pointer() override;
    lv_indev_t* reopen_input_pointer() override;
    bool can_reopen_input_pointer() const override {
        return true;
    }
    lv_indev_t* create_input_keyboard() override;
    bool has_hardware_keyboard() const override {
        return keyboard_ != nullptr;
    }
    /// The evdev devices this backend opened, with their fds. A device libinput
    /// opened keeps its read timer: its fd is libinput's own.
    std::vector<helix::InputWakeSource> input_wake_sources() const override {
        return input_wake_sources_.sources();
    }
    void add_input_wake_source(lv_indev_t* indev, int fd) override {
        input_wake_sources_.add(indev, fd);
    }
    uint32_t panel_refresh_mhz() const override {
        return panel_refresh_mhz_;
    }
    void wait_frame_shown() override;

    // Display rotation via DRM plane property
    void set_display_rotation(lv_display_t* disp, lv_display_rotation_t rot, int phys_w,
                              int phys_h) override;

    /// True when EGL or a KMS plane can rotate @p rot without a CPU pass
    bool supports_hardware_rotation(lv_display_rotation_t rot) const override;

    /**
     * @brief The angle the picture is presented at, plane rotation included
     *
     * When the scanout plane carries the rotation, LVGL's own is cleared to
     * zero and stops describing the panel. This reports what the viewer sees,
     * which is what the touch pipeline has to reason about.
     */
    int applied_rotation_degrees(lv_display_t* disp = nullptr) const override;

    // Backend info
    DisplayBackendType type() const override {
        return DisplayBackendType::DRM;
    }
    const char* name() const override {
        return "Linux DRM/KMS";
    }
    bool is_available() const override;
    DetectedResolution detect_resolution() const override;

    // Framebuffer operations
    bool clear_framebuffer(uint32_t color) override;

    // Real panel power-off via DRM connector DPMS (#1049). This is the actual
    // power path for HDMI/no-backlight devices (CB1, Pi) where there is no
    // sysfs/ioctl backlight and a software overlay leaves the panel lit. Uses the
    // DRM master fd LVGL already holds (lv_linux_drm_get_fd) — DPMS modesetting
    // requires master, which the LVGL DRM driver acquired via drmSetMaster().
    bool supports_power_off() const override;
    bool power_off() override;
    bool power_on() override;

    // Configuration
    void set_drm_device(const std::string& path) {
        drm_device_ = path;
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

    /// Whether GPU-accelerated rendering (EGL/OpenGL ES) is active
    bool is_gpu_accelerated() const override {
        return using_egl_;
    }

    /// The EGL driver uploads the whole buffer on the next frame; dumb buffers need nothing
    void request_full_upload() override;

    // VT switching (#955): dumb-buffer path only
    void enable_vt_switching(void (*wake)() noexcept) override;
    helix::VtTransition service_vt_switch() override;
    bool owns_screen() const override {
        return !vt_switch_ || vt_switch_->owns_display();
    }

    // Touch calibration
    bool set_calibration(const helix::TouchCalibration& cal) override;
    helix::TouchCalibration get_calibration() const override {
        return calibration_;
    }
    bool needs_touch_calibration() const override {
        return needs_calibration_;
    }
    bool supports_touch_calibration() const override {
        return supports_calibration_;
    }
    void disable_affine_calibration() override;
    void enable_affine_calibration() override;
    void clear_calibration() override;
    bool apply_touch_range(bool swap_axes, int min_x, int min_y, int max_x, int max_y,
                           helix::TouchRangeSource source) override;

  private:
    /// Switch VT to KD_GRAPHICS so fbcon stops painting over DRM output.
    /// Required on kernel 6.x where sun4i-drm registers DRM fbdev emulation.
    void suppress_console();
    void restore_console();

    /// Drive the active connector's DPMS property (DRM_MODE_DPMS_ON/OFF) using
    /// the DRM master fd LVGL holds. Returns true if the property was set on the
    /// connected connector. on=true powers on, on=false powers off (#1049).
    bool set_connector_dpms(bool on);

    std::string drm_device_;
    lv_display_t* display_ = nullptr;
    lv_indev_t* pointer_ = nullptr;
    lv_indev_t* mouse_ = nullptr;
    lv_indev_t* keyboard_ = nullptr;
    int tty_fd_ = -1;        ///< TTY fd for KD_GRAPHICS console suppression
    int startup_vt_ = 0;     ///< The VT on screen at create_display(); 0 when none
    bool using_egl_ = false; ///< Track if GPU-accelerated path is active
    helix::TouchCalibration calibration_;
    helix::CalibrationContext calibration_context_;
    /// True once install_calibration_wrapper() has wired calibrated_read_cb onto
    /// pointer_ with user_data = &calibration_context_. Tracks install state so
    /// calibration updates never re-probe the indev's user_data (which can be
    /// stale/corrupted — bundle LG9X482B) to decide whether to install.
    bool calibration_wrapper_installed_ = false;
    /// pointer_ was opened by LVGL's evdev driver, so the lv_evdev_* setters may be
    /// called on it. Auto-discovery falls back to libinput when evdev cannot open
    /// the device, and lv_evdev_set_calibration() on a libinput indev would
    /// reinterpret that driver's private data as an lv_evdev_t and write through
    /// it.
    bool pointer_is_evdev_ = false;

    /// Non-zero only while the scanout plane carries the rotation. It is the
    /// discriminator for both applied_rotation_degrees() and the pointer frame
    /// hook, so the plane path and LVGL's own rotation can never both transform
    /// a sample (prestonbrown/helixscreen#1275).
    int plane_rotation_degrees_ = 0;
    int32_t panel_w_ = 0;
    int32_t panel_h_ = 0;

    /// Fronts every pointer device this backend opens, each with the
    /// evdev/libinput read callback it replaced, and gives each sample the
    /// transform its kind of device needs: a touch panel turns with the plane,
    /// a relative pointer does not.
    helix::PointerFrameHook pointer_frames_;

    /// The paths pointer_ and mouse_ were opened on, which decide their kind.
    std::string pointer_path_;
    std::string mouse_path_;

    uint32_t panel_refresh_mhz_ = 0;

    /// Every evdev device this backend opened, for input_wake_sources().
    helix::InputWakeSourceList input_wake_sources_;

    /// Opens the touch pointer and the mouse on whichever path finds them. Only
    /// create_input_pointer() calls it, so every device it opens gets the hook.
    void open_pointer_devices();
    /// Opens pointer_ on the touch panel. A reopen tries only an explicit
    /// override or a discovered touch panel, never the blind fallbacks, and logs
    /// its misses at debug. Returns true when an explicit override decided the
    /// device, which skips mouse detection.
    bool open_touch_device(bool reopening);
    void open_mouse_device();
    /// Installs the calibration wrapper and the pointer frame hook on whichever
    /// devices lack them, and returns pointer_. Every path that opens a device
    /// ends here; a reopen keeps the calibration the dropped device had live.
    lv_indev_t* hook_pointer_devices(bool reopening);
    /// Auto-fire the first-run wizard (resistive controllers, broken ABS ranges)
    bool needs_calibration_ = false;
    /// Offer the manual Settings entry point (any real touch panel)
    bool supports_calibration_ = false;
    /// The mode's size: the unit a digitizer's declared range is compared against.
    int screen_width_ = 0;
    int screen_height_ = 0;
    /// The display LVGL lays out on, unrotated: the mode divided by the render scale.
    /// lv_evdev scales touch into it, so the calibration wrapper works in it.
    int panel_width_ = 0;
    int panel_height_ = 0;
    bool size_was_explicit_ = false;
    /// Shrinks the display to the mode divided by requested_render_scale().
    void apply_render_scale();

    /// Stops drawing and input for a VT switch, after the last frame has landed.
    void suspend_for_vt_switch();
    /// Sets the mode again, repaints everything and restarts input after a VT switch.
    void resume_after_vt_switch();
    bool drop_drm_master();
    bool set_drm_master();

    /// A device and its driver's own read callback, noted before any wrapper goes
    /// on. Reading through it consumes the driver's queued events without waking
    /// the display or reaching a widget.
    struct DriverRead {
        lv_indev_t* indev = nullptr;
        lv_indev_read_cb_t read = nullptr;
    };
    DriverRead pointer_read_;
    DriverRead mouse_read_;
    DriverRead keyboard_read_;
    static void note_driver_read(DriverRead& slot, lv_indev_t* indev);
    /// Discards what a device queued while another VT had the screen.
    static void drain_driver_read(const DriverRead& slot, const lv_indev_t* current);
    lv_indev_t* open_keyboard_device();

    /// Input devices suspend_for_vt_switch() turned off, to turn back on.
    std::vector<lv_indev_t*> vt_disabled_indevs_;
    /// Logs the first frame sent to the panel after an acquire, timed from the resume.
    static void on_flush_finish_after_vt(lv_event_t* e);
    std::chrono::steady_clock::time_point vt_resumed_at_{};
    bool vt_first_frame_pending_ = false;
    std::unique_ptr<helix::VtTerminal> vt_terminal_;
    std::unique_ptr<helix::VtSwitchOps> vt_ops_;
    std::unique_ptr<helix::VtSwitchController> vt_switch_;
};
} // namespace HELIX_DRM_PRESENT_NS

namespace helix {
/// A DRM backend presenting through EGL/OpenGL ES, from the compile of
/// display_backend_drm.cpp that carries LVGL's EGL driver. Weak, so a binary
/// linked without that compile sees a null function and offers no EGL path.
std::unique_ptr<DisplayBackend> make_drm_egl_backend() __attribute__((weak));
} // namespace helix

#endif // HELIX_DISPLAY_DRM
