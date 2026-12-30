// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "backlight_backend.h"

#include "config.h"
#include "runtime_config.h"
#include "spdlog/spdlog.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

#ifdef __linux__
#include <dirent.h>
#include <fstream>
#include <optional>
#include <sys/ioctl.h>
#include <sys/stat.h>

// RAII guard for file descriptors to prevent leaks
class FdGuard {
    int fd_;

  public:
    explicit FdGuard(int fd) : fd_(fd) {}
    ~FdGuard() {
        if (fd_ >= 0) {
            close(fd_);
        }
    }
    int get() const {
        return fd_;
    }
    FdGuard(const FdGuard&) = delete;
    FdGuard& operator=(const FdGuard&) = delete;
};
#endif

// Sonic Pad `brightness` CLI command builder (portable — testable on any host)

namespace helix::backlight::detail {

// The compile-time floor belongs to the sysfs panel on community K2 firmware,
// which renders anything under ~20% as off. The Allwinner /dev/disp panel on
// stock K2 firmware stays lit down to raw 6 of 255 and takes no floor.
int build_floor_percent(bool dev_disp_backend, int build_floor) {
    return dev_disp_backend ? 0 : build_floor;
}

// Panel's minimum raw brightness as a percent of the raw range: the
// settings.json /display/backlight_floor_percent override if set (every
// backend honours it), else @p build_floor.
int backlight_floor_percent(int build_floor) {
    int floor = build_floor;
    auto* config = helix::Config::get_instance();
    floor = config->get<int>("/display/backlight_floor_percent", floor);

    return std::clamp(floor, 0, 100);
}

// The brightness slider's minimum, which every configured-brightness path
// clamps to as well.
constexpr int kMinUserBrightnessPercent = 10;

// Map a 0-100 brightness percent onto a panel's raw range. 0 is fully off.
// With no floor it is the plain linear map. With a floor, the user range
// [kMinUserBrightnessPercent, 100] spans [floor, max], so the dimmest level a
// user can pick is the dimmest the panel still shows (#1709); lower on-levels
// land on the floor. A requested-on level never maps below 1: a truncated 0
// would read as off on the panel (#972).
int raw_from_percent(int percent, int max_raw, int floor_percent) {
    if (percent <= 0) {
        return 0;
    }
    const int clamped_floor = std::clamp(floor_percent, 0, 100);
    int raw = 0;
    if (clamped_floor == 0) {
        raw = max_raw * percent / 100;
    } else {
        const int floor_raw = clamped_floor * max_raw / 100;
        const int above_min =
            std::max(percent, kMinUserBrightnessPercent) - kMinUserBrightnessPercent;
        raw = floor_raw + (max_raw - floor_raw) * above_min / (100 - kMinUserBrightnessPercent);
    }
    return std::clamp(std::max(raw, 1), 0, max_raw);
}

// Map a 0-100 brightness percent to the Creality Sonic Pad `brightness` helper
// invocation. <=0 powers the backlight off; otherwise it powers on and sets the
// level scaled to 0..255 (never truncating a requested-on level to 0). (#972)
std::string brightness_cli_command(int percent, int floor_percent) {
    if (percent <= 0) {
        return "brightness -s 0";
    }
    int level = raw_from_percent(percent, 255, floor_percent);
    return "brightness -s 1; brightness -d " + std::to_string(level);
}

// Outcome of a sysfs attribute write, so callers can tell "the file would not
// open" from "the driver refused the value" and log accordingly.
enum class SysfsWrite { Ok, OpenFailed, WriteFailed };

// Write an integer to a sysfs attribute (or, with O_CREAT in @p extra_flags, a
// plain file) and report what the kernel said.
//
// A sysfs store handler runs inside write(2), so a rejected value surfaces
// there. A buffered stream defers the write to flush, which happens after any
// stream state a caller inspects, so a refused write reads as a success.
SysfsWrite write_sysfs_int(const std::string& path, int value, int& err, int extra_flags = 0) {
    err = 0;
    int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC | extra_flags, 0600);
    if (fd < 0) {
        err = errno;
        return SysfsWrite::OpenFailed;
    }

    const std::string text = std::to_string(value);
    ssize_t written = ::write(fd, text.c_str(), text.size());
    int write_err = (written < 0) ? errno : 0;

