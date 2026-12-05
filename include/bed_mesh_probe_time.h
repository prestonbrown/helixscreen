// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix {
namespace bed_mesh {

/// A scanning probe sweeps the bed in one pass, so the mesh takes about this long
/// whatever the grid.
inline constexpr int kScanningMeshMinutes = 1;

/// A touch probe stops at each point, lowers, samples and lifts; this is that cycle.
inline constexpr int kTouchSecondsPerPoint = 12;

/// The grid priced when the printer reports none: Klipper's usual 5x5 touch mesh.
inline constexpr int kAssumedMeshPoints = 25;

/**
 * @brief Whole minutes the probing part of a bed mesh takes.
 *
 * @param scanning_probe Cartographer, Beacon or eddy-current probe.
 * @param mesh_points    Points in the grid; 0 when unknown.
 */
[[nodiscard]] inline constexpr int probing_minutes(bool scanning_probe, int mesh_points) {
    if (scanning_probe) {
        return kScanningMeshMinutes;
    }
    const int points = mesh_points > 0 ? mesh_points : kAssumedMeshPoints;
    const int seconds = points * kTouchSecondsPerPoint;
    const int minutes = (seconds + 30) / 60;
    return minutes > 1 ? minutes : 1;
}

} // namespace bed_mesh
} // namespace helix
