// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_BED_MESH_3D

#include "bed_mesh_projection.h"

#include <algorithm>
#include <cmath>

bed_mesh_point_3d_t bed_mesh_projection_project_3d_to_2d(double x, double y, double z,
                                                         int canvas_width, int canvas_height,
                                                         const bed_mesh_view_state_t* view) {
    bed_mesh_point_3d_t result;

    // Single precision throughout: results are whole pixels. This runs for every mesh vertex,
    // quad corner and grid line each frame, and chained double multiplies behind data-dependent
    // branches on one core of a K1 make double math on its other core wrong
    // (prestonbrown/helixscreen#2366). The double inputs convert without a multiply.
    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float fz = static_cast<float>(z);
    const float cos_z = static_cast<float>(view->cached_cos_z);
    const float sin_z = static_cast<float>(view->cached_sin_z);
    const float cos_x = static_cast<float>(view->cached_cos_x);
    const float sin_x = static_cast<float>(view->cached_sin_x);

    // Step 1: Z-axis rotation (spin around vertical axis)
    // Convention: negative angle = clockwise rotation when viewed from above
    // Use cached trig values (computed once per frame instead of per-vertex)
    float rotated_x = fx * cos_z + fy * sin_z;
    float rotated_y = -fx * sin_z + fy * cos_z;
    float rotated_z = fz;

    // Step 2: X-axis rotation (tilt up/down)
    // Standard rotation matrix around X-axis:
    //   y' = y*cos(θ) - z*sin(θ)
    //   z' = y*sin(θ) + z*cos(θ)
    // This ensures: when tilting, high-Z points move UP on screen (correct 3D perspective)
    float final_x = rotated_x;
    float final_y = rotated_y * cos_x - rotated_z * sin_x;
    float final_z = rotated_y * sin_x + rotated_z * cos_x;

    // Step 3: Transform to camera space (camera looking down -Z axis)
    // After rotation, negative final_z = farther from camera (back of scene)
    // We need: farther = larger final_z for correct perspective division
    // So: final_z = camera_distance - final_z
    final_z = static_cast<float>(view->camera_distance) - final_z;

    // Safety: Ensure we never divide by zero or negative (object behind camera)
    constexpr float kMinCameraZ = 1.0f;
    if (final_z < kMinCameraZ) {
        final_z = kMinCameraZ;
    }

    // Step 4: Perspective projection (similar triangles), then the two-finger magnify
    const float fov = static_cast<float>(view->fov_scale);
    const float zoom = static_cast<float>(view->zoom);
    float perspective_x = (final_x * fov) / final_z * zoom + static_cast<float>(view->pan_x);
    float perspective_y = (final_y * fov) / final_z * zoom + static_cast<float>(view->pan_y);

    // Step 5: Convert to screen coordinates (centered in canvas, then offset to layer position)
    // center_offset_x/y = canvas-relative centering adjustment
    // layer_offset_x/y = layer position on screen (updated every frame for animations)
    result.screen_x = static_cast<int>(static_cast<float>(canvas_width / 2) + perspective_x) +
                      view->center_offset_x + view->layer_offset_x;
    result.screen_y = static_cast<int>(static_cast<float>(canvas_height) *
                                           static_cast<float>(BED_MESH_Z_ORIGIN_VERTICAL_POS) +
                                       perspective_y) +
                      view->center_offset_y + view->layer_offset_y;
    result.depth = final_z;

    return result;
}

// NAMESPACE_OK: joins bed_mesh_projection_project_3d_to_2d, this file's global-scope API
void bed_mesh_projection_reset_zoom(bed_mesh_view_state_t* view) {
    view->zoom = BED_MESH_ZOOM_MIN;
    view->pan_x = 0.0;
    view->pan_y = 0.0;
}

// NAMESPACE_OK: joins bed_mesh_projection_project_3d_to_2d, this file's global-scope API
void bed_mesh_projection_pan(bed_mesh_view_state_t* view, double dx, double dy) {
    if (view->zoom <= BED_MESH_ZOOM_MIN) {
        return;
    }
    view->pan_x += dx;
    view->pan_y += dy;
}

// NAMESPACE_OK: joins bed_mesh_projection_project_3d_to_2d, this file's global-scope API
void bed_mesh_projection_zoom_at(bed_mesh_view_state_t* view, double factor, double anchor_x,
                                 double anchor_y, int canvas_width, int canvas_height) {
    if (!(factor > 0.0) || !std::isfinite(factor)) {
        return;
    }
    const double old_zoom = view->zoom;
    const double new_zoom = std::clamp(old_zoom * factor, BED_MESH_ZOOM_MIN, BED_MESH_ZOOM_MAX);
    if (new_zoom <= BED_MESH_ZOOM_MIN) {
        bed_mesh_projection_reset_zoom(view);
        return;
    }
    // The projection's own origin, so the anchored point maps back onto itself.
    const double ox = canvas_width / 2 + view->center_offset_x;
    const double oy = canvas_height * BED_MESH_Z_ORIGIN_VERTICAL_POS + view->center_offset_y;
    const double ratio = new_zoom / old_zoom;
    view->pan_x = (anchor_x - ox) - (anchor_x - ox - view->pan_x) * ratio;
    view->pan_y = (anchor_y - oy) - (anchor_y - oy - view->pan_y) * ratio;
    view->zoom = new_zoom;
}

#endif // HELIX_HAS_BED_MESH_3D