    if (::close(fd) != 0 && write_err == 0) {
        write_err = errno;
        written = -1;
    }

    if (written != static_cast<ssize_t>(text.size())) {
        err = write_err;
        return SysfsWrite::WriteFailed;
    }
    return SysfsWrite::Ok;
}

} // namespace helix::backlight::detail

// BacklightBackendNone - No hardware control (or simulated for test mode)

/**
 * @brief No-op backlight backend for platforms without hardware control
 *
 * In test mode: Simulates brightness for UI testing (is_available = true)
 * In production: No hardware control (is_available = false)
 */
class BacklightBackendNone : public BacklightBackend {
  public:
    explicit BacklightBackendNone(bool simulate) : simulate_(simulate), cached_brightness_(50) {
        if (simulate_) {
            spdlog::debug("[Backlight] Using simulated backend for testing");
        }
    }

    bool set_brightness(int percent) override {
        cached_brightness_ = std::clamp(percent, 0, 100);
        spdlog::debug("[Backlight-{}] set_brightness({}) - {}", name(), percent,
                      simulate_ ? "simulated" : "no hardware");
        return simulate_; // Success only in simulation mode
    }

    int get_brightness() const override {
        return simulate_ ? cached_brightness_ : -1;
    }

    bool is_available() const override {
        return simulate_; // Available for UI testing, not in production
    }

    const char* name() const override {
        return simulate_ ? "Simulated" : "None";
    }

    bool supports_dimming() const override {
        return simulate_;
    }

    bool supports_smooth_fade() const override {
        return simulate_;
    }

  private:
    bool simulate_;
    int cached_brightness_;
};

// BacklightBackendSysfs - Linux sysfs interface (/sys/class/backlight/*)

#ifdef __linux__
/**
 * @brief Linux sysfs backlight backend
 *
 * Scans /sys/class/backlight/ for the first available device and uses
 * standard brightness/max_brightness files. Works on Raspberry Pi and
 * other Linux systems with properly configured backlight drivers.
 */
class BacklightBackendSysfs : public BacklightBackend {
  public:
    explicit BacklightBackendSysfs(const std::string& base_path = "/sys/class/backlight")
        : base_path_(base_path) {
        probe_device();
    }

    bool set_brightness(int percent) override {
        if (device_path_.empty() || max_brightness_ <= 0) {
            return false;
        }

        // Binary backlights (max_brightness=1, e.g. AD5X GPIO): any non-zero
        // percent means ON. Integer division (50*1/100=0) would incorrectly
        // truncate to OFF, causing wake-from-sleep failures (#303, #326).
        int target;
        if (max_brightness_ <= 1) {
            target = (percent > 0) ? max_brightness_ : 0;
        } else {
            target = helix::backlight::detail::raw_from_percent(
                percent, max_brightness_,
                helix::backlight::detail::backlight_floor_percent(
                    helix::backlight::detail::build_floor_percent(false,
                                                                  HELIX_BACKLIGHT_FLOOR_PERCENT)));
        }

        std::string brightness_path = device_path_ + "/brightness";
        int err = 0;
        switch (helix::backlight::detail::write_sysfs_int(brightness_path, target, err)) {
        case helix::backlight::detail::SysfsWrite::OpenFailed:
            spdlog::warn("[Backlight-Sysfs] Cannot write to {}: {}", brightness_path,
                         strerror(err));
            return false;
        case helix::backlight::detail::SysfsWrite::WriteFailed:
            spdlog::warn("[Backlight-Sysfs] Driver rejected brightness write to {}: {}",
                         brightness_path, strerror(err));
            return false;
        case helix::backlight::detail::SysfsWrite::Ok:
            break;
        }

        // Control bl_power to fully cut/restore backlight power.
        // On some displays (e.g. Pi 5 DSI), brightness=0 still leaves
        // the backlight LED glowing — bl_power=1 actually powers it off.
        set_bl_power(target == 0);

        spdlog::debug("[Backlight-Sysfs] Set {} to {}/{} ({}%)", device_name_, target,
                      max_brightness_, percent);
        return true;
    }

