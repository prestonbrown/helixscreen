// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>
#include <string>
#include <system_error>

namespace helix {

/// Kernel driver name backing the first DRM render node in @p drm_class_dir
/// (basename of its device/driver symlink, e.g. "vc4-drm", "panfrost"); "" on
/// any failure. The directory is a parameter so tests can point it at a scratch
/// sysfs tree; production passes "/sys/class/drm".
inline std::string drm_render_driver_name_at(const std::string& drm_class_dir) {
    std::error_code ec;
    for (std::filesystem::directory_iterator it(drm_class_dir, ec), end; it != end && !ec;
         it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("renderD", 0) != 0) {
            continue;
        }
        auto driver = std::filesystem::read_symlink(it->path() / "device" / "driver", ec);
        if (ec) {
            return "";
        }
        return driver.filename().string();
    }
    return "";
}

} // namespace helix
