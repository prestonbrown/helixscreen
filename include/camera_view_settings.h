// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How each of a printer's cameras is shown.
//
// Rotation and flips belong to the camera, not to any one view: they are saved
// in HelixScreen's settings under the printer, keyed by webcam name, and every
// view of that camera reads them here. Moonraker's webcam entries are never
// written. Main thread only.

#include "moonraker_types.h"

#include <optional>
#include <string>
#include <vector>

namespace helix {

/// One camera's rotation and flips.
struct CameraViewSetting {
    int rotation = 0; ///< 0, 90, 180 or 270
    bool flip_h = false;
    bool flip_v = false;
};

namespace camera_views {

/// The saved entry of camera @p name on @p printer_id ("" = the active printer).
[[nodiscard]] std::optional<CameraViewSetting> saved(const std::string& name,
                                                     const std::string& printer_id = {});

/// Save camera @p name's entry on the active printer.
void save(const std::string& name, const CameraViewSetting& setting);

/// The user's setting for @p cam: the saved entry, else Moonraker's rotation
/// with no flips.
[[nodiscard]] CameraViewSetting setting_for(const WebcamInfo& cam,
                                            const std::string& printer_id = {});

/// What a view of @p cam draws: setting_for(), each flip XORed with Moonraker's.
[[nodiscard]] CameraViewSetting view_of(const WebcamInfo& cam, const std::string& printer_id = {});

/// The camera the print screen was last switched to on the active printer, or
/// "" for the automatic pick. A camera that is gone stays remembered: the view
/// falls back meanwhile.
[[nodiscard]] std::string print_screen_camera();
void set_print_screen_camera(const std::string& name);

/// Move rotation and flips held by Camera tiles' configs to their cameras, once
/// @p cams, the printer's webcam list, is known. A tile naming a camera moves to
/// that name; an Automatic tile to the automatic pick, and keeps its values
/// while there is none. A camera that already has an entry keeps it.
void adopt_tile_settings(const std::vector<WebcamInfo>& cams);

} // namespace camera_views
} // namespace helix