    int get_brightness() const override {
        if (device_path_.empty() || max_brightness_ <= 0) {
            return -1;
        }

        std::string brightness_path = device_path_ + "/brightness";
        std::ifstream f(brightness_path);
        if (!f.is_open()) {
            return -1;
        }

        int current = 0;
        f >> current;
        f.close();

        return (current * 100) / max_brightness_;
    }

    bool is_available() const override {
        return !device_path_.empty() && max_brightness_ > 0;
    }

    const char* name() const override {
        return "Sysfs";
    }

    bool supports_dimming() const override {
        return max_brightness_ > 1;
    }

    bool supports_smooth_fade() const override {
        return max_brightness_ > 1;
    }

  private:
    void probe_device() {
        DIR* dir = opendir(base_path_.c_str());
        if (!dir) {
            spdlog::debug("[Backlight-Sysfs] No backlight class at {}", base_path_);
            return;
        }

        struct dirent* entry = nullptr;
        while ((entry = readdir(dir)) != nullptr) {
            if (entry->d_name[0] == '.') {
                continue;
            }

            std::string path = base_path_ + "/" + entry->d_name;
            std::string brightness_path = path + "/brightness";
            std::string max_path = path + "/max_brightness";

            struct stat st {};
            if (stat(brightness_path.c_str(), &st) != 0) {
                continue;
            }

            // A device this user cannot drive is not a usable backlight: claiming it
            // would keep the display from falling back to its other sleep paths.
            if (faccessat(AT_FDCWD, brightness_path.c_str(), W_OK, AT_EACCESS) != 0) {
                spdlog::warn("[Backlight-Sysfs] Skipping {}: {} (service user needs write "
                             "access, see 99-helixscreen-backlight.rules)",
                             brightness_path, strerror(errno));
                continue;
            }

            std::ifstream max_file(max_path);
            if (!max_file.is_open()) {
                continue;
            }

            int max_val = 0;
            max_file >> max_val;
            max_file.close();

            if (max_val <= 0) {
                continue;
            }

            // Found valid device
            device_path_ = path;
            device_name_ = entry->d_name;
            max_brightness_ = max_val;

            spdlog::info("[Backlight-Sysfs] Found device: {} (max={})", device_name_,
                         max_brightness_);
            break;
        }

        closedir(dir);
    }

    /**
     * @brief Control bl_power sysfs attribute to cut/restore backlight power
     *
     * On some displays (e.g. Pi 5 DSI), setting brightness to 0 leaves the
     * backlight LED faintly glowing. bl_power=1 fully powers off the backlight.
     * Requires the udev rule to grant video group write access to bl_power.
     */
    void set_bl_power(bool off) {
        if (bl_power_off_ == off) {
            return;
        }
        std::string bl_power_path = device_path_ + "/bl_power";
        int err = 0;
        // bl_power: 0 = FB_BLANK_UNBLANK (on); any other value blanks, and 1
        // (FB_BLANK_NORMAL, not FB_BLANK_POWERDOWN) is what gets written
        switch (helix::backlight::detail::write_sysfs_int(bl_power_path, off ? 1 : 0, err)) {
        case helix::backlight::detail::SysfsWrite::OpenFailed:
            // Not all backlight drivers expose bl_power, and the udev rule may
            // not have been installed — non-fatal either way.
            spdlog::debug("[Backlight-Sysfs] Cannot write to {}: {}", bl_power_path, strerror(err));
            break;
        case helix::backlight::detail::SysfsWrite::WriteFailed:
            spdlog::debug("[Backlight-Sysfs] Driver rejected bl_power write to {}: {}",
                          bl_power_path, strerror(err));
            break;
        case helix::backlight::detail::SysfsWrite::Ok:
            spdlog::debug("[Backlight-Sysfs] bl_power {} for {}", off ? "OFF" : "ON", device_name_);
            bl_power_off_ = off;
            break;
        }
    }

    std::string base_path_;
    std::string device_path_;
    std::string device_name_;
    int max_brightness_ = 0;
    // The last bl_power state written; a fade's steps repeat the same one. Unknown until written.
    std::optional<bool> bl_power_off_;
};
#endif // __linux__

// BacklightBackendAllwinner - Allwinner DISP2 ioctl (/dev/disp)

