// SPDX-License-Identifier: GPL-3.0-or-later

#include "bed_dimensions.h"

#include "i_moonraker_api.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_state.h"

namespace helix {

BedDimensions bed_dimensions_from_volume(float x_min, float x_max, float y_min, float y_max) {
    const float w = x_max - x_min;
    const float h = y_max - y_min;
    if (w > 0.0f && h > 0.0f) {
        return BedDimensions{w, h, x_min, y_min};
    }
    return BedDimensions{kDefaultBedSizeMm, kDefaultBedSizeMm, 0.0f, 0.0f};
}

namespace {

/// The bed's box from the best available source; see bed_dimensions().
BedDimensions bed_box(IMoonrakerAPI* api, const PrinterState* ps) {
    if (api) {
        const auto& vol = api->hardware().build_volume();
        // Gate on the raw extent, not the derived w_mm/h_mm — a bed that
        // genuinely measures 235x235 (Ender 3, Voron 0, ...) would otherwise
        // be indistinguishable from "no data" and lose its real origin.
        if (vol.x_max > vol.x_min && vol.y_max > vol.y_min) {
            return bed_dimensions_from_volume(vol.x_min, vol.x_max, vol.y_min, vol.y_max);
        }
    }
    if (ps) {
        const auto b = ps->motion_state().get_axis_bounds();
        if (b.has_x && b.has_y) {
            return bed_dimensions_from_volume(b.x_min, b.x_max, b.y_min, b.y_max);
        }
    }
    return BedDimensions{kDefaultBedSizeMm, kDefaultBedSizeMm, 0.0f, 0.0f};
}

} // namespace

BedDimensions bed_dimensions(IMoonrakerAPI* api, const PrinterState* ps) {
    BedDimensions bed = bed_box(api, ps);
    bed.circular = api && circular_bed_kinematics(api->hardware().kinematics());
    return bed;
}

} // namespace helix
