// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "bed_mesh_coordinate_transform.h" // For WallBounds
#include "bed_mesh_renderer.h"             // For bed_mesh_renderer_t, bed_mesh_view_state_t

#include <lvgl/lvgl.h>

#include <cstddef>

/**
 * @file bed_mesh_overlays.h
 * @brief Grid lines, axes, labels and heatmap overlays for bed mesh visualization
 *
 * The render thread draws the wireframe and reference grids into a PixelBuffer.
 * Text and the 2D heatmap's touch overlay need LVGL's font engine, so the
 * widget's draw callback draws those on the main thread on top of the blitted frame.
 */

namespace helix {
namespace mesh {

class PixelBuffer;

/**
 * @brief Printer-bed extent of the reference grids and its world transform
 *
 * The one place that decides the grid extent: the bed bounds once
 * bed_mesh_renderer_set_bounds() has run, else the mesh index grid at BED_MESH_SCALE.
 */
struct BedExtent {
    double x_min_mm, x_max_mm, y_min_mm, y_max_mm; ///< Bed range in printer mm
    double center_x, center_y;                     ///< Bed center in printer mm
    double coord_scale;                            ///< World units per mm
    double half_width, half_height;                ///< Bed half-size in world units
    WallBounds walls;                              ///< Floor/ceiling at the current z_scale
    bool circular;                                 ///< Round bed: the inscribed circle
};

BedExtent compute_bed_extent(const bed_mesh_renderer_t* renderer);

/**
 * @brief Where the reference grids stand, in printer mm
 *
 * Grid lines and tick labels fall on multiples of the grid spacing inside the
 * bed. A rectangular bed's floor and walls end on the outermost of those lines;
 * a round bed's walls stand at the bed edges, tangent to its circle, so the
 * circle never pokes out past them.
 */
struct ReferenceGridFrame {
    double edge_x_min, edge_x_max, edge_y_min, edge_y_max; ///< Floor rectangle / wall positions
    double line_x_first, line_x_last, line_y_first, line_y_last; ///< First and last grid multiple
};

ReferenceGridFrame reference_grid_frame(const BedExtent& ext);

/**
 * @brief Cell layout of the 2D heatmap within the canvas (canvas-local pixels)
 *
 * N probe points per axis give N-1 cells. `valid` is false below a 2x2 mesh.
 */
struct HeatmapLayout {
    bool valid;
    int grid_x, grid_y;   ///< Top-left of the first cell
    int cell_w, cell_h;   ///< Cell size, at least 1px
    int cells_x, cells_y; ///< Cell count per axis
};

HeatmapLayout compute_heatmap_layout(int rows, int cols, int canvas_width, int canvas_height);

/**
 * @brief Render axis labels (X, Y, Z indicators) on the main thread
 *
 * X and Y sit at the middle of their axis, just outside the grid edge; Z sits
 * above the ceiling of the front-left corner.
 */
void render_axis_labels(lv_layer_t* layer, const bed_mesh_renderer_t* renderer, int canvas_width,
                        int canvas_height);

/**
 * @brief Render numeric tick labels on X, Y, and Z axes on the main thread
 *
 * Millimeter labels at the reference-grid spacing along X and Y, and probe
 * heights (with the Z display offset added back) along Z.
 */
void render_numeric_axis_ticks(lv_layer_t* layer, const bed_mesh_renderer_t* renderer,
                               int canvas_width, int canvas_height);

/**
 * @brief Which of a list of text boxes to draw so that no two drawn ones overlap
 *
 * Boxes come in priority order: each is kept unless it overlaps an earlier kept box.
 * Boxes that only touch do not overlap. Pure; used for the 3D view's axis numbers.
 *
 * @param boxes Inclusive-coordinate boxes (lv_area_t), highest priority first
 * @param count Number of boxes
 * @param keep  Out: keep[i] is true when boxes[i] is drawn; `count` entries
 */
void select_non_overlapping_boxes(const lv_area_t* boxes, size_t count, bool* keep);

/**
 * @brief Draw the 2D heatmap's border, touched-cell highlight and Z tooltip
 *
 * Runs on the main thread over the blitted heatmap frame.
 *
 * @param layout Layout of the frame being shown
 * @param offset_x, offset_y Widget's absolute screen position
 */
void render_heatmap_overlay(lv_layer_t* layer, const bed_mesh_renderer_t* renderer,
                            const HeatmapLayout& layout, int offset_x, int offset_y);

/**
 * @brief Render grid lines on mesh surface into a pixel buffer
 *
 * @param line_r, line_g, line_b Grid line color (pre-fetched from theme)
 */
void render_grid_lines(PixelBuffer& buf, const bed_mesh_renderer_t* renderer, int canvas_width,
                       int canvas_height, uint8_t line_r, uint8_t line_g, uint8_t line_b);

/**
 * @brief Render reference grids (floor, back wall, left wall) into a pixel buffer
 *
 * Uses the bed extent, so the mesh floats inside. Draw before the mesh surface
 * so the surface occludes it.
 *
 * @param line_r, line_g, line_b Grid line color (pre-fetched from theme)
 */
void render_reference_grids(PixelBuffer& buf, const bed_mesh_renderer_t* renderer, int canvas_width,
                            int canvas_height, uint8_t line_r, uint8_t line_g, uint8_t line_b);

} // namespace mesh
} // namespace helix