#ifdef __linux__
/**
 * @brief Allwinner DISP2 backlight backend
 *
 * Uses ioctl on /dev/disp to control backlight on Allwinner SoCs (AD5M, sunxi).
 * This is used when the kernel doesn't expose backlight via sysfs.
 *
 * Ioctl commands:
 * - 0x102 (kDispLcdSetBrightness): args = [screen, brightness, 0, 0]
 * - 0x103 (kDispLcdGetBrightness): args = [screen, 0, 0, 0]
 *
 * Brightness range: 0-255 (device tree lcd_pwm_max_limit)
 */
class BacklightBackendAllwinner : public BacklightBackend {
  public:
    static constexpr const char* kDispDevice = "/dev/disp";

    // Allwinner DISP2 ioctl commands for LCD backlight control
    // From sunxi-display2 kernel driver (not including header to avoid kernel deps)
    // See: https://linux-sunxi.org/Sunxi_disp_driver_interface
    static constexpr unsigned long kDispLcdSetBrightness = 0x102;
    static constexpr unsigned long kDispLcdGetBrightness = 0x103;
    static constexpr unsigned long kDispLcdBacklightEnable = 0x104;
    static constexpr unsigned long kDispLcdBacklightDisable = 0x105;

    static constexpr int kMaxBrightness = 255;

    BacklightBackendAllwinner() {
        // Some Allwinner platforms (e.g. Elegoo CC1) invert PWM polarity when
        // BACKLIGHT_ENABLE/DISABLE ioctls are used. Config opt-out skips those
        // ioctls entirely and uses SET_BRIGHTNESS only.
        auto* config = helix::Config::get_instance();
        use_enable_ioctl_ = config->get<bool>("/display/backlight_enable_ioctl", true);

        probe_device();
        // AD5M-specific driver quirk: DISP2 can get into "inverted" state where
        // higher brightness = dimmer screen. Cycling DISABLE clears it. On other
        // platforms (e.g. Sonic Pad R818) the reset logs "pwm device hdl is NULL"
        // and can drag the display/touch pipeline down — skip it there. The
        // sleep-path DISABLE/ENABLE is still used so sleep fully blanks the backlight.
        if (available_ && use_enable_ioctl_ && !is_sonicpad()) {
            reset_driver_state();
        }
    }

    static bool is_sonicpad() {
        std::ifstream f("/proc/device-tree/compatible", std::ios::binary);
        if (!f)
            return false;
        std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        return s.find("allwinner,r818") != std::string::npos;
    }

    /**
     * @brief Reset the Allwinner backlight driver to a known good state
     *
     * The Allwinner DISP2 driver can get into a state where brightness values
     * are inverted. Cycling through DISABLE then back to the desired brightness
     * resets the PWM polarity to normal operation.
     */
    void reset_driver_state() {
        FdGuard fd(open(kDispDevice, O_RDWR));
        if (fd.get() < 0) {
            return;
        }

        unsigned long args[4] = {0, 0, 0, 0};

        // Disable backlight first to reset driver state
        if (ioctl(fd.get(), kDispLcdBacklightDisable, args) == 0) {
            spdlog::info("[Backlight-Allwinner] Reset: DISABLE to clear driver state");
        }

        // Brief delay for hardware to settle (10ms)
        usleep(10000);

        if (ioctl(fd.get(), kDispLcdBacklightEnable, args) == 0) {
            spdlog::info("[Backlight-Allwinner] Reset: ENABLE after state clear");
        }

        args[1] = kMaxBrightness;
        if (ioctl(fd.get(), kDispLcdSetBrightness, args) == 0) {
            spdlog::info("[Backlight-Allwinner] Reset: brightness set to max");
        }
    }

