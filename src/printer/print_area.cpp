// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_area.h"

#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_state.h"

namespace helix::tuning {

std::optional<PrintArea> print_area_of(const PrinterState& state) {
    const AxisBounds machine = state.motion_state().get_axis_bounds();
    const AxisBounds gcode = state.motion_state().get_gcode_axis_bounds();
    AreaSources src;
    src.has_axes = gcode.has_x && gcode.has_y;
    src.axis_x_min = gcode.x_min;
    src.axis_x_max = gcode.x_max;
    src.axis_y_min = gcode.y_min;
    src.axis_y_max = gcode.y_max;
    const auto& discovery = state.get_discovery();
    src.round_bed = circular_bed_kinematics(discovery.kinematics());
    const BuildVolume& volume = discovery.build_volume();
    if (volume.plate_x_max > volume.plate_x_min && volume.plate_y_max > volume.plate_y_min) {
        // The plate is declared in machine space; shift it by the same offset
        // that turns the machine axes into gcode ones.
        const float dx = gcode.x_min - machine.x_min;
        const float dy = gcode.y_min - machine.y_min;
        src.has_plate = true;
        src.plate_x_min = volume.plate_x_min + dx;
        src.plate_x_max = volume.plate_x_max + dx;
        src.plate_y_min = volume.plate_y_min + dy;
        src.plate_y_max = volume.plate_y_max + dy;
    }
    return printable_area(src);
}

} // namespace helix::tuning
