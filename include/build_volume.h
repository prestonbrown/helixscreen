// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

/**
 * @brief Build volume dimensions from the configfile
 *
 * The extents are [stepper_*] travel, which covers the bed plus any overtravel
 * to a purge or nozzle-clean position. The declared bed is the size a
 * firmware's own config states for its bed, where it states one.
 */
struct BuildVolume {
    float x_min = 0.0f;
    float x_max = 0.0f;
    float y_min = 0.0f;
    float y_max = 0.0f;
    float z_max = 0.0f;          ///< Maximum Z height (if available)
    float declared_bed_x = 0.0f; ///< Bed X the firmware config declares (0 if none)
    float declared_bed_y = 0.0f; ///< Bed Y the firmware config declares (0 if none)
    /// The size the printer database states for a firmware that declares no bed
    /// (0 if none); see PrinterDetector::apply_nominal_build_volume().
    float nominal_x = 0.0f;
    float nominal_y = 0.0f;
    float nominal_z = 0.0f;
    /// Rectangular plate from [bed_mesh] mesh_min/mesh_max, machine space.
    /// All zero when the config declares none (no bed_mesh, or a round bed).
    float plate_x_min = 0.0f;
    float plate_x_max = 0.0f;
    float plate_y_min = 0.0f;
    float plate_y_max = 0.0f;
    /// [bed_mesh] probe points along X and Y over that plate, 0 when unknown.
    int mesh_x_count = 0;
    int mesh_y_count = 0;
    /// Room an adaptive mesh leaves around the objects, in mm.
    float mesh_adaptive_margin = 0.0f;

    /// Printable size along X and Y, for display and reporting: the declared bed
    /// where the firmware states one, else the database's nominal size, else
    /// printable_axis_span() of the travel. Detection heuristics read the raw
    /// travel and ignore both.
    float printable_x() const;
    float printable_y() const;
    /// Printable height: the database's nominal height, else the Z travel.
    float printable_z() const;
};

namespace helix {
/// Printable span of one travel range. A negative minimum that is small next to
/// the maximum is endstop overtravel (a Y endstop 14mm behind the bed homes to -14),
/// not room to print in, so the span starts at 0. A centre-origin range (a delta's
/// -100..100) keeps its full extent.
float printable_axis_span(float min, float max);

/// The [stepper_*] travel limits a configfile read found; an unset field was absent.
struct StepperTravel {
    std::optional<float> x_min;
    std::optional<float> x_max;
    std::optional<float> y_min;
    std::optional<float> y_max;
    std::optional<float> z_max;

    [[nodiscard]] bool any() const {
        return x_min || x_max || y_min || y_max || z_max;
    }

    /// Overwrites the extents of @p volume this travel found and keeps the rest.
    void apply_to(BuildVolume& volume) const {
        volume.x_min = x_min.value_or(volume.x_min);
        volume.x_max = x_max.value_or(volume.x_max);
        volume.y_min = y_min.value_or(volume.y_min);
        volume.y_max = y_max.value_or(volume.y_max);
        volume.z_max = z_max.value_or(volume.z_max);
    }
};

/// Klipper's probe x_offset/y_offset: the probe's position relative to the nozzle.
struct ProbeXYOffset {
    double x = 0.0;
    double y = 0.0;
};
} // namespace helix