    bool set_brightness(int percent) override {
        if (!available_) {
            return false;
        }

        FdGuard fd(open(kDispDevice, O_RDWR));
        if (fd.get() < 0) {
            int err = errno; // Capture immediately
            spdlog::warn("[Backlight-Allwinner] Cannot open {}: {}", kDispDevice, strerror(err));
            return false;
        }

        // Convert percentage to 0-255 range, honoring the panel floor (#1709)
        int brightness = helix::backlight::detail::raw_from_percent(
            percent, kMaxBrightness,
            helix::backlight::detail::backlight_floor_percent(
                helix::backlight::detail::build_floor_percent(true,
                                                              HELIX_BACKLIGHT_FLOOR_PERCENT)));

        // ioctl args: [screen_id, arg1, 0, 0]
        unsigned long args[4] = {0, 0, 0, 0};

        if (brightness == 0) {
            // Set PWM duty cycle to 0 first - on some Allwinner variants (AD5M),
            // BACKLIGHT_DISABLE alone doesn't control the PWM output
            args[1] = 0;
            int ret = ioctl(fd.get(), kDispLcdSetBrightness, args);
            if (ret < 0) {
                int err = errno;
                spdlog::warn("[Backlight-Allwinner] ioctl SET_BRIGHTNESS(0) failed: {}",
                             strerror(err));
            }

            if (use_enable_ioctl_) {
                // Also disable backlight via dedicated ioctl (may control enable GPIO).
                // Skipped when backlight_enable_ioctl is false — some platforms invert
                // PWM polarity when BACKLIGHT_DISABLE is called.
                args[1] = 0;
                ret = ioctl(fd.get(), kDispLcdBacklightDisable, args);
                if (ret < 0) {
                    int err = errno;
                    spdlog::warn("[Backlight-Allwinner] ioctl BACKLIGHT_DISABLE failed: {}",
                                 strerror(err));
                }
            }
            spdlog::debug("[Backlight-Allwinner] Backlight disabled (PWM=0{})",
                          use_enable_ioctl_ ? " + DISABLE" : "");
        } else {
            if (use_enable_ioctl_) {
                // Enable backlight first (required on AD5M before SET_BRIGHTNESS works).
                // Skipped when backlight_enable_ioctl is false to avoid polarity issues.
                int ret = ioctl(fd.get(), kDispLcdBacklightEnable, args);
                if (ret < 0) {
                    int err = errno;
                    spdlog::warn("[Backlight-Allwinner] ioctl BACKLIGHT_ENABLE failed: {}",
                                 strerror(err));
                    // Continue anyway - some devices may not need explicit enable
                }
            }

            args[1] = static_cast<unsigned long>(brightness);
            int ret = ioctl(fd.get(), kDispLcdSetBrightness, args);
            if (ret < 0) {
                int err = errno;
                spdlog::warn("[Backlight-Allwinner] ioctl SET_BRIGHTNESS failed: {}",
                             strerror(err));
                return false;
            }
            spdlog::debug("[Backlight-Allwinner] Set brightness to {}/255 ({}%)", brightness,
                          percent);
        }

        return true;
    }

    int get_brightness() const override {
        if (!available_) {
            return -1;
        }

        FdGuard fd(open(kDispDevice, O_RDONLY));
        if (fd.get() < 0) {
            return -1;
        }

        // ioctl args: [screen_id, 0, 0, 0]
        unsigned long args[4] = {0, 0, 0, 0};
        int ret = ioctl(fd.get(), kDispLcdGetBrightness, args);

        if (ret < 0) {
            return -1;
        }

        // AD5M returns brightness in args[1] after the call (ret is 0 on success)
        // Some other Allwinner drivers return it in ret directly
        int brightness = (ret > 0) ? ret : static_cast<int>(args[1]);

        return (brightness * 100) / kMaxBrightness;
    }

    bool is_available() const override {
        return available_;
    }

    const char* name() const override {
        return "Allwinner";
    }

    bool supports_hardware_blank() const override {
        return available_;
    }

  private:
    void probe_device() {
        struct stat st {};
        if (stat(kDispDevice, &st) != 0) {
            spdlog::debug("[Backlight-Allwinner] {} not found", kDispDevice);
            return;
        }

        // Try to open and verify ioctl works
        FdGuard fd(open(kDispDevice, O_RDONLY));
        if (fd.get() < 0) {
            int err = errno; // Capture immediately
            spdlog::debug("[Backlight-Allwinner] Cannot open {}: {}", kDispDevice, strerror(err));
            return;
        }

        // Test GET_BRIGHTNESS to verify this is a display with backlight control
        unsigned long args[4] = {0, 0, 0, 0};
        int ret = ioctl(fd.get(), kDispLcdGetBrightness, args);

        if (ret < 0) {
            int err = errno; // Capture immediately
            spdlog::debug("[Backlight-Allwinner] GET_BRIGHTNESS ioctl failed: {}", strerror(err));
            return;
        }

        available_ = true;
        int raw = (ret > 0) ? ret : static_cast<int>(args[1]);
        spdlog::info("[Backlight-Allwinner] Found {} (raw brightness: {}{})", kDispDevice, raw,
                     use_enable_ioctl_ ? "" : ", enable ioctl disabled");
    }

    bool available_ = false;
    bool use_enable_ioctl_ = true;
};
// BacklightBackendBrightnessCli - Creality Sonic Pad `brightness` helper tool

/**
 * @brief Backlight backend that shells out to the Sonic Pad `brightness` tool.
 *
 * Some Sonic Pad firmware variants don't honour the /dev/disp DISP2 ioctls that
 * BacklightBackendAllwinner uses; Creality ships a `brightness` helper instead
 * (`brightness -s 0|1` power, `brightness -d 0..255` level — see #972). This
 * backend drives that tool. Opt in with HELIX_BACKLIGHT_DEVICE=brightness, or it
 * is auto-selected as a last resort before None when the binary is present.
 *
 * The CLI has no brightness read-back, so get_brightness() returns the cached
 * last-set value.
 */
class BacklightBackendBrightnessCli : public BacklightBackend {
  public:
    BacklightBackendBrightnessCli() : cached_brightness_(100) {}

    bool set_brightness(int percent) override {
        percent = std::clamp(percent, 0, 100);
        std::string cmd = helix::backlight::detail::brightness_cli_command(
            percent, helix::backlight::detail::backlight_floor_percent(
                         helix::backlight::detail::build_floor_percent(
                             false, HELIX_BACKLIGHT_FLOOR_PERCENT)));
        int rc = std::system(cmd.c_str());
        if (rc != 0) {
            spdlog::warn("[Backlight-BrightnessCLI] '{}' exited {}", cmd, rc);
            return false;
        }
        cached_brightness_ = percent;
        return true;
    }

    int get_brightness() const override {
        return cached_brightness_; // CLI has no read-back; report last set
    }

    bool is_available() const override {
        return binary_present();
    }

    const char* name() const override {
        return "BrightnessCLI";
    }

    bool supports_hardware_blank() const override {
        return true; // `brightness -s 0` fully powers the backlight off
    }

    bool supports_dimming() const override {
        return true; // 0..255 level range
    }

    // True when the Sonic Pad `brightness` helper is installed.
    static bool binary_present() {
        static const char* kPaths[] = {"/usr/bin/brightness", "/bin/brightness",
                                       "/usr/sbin/brightness", "/sbin/brightness"};
        for (const char* p : kPaths) {
            if (access(p, X_OK) == 0) {
                return true;
            }
        }
        return false;
    }

  private:
    int cached_brightness_;
};
// BacklightBackendSwitchFile - on/off light behind a root-only vendor tool

namespace helix {

/**
 * @brief On/off backlight switched by helixscreen-backlight.service (Sovol M1D).
 *
 * Only root may run /usr/bin/lcd_bl_ctrl, and the app runs under
 * NoNewPrivileges. The app writes the wanted state (0 or 1) into the service's
 * runtime directory and then creates a request marker, which
 * helixscreen-backlight.path watches. The order matters: the root service
 * removes the marker before it reads the state, so a change made while it runs
 * leaves a marker behind and it runs again.
 */
class BacklightBackendSwitchFile : public BacklightBackend {
  public:
    bool set_brightness(int percent) override {
        using helix::backlight::detail::SysfsWrite;
        using helix::backlight::detail::write_sysfs_int;

        percent = std::clamp(percent, 0, 100);
        int err = 0;
        if (write_sysfs_int(kStatePath, percent > 0 ? 1 : 0, err, O_CREAT) != SysfsWrite::Ok ||
            write_sysfs_int(kRequestPath, 1, err, O_CREAT) != SysfsWrite::Ok) {
            spdlog::warn("[Backlight-Switch] Cannot write {}: {}", kStatePath, strerror(err));
            return false;
        }
        cached_brightness_ = percent;
        return true;
    }

    int get_brightness() const override {
        return cached_brightness_; // nothing reads the light back
    }

    bool is_available() const override {
        return access("/usr/bin/lcd_bl_ctrl", X_OK) == 0 &&
               access("/etc/systemd/system/helixscreen-backlight.path", F_OK) == 0 &&
               access(kRuntimeDir, W_OK) == 0;
    }

    const char* name() const override {
        return "Switch"; // i18n: do not translate
    }

    bool supports_dimming() const override {
        return false;
    }

  private:
    static constexpr const char* kRuntimeDir = "/run/helixscreen";
    static constexpr const char* kStatePath = "/run/helixscreen/backlight";
    static constexpr const char* kRequestPath = "/run/helixscreen/backlight.request";
    int cached_brightness_ = 100;
};
} // namespace helix
#endif // __linux__

// Factory

std::unique_ptr<BacklightBackend> BacklightBackend::create() {
#if !defined(HELIX_SPLASH_ONLY) && !defined(HELIX_WATCHDOG)
    // 1. Test mode → Simulated backend (UI works normally)
    // (Skip in splash/watchdog builds - they don't link runtime_config and are never in test mode)
    if (get_runtime_config()->is_test_mode()) {
        spdlog::debug("[Backlight] Test mode - using simulated backend");
        return std::make_unique<BacklightBackendNone>(true); // simulate = true
    }
#endif

    // 2. Environment variable override
    const char* env = std::getenv("HELIX_BACKLIGHT_DEVICE");
    if (env != nullptr) {
        spdlog::info("[Backlight] HELIX_BACKLIGHT_DEVICE={}", env);

        if (strcmp(env, "none") == 0) {
            return std::make_unique<BacklightBackendNone>(false);
        }

#ifdef __linux__
        if (strcmp(env, "sysfs") == 0) {
            auto backend = std::make_unique<BacklightBackendSysfs>();
            if (backend->is_available()) {
                return backend;
            }
            spdlog::warn("[Backlight] Sysfs forced but not available, falling through");
        }

        if (strcmp(env, "allwinner") == 0) {
            auto backend = std::make_unique<BacklightBackendAllwinner>();
            if (backend->is_available()) {
                return backend;
            }
            spdlog::warn("[Backlight] Allwinner forced but not available, falling through");
        }

        if (strcmp(env, "brightness") == 0) {
            auto backend = std::make_unique<BacklightBackendBrightnessCli>();
            if (backend->is_available()) {
                return backend;
            }
            spdlog::warn("[Backlight] brightness CLI forced but tool not found, falling through");
        }
#endif
        // Unknown value or unavailable, fall through to auto-detection
    }

#ifdef __linux__
    // 3. A vendor on/off tool with its root service installed is a positive match
    // for this board, so it wins over the generic probes (Sovol M1D).
    {
        auto backend = std::make_unique<helix::BacklightBackendSwitchFile>();
        if (backend->is_available()) {
            spdlog::debug("[Backlight] Auto-detected: Switch");
            return backend;
        }
    }

    // 4. Try Sysfs first (most portable)
    {
        auto backend = std::make_unique<BacklightBackendSysfs>();
        if (backend->is_available()) {
            spdlog::debug("[Backlight] Auto-detected: Sysfs");
            return backend;
        }
    }

    // 5. Try Allwinner ioctl (AD5M/sunxi specific)
    {
        auto backend = std::make_unique<BacklightBackendAllwinner>();
        if (backend->is_available()) {
            spdlog::debug("[Backlight] Auto-detected: Allwinner");
            return backend;
        }
    }

    // 6. Try the Sonic Pad `brightness` CLI as a last resort before giving up —
    // only fires when the helper binary is present (Sonic Pad variants where the
    // sysfs and /dev/disp ioctl paths aren't usable). Force-select it instead with
    // HELIX_BACKLIGHT_DEVICE=brightness when those paths exist but don't work (#972).
    {
        auto backend = std::make_unique<BacklightBackendBrightnessCli>();
        if (backend->is_available()) {
            spdlog::debug("[Backlight] Auto-detected: BrightnessCLI");
            return backend;
        }
    }
#endif

    // 7. Fallback to None (no hardware control)
    spdlog::info("[Backlight] No hardware backend available");
    return std::make_unique<BacklightBackendNone>(false);
}

#ifdef __linux__
std::unique_ptr<BacklightBackend> BacklightBackend::create_sysfs(const std::string& base_path) {
    return std::make_unique<BacklightBackendSysfs>(base_path);
}
#endif
