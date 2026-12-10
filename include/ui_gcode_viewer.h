// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_exclude_object_badges.h"

#include "fit_check.h"
#include "gcode_pause_scan.h"

#include <lvgl/lvgl.h>

#ifdef __cplusplus
namespace helix {

/**
 * @brief Loading state for async file parsing
 */
enum class GcodeViewerState {
    Empty,   ///< No file loaded
    Loading, ///< File is being parsed
    Loaded,  ///< File loaded and ready to render
    Error    ///< Error during loading
};

/**
 * @brief Render mode for G-code visualization
 *
 * Controls which renderer is used for displaying G-code:
 * - Auto: Uses GLES 3D if available, falls back to 2D layer view.
 *         Can be overridden via HELIX_GCODE_MODE env var.
 * - Render3D: Forces 3D GLES renderer (isometric ribbon view with full camera control).
 * - Layer2D: Forces the 2D software renderer (orthographic corner view)
 *
 * Environment variable override (checked at widget creation):
 * - HELIX_GCODE_MODE=3D  -> Use 3D GLES renderer
 * - HELIX_GCODE_MODE=2D  -> Use 2D layer view (explicit)
 * - Not set              -> Auto-detect
 */
enum class GcodeViewerRenderMode {
    Auto,     ///< Auto-select (GLES 3D if available, else 2D)
    Render3D, ///< Force 3D GLES renderer
    Layer2D   ///< Force 2D orthographic layer view
};

/**
 * @brief Camera preset views
 */
enum class GcodeViewerPresetView {
    Isometric, ///< Default isometric view (45 deg, 30 deg)
    Top,       ///< Top-down view
    Front,     ///< Front view
    Side       ///< Side view (right)
};

} // namespace helix
#endif

namespace helix::ui {

/**
 * @file ui_gcode_viewer.h
 * @brief Custom LVGL widget for 3D G-code visualization
 *
 * Provides an interactive 3D viewer widget for G-code files. Integrates
 * GCodeParser, GCodeCamera, the 2D GCodeLayerRenderer and, on ENABLE_GLES_3D
 * builds, the 3D GCodeGLESRenderer.
 *
 * Features:
 * - 2D isometric and (GLES builds) 3D rendering of toolpaths
 * - Interactive camera control (rotate, pan, zoom)
 * - Layer filtering and LOD support
 * - Object highlighting for Klipper exclusion
 * - Touch gesture handling
 *
 * Usage:
 * @code
 *   lv_obj_t* viewer = gcode_viewer_create(parent);
 *   gcode_viewer_load_file(viewer, "/path/to/file.gcode");
 * @endcode
 */

/**
 * @brief Callback invoked when async file loading completes
 * @param viewer The viewer widget that finished loading
 * @param user_data User data pointer passed during callback registration
 * @param success true if loading succeeded, false on error
 */
typedef void (*gcode_viewer_load_callback_t)(lv_obj_t* viewer, void* user_data, bool success);

/**
 * @brief Create G-code viewer widget
 * @param parent Parent LVGL object
 * @return Widget object or NULL on failure
 *
 * Creates a custom widget with transparent background and custom drawing.
 * Widget handles its own rendering via draw event callbacks.
 */
lv_obj_t* gcode_viewer_create(lv_obj_t* parent);

/**
 * @brief Load G-code file from path
 * @param obj Viewer widget
 * @param file_path Path to G-code file
 *
 * Asynchronously parses the file in background. Use state callback
 * to be notified when loading completes.
 */
void gcode_viewer_load_file(lv_obj_t* obj, const char* file_path);

/**
 * @brief Set callback to be invoked when async file loading completes
 * @param obj Viewer widget
 * @param callback Callback function (NULL to clear)
 * @param user_data User data passed to callback
 *
 * The callback will be invoked from the main LVGL thread after async
 * geometry building completes. Use this to update UI elements that
 * depend on the loaded file data.
 *
 * Only the newest gcode_viewer_load_file() reports: a load superseded by a
 * later one never invokes the callback, on success or on failure.
 */
void gcode_viewer_set_load_callback(lv_obj_t* obj, gcode_viewer_load_callback_t callback,
                                    void* user_data);

/**
 * @brief Register a one-shot callback that fires when the viewer first has
 *        real content on its canvas (not during VBO upload / parse, not on a
 *        skipped or failed frame).
 *
 * In 2D mode that is the ghost copy landing on the canvas — the progressive
 * solid build keeps drawing visibly afterwards. In 3D mode it is the first
 * complete GPU render.
 *
 * Callers that overlay a thumbnail on top of the viewer use this to defer
 * hiding the thumbnail until the viewer actually has pixels to show.
 *
 * The callback is invoked deferred (UpdateQueue), not inside the draw pass, so
 * it may safely write subjects and hide widgets. Pass a null callback to
 * unregister — required from any teardown that outlives the viewer widget, or
 * the stored user_data pointer and whatever it owns (subjects, `this`) are
 * dangling by the time the next frame renders.
 *
 * @param obj       Viewer widget
 * @param callback  Fires once with success=true when the first real content
 *                  renders, or nullptr to unregister
 * @param user_data Passed through to the callback
 */
void gcode_viewer_set_first_frame_callback(lv_obj_t* obj, gcode_viewer_load_callback_t callback,
                                           void* user_data);

/**
 * @brief Reports whether the viewer is drawing in 3D or 2D.
 *
 * Fires, deferred (UpdateQueue), after the first draw and then whenever the
 * drawn path changes: the user's mode, the memory budget forcing 2D for a file,
 * or the GPU path giving up (init failure, fatal GL error, too slow to rotate).
 */
typedef void (*gcode_viewer_render_path_callback_t)(lv_obj_t* viewer, void* user_data,
                                                    bool drawn_3d);

/**
 * @brief Register the render-path callback (see gcode_viewer_render_path_callback_t).
 *
 * The next draw reports the current path. Pass a null callback to unregister,
 * from any teardown that outlives the viewer widget, as with
 * gcode_viewer_set_first_frame_callback().
 */
void gcode_viewer_set_render_path_callback(lv_obj_t* obj,
                                           gcode_viewer_render_path_callback_t callback,
                                           void* user_data);

/**
 * @brief Frame this viewer's render the way the slicer thumbnail beside it is
 *        framed (THUMBNAIL_PARITY, include/gcode_projection.h).
 *
 * Parity fits the model into the square the thumbnail occupies — lifted 12%,
 * model centre at 55% — so swapping thumbnail for render is not a visible
 * jump in size or position, and the metadata strip neither shrinks nor shifts
 * the model. Set before the first load; takes effect on the renderers' next
 * fit. The print-file detail view enables this; the print-status preview card
 * keeps STANDARD framing.
 *
 * @param obj     Viewer widget
 * @param enabled true for THUMBNAIL_PARITY framing, false for STANDARD
 */
void gcode_viewer_set_thumbnail_parity(lv_obj_t* obj, bool enabled);

/**
 * @brief Clear loaded G-code
 * @param obj Viewer widget
 *
 * Frees internal G-code data and resets to empty state.
 */
void gcode_viewer_clear(lv_obj_t* obj);

/**
 * @brief Clear every live G-code viewer widget process-wide
 *
 * Iterates the internal registry of created viewers and calls
 * gcode_viewer_clear() on each. Used by the memory pressure responder
 * to release ParsedGCodeFile + renderer geometry on every active viewer
 * (print_status + print_select_detail) when the system goes low on memory.
 * Also discards any parked detail-to-print-status handoff slot.
 *
 * Safe to call from the main thread only.
 */
void gcode_viewer_clear_all_active();

/**
 * @brief Park parsed G-code data from @p source_viewer for one-shot adoption.
 *
 * Moves ParsedGCodeFile + PauseScanPtr (or an open GCodeStreamingController)
 * out of @p source_viewer into a single parked slot keyed by @p file_key and
 * clears @p source_viewer to Empty, keeping at most one copy in RAM.
 * 3D RibbonGeometry is NOT transferred; the adopting viewer builds its own.
 *
 * The parked slot drops automatically on filename mismatch, failed/cancelled
 * print start (gcode_viewer_discard_handoff), 15s expiry, memory pressure
 * (gcode_viewer_clear_all_active), or shutdown/printer switch.
 *
 * @return true if @p source_viewer held Loaded data and was parked; false
 *         otherwise (@p source_viewer is left untouched on false).
 */
bool gcode_viewer_park_handoff(lv_obj_t* source_viewer, const std::string& file_key,
                               const std::string& local_path = {});

/**
 * @brief Park only a downloaded temp-file lease under @p file_key when no
 *        parsed viewer payload is available (e.g. Thumbnail Only or viewer
 *        still loading), governed by the same 15s expiry / discard / pressure /
 *        shutdown drop rules so the file is never leaked.
 */
bool gcode_viewer_park_file_handoff(const std::string& file_key, const std::string& local_path);

/**
 * @brief True if any handoff slot (parsed or file-only) is currently parked.
 */
bool gcode_viewer_has_handoff();

/**
 * @brief True if a parked handoff slot currently matches @p file_key.
 */
bool gcode_viewer_has_handoff_for(const std::string& file_key);

/**
 * @brief Adopt the parked handoff slot into @p dest_viewer if its key matches.
 *
 * On match, installs the moved parsed data (or streaming controller) into
 * @p dest_viewer, kicks an on-demand 3D build when 3D mode is active, fires the
 * registered load callback, and optionally writes the backing temp file path to
 * @p adopted_local_path. On key mismatch, discards the stale slot and returns
 * false.
 */
bool gcode_viewer_adopt_handoff(lv_obj_t* dest_viewer, const std::string& file_key,
                                std::string* adopted_local_path = nullptr);

/**
 * @brief Discard any parked handoff slot immediately and reclaim its temp file
 *        if no other owner holds a lease on it.
 */
void gcode_viewer_discard_handoff();

/**
 * @brief Install a callback invoked when this viewer is cleared
 *
 * Fires from inside gcode_viewer_clear() (and therefore also from
 * gcode_viewer_clear_all_active()). The owning panel uses this to flip
 * its mode subject back to thumbnail so the user doesn't see a transparent
 * rectangle where the rendered model used to be.
 *
 * Set during panel widget setup; auto-fired on every clear thereafter.
 */
typedef void (*gcode_viewer_clear_cb_t)(lv_obj_t* viewer, void* user_data);
void gcode_viewer_set_clear_callback(lv_obj_t* obj, gcode_viewer_clear_cb_t cb, void* user_data);

/**
 * @brief Query whether the viewer currently holds renderable geometry
 *
 * Returns true after a successful load_file, false after
 * gcode_viewer_clear() or before any load (and false if @p obj is null).
 * Used by the print status panel to reconcile the preview against the real
 * widget state on re-entry instead of trusting intent bools.
 *
 * @param obj Viewer widget (may be null)
 * @return true if geometry is loaded and renderable
 */
bool gcode_viewer_has_content(lv_obj_t* obj);

// ==============================================
// Rendering Pause Control
// ==============================================

/**
 * @brief Pause or resume rendering
 * @param obj Viewer widget
 * @param paused true to pause rendering (skip draw callbacks), false to resume
 *
 * When paused, the draw callback returns immediately without performing
 * any 3D rendering. Use this to stop rendering when the viewer is
 * not visible (panel navigated away, obscured by overlay, or in thumbnail mode).
 *
 * Resuming triggers an immediate invalidate to refresh the view.
 */
void gcode_viewer_set_paused(lv_obj_t* obj, bool paused);

/**
 * @brief Check if rendering is paused
 * @param obj Viewer widget
 * @return true if rendering is currently paused
 */
bool gcode_viewer_is_paused(lv_obj_t* obj);

/**
 * @brief Force a full redraw of the viewer
 *
 * Marks the cached frame stale (3D renderer's frame_dirty_, 2D's last-render
 * state) and invalidates the widget so DRAW_POST regenerates the image from
 * scratch. Use on display wake — the cached-blit fast path can leave a blank
 * widget when LVGL's image cache is invalidated by the framebuffer unblank.
 */
void gcode_viewer_force_redraw(lv_obj_t* obj);

// ==============================================
// Render Mode Control
// ==============================================

/**
 * @brief Set render mode (AUTO, 3D, or 2D Layer view)
 * @param obj Viewer widget
 * @param mode Render mode to use
 *
 * - AUTO: Uses GLES 3D if available, falls back to 2D layer view
 * - 3D: Forces 3D GLES renderer with full camera control
 * - 2D_LAYER: Forces the 2D software renderer (orthographic corner view, fast on AD5M)
 *
 * Default is AUTO. Settings are persisted in SettingsManager.
 */
void gcode_viewer_set_render_mode(lv_obj_t* obj, helix::GcodeViewerRenderMode mode);

/**
 * @brief Check if currently using 2D layer renderer
 * @param obj Viewer widget
 * @return true if 2D layer renderer is active (either forced or via AUTO fallback)
 */
bool gcode_viewer_is_using_2d_mode(lv_obj_t* obj);

/**
 * @brief Did the viewer's last load stop because the preview would cost too much CPU?
 *
 * Such a load reports failure to the load callback like any other, but it is the
 * preview gate working, not an error: the caller shows its thumbnail and logs at
 * info level.
 */
bool gcode_viewer_load_skipped_for_cost(lv_obj_t* obj);

/**
 * @brief Disable streaming mode for this viewer instance.
 *
 * When disabled, large files will use full-load + budget system instead of
 * streaming 2D layer renderer. Use for detail panel previews where 3D is
 * preferred and 2D streaming is not useful.
 */
void gcode_viewer_disable_streaming(lv_obj_t* obj);

// ==============================================
// Camera Controls
// ==============================================

/**
 * @brief Reset camera to default view
 * @param obj Viewer widget
 */
void gcode_viewer_reset_camera(lv_obj_t* obj);

// ==============================================
// Print Progress / Ghost Layer Visualization
// ==============================================

/**
 * @brief Set print progress layer for ghost visualization
 * @param obj Viewer widget
 * @param current_layer Layer index representing current print progress.
 *                      Layers 0..current_layer render solid (printed).
 *                      Layers current_layer+1..max render as dimmed ghost (unprinted).
 *                      Set to -1 to disable ghost mode (render all solid).
 *
 * This enables a two-pass rendering mode useful for visualizing print progress
 * during a print job. The "ghost" layers appear dimmed/faded to indicate
 * they haven't been printed yet.
 *
 * Performance: Layer changes are instant (<1ms) - no geometry rebuild needed.
 */
void gcode_viewer_set_print_progress(lv_obj_t* obj, int current_layer);

/**
 * @brief Name the widget that covers the bottom of this viewer.
 * @param obj      Viewer widget
 * @param occluder Overlapping widget (the translucent metadata strip), or null
 *                 to clear
 *
 * The viewer measures the real overlap on every draw and derives its vertical
 * shift from that plus the model's fitted height, so the framing follows
 * breakpoints, orientation, and the strip growing at runtime with no repush.
 * Layouts where the strip sits flush BELOW the preview measure zero overlap and
 * get no shift, which is the correct answer there.
 *
 * The reference is dropped by the occluder's own LV_EVENT_DELETE, so callers do
 * not have to unwire it during teardown.
 *
 * @see helix::gcode::compute_content_offset_y() for the rule being applied.
 */
void gcode_viewer_set_bottom_occluder(lv_obj_t* obj, lv_obj_t* occluder);

/**
 * @brief Get maximum layer index in current geometry
 * @param obj Viewer widget
 * @return Max layer index (0-based), or -1 if no geometry loaded
 */
int gcode_viewer_get_max_layer(lv_obj_t* obj);

// ==============================================
// Statistics
// ==============================================

/**
 * @brief Get loaded filename
 * @param obj Viewer widget
 * @return Filename string or NULL if no file loaded
 *
 * Returns the filename from the loaded G-code file. String is valid
 * until next file load.
 */
const char* gcode_viewer_get_filename(lv_obj_t* obj);

/**
 * @brief Get number of layers in loaded file
 * @param obj Viewer widget
 * @return Layer count or 0 if no file loaded
 */
int gcode_viewer_get_layer_count(lv_obj_t* obj);

// ==============================================
// LVGL XML Component Registration
// ==============================================

/**
 * @brief Register gcode_viewer widget with LVGL XML system
 *
 * Must be called during application initialization before loading any XML
 * that uses the <gcode_viewer> tag. Typically called from main() or ui_init().
 *
 * After registration, the widget can be used in XML like:
 * @code{.xml}
 *   <gcode_viewer name="my_viewer" width="100%" height="100%"/>
 * @endcode
 */
void gcode_viewer_register(void);

} // namespace helix::ui

#ifdef __cplusplus

// ==============================================
// C++ API Extensions
// ==============================================

#include <cstdint>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace helix::ui {

/**
 * @brief Hand the next load the HelixPrint plugin's layer index sidecar for its file
 *
 * A streaming load builds its layer index from it instead of reading the
 * whole file first (GCodeStreamingController::set_layer_index_sidecar); a
 * full load ignores it. The next gcode_viewer_load_file() consumes it.
 */
void gcode_viewer_set_layer_index_sidecar(lv_obj_t* obj, std::string sidecar);

/// Whether loading @p file_path into this viewer would stream, the only load
/// that uses a layer index sidecar. False for an object that is not a viewer.
bool gcode_viewer_would_stream(lv_obj_t* obj, const std::string& file_path);

/**
 * @brief Set per-tool AMS color overrides for multi-color prints
 * @param obj Viewer widget
 * @param colors Vector of RGB colors indexed by tool (0xRRGGBB)
 *
 * Overrides slicer-embedded colors with real AMS filament colors.
 * For 3D: updates geometry palette and triggers VBO re-upload.
 * For 2D: replaces tool_palette_ entries; resolves at render time.
 */
void gcode_viewer_set_tool_colors(lv_obj_t* obj, const std::vector<uint32_t>& colors);

/**
 * @brief Apply AMS filament colors to the viewer from AmsState
 * @param obj Viewer widget
 * @return true if AMS colors were applied, false if no AMS backend or all defaults
 *
 * Reads the current AMS tool-to-slot mapping and applies slot colors.
 * Shared by print status panel and print file detail view.
 */
bool gcode_viewer_apply_ams_tool_colors(lv_obj_t* obj);

/**
 * @brief Set highlighted objects (multi-select support)
 * @param obj Viewer widget
 * @param object_names Set of object names to highlight (empty to clear all)
 *
 * Allows multiple objects to be highlighted simultaneously. Objects in the set
 * will be rendered with brightened colors and bounding box wireframes.
 */
void gcode_viewer_set_highlighted_objects(lv_obj_t* obj,
                                          const std::unordered_set<std::string>& object_names);

/**
 * @brief Set excluded objects
 * @param obj Viewer widget
 * @param object_names Set of object names that are excluded from print
 *
 * Excluded objects are rendered with a red/orange strikethrough style at
 * reduced opacity to indicate they won't be printed. Use this to sync the
 * visual state with Klipper's exclude_object feature.
 */
void gcode_viewer_set_excluded_objects(lv_obj_t* obj,
                                       const std::unordered_set<std::string>& object_names);

/**
 * @brief Numbered badges drawn over each object while exclude mode is open
 * @param obj Viewer widget
 * @param badges From helix::ui::compute_object_badges(); empty hides them
 *
 * Drawn after the 2D/3D render at each anchor's projected point, so they follow
 * pan, zoom and rotation. A tap on a badge picks the object it labels.
 */
void gcode_viewer_set_object_badges(lv_obj_t* obj, std::vector<helix::ui::ObjectBadge> badges);

/**
 * @brief Whether a tap on an excluded badge picks its object
 *
 * Print details sets this while exclude mode is open, so a pick can be undone
 * from the render. Off by default.
 */
void gcode_viewer_set_excluded_badges_pickable(lv_obj_t* obj, bool pickable);

/**
 * @brief Callback type for object tap events
 * @param viewer The viewer widget
 * @param object_name Name of the tapped object (empty if no object hit)
 * @param user_data User-provided context
 */
typedef void (*gcode_viewer_object_tap_callback_t)(lv_obj_t* viewer, const char* object_name,
                                                   void* user_data);

/**
 * @brief Register callback for object tap events
 * @param obj Viewer widget
 * @param callback Function to call when an object is tapped (NULL to clear)
 * @param user_data User data passed to callback
 *
 * The callback is invoked when user taps on an object in the 3D view.
 * Use this to implement exclude object confirmation UI.
 */
void gcode_viewer_set_object_tap_callback(lv_obj_t* obj,
                                          gcode_viewer_object_tap_callback_t callback,
                                          void* user_data);

/**
 * @brief Callback type for object long-press events
 * @param viewer The viewer widget
 * @param object_name Name of the long-pressed object (empty if no object hit)
 * @param user_data User-provided context
 *
 * Long-press is triggered after holding for 500ms without moving.
 */
typedef void (*gcode_viewer_object_long_press_callback_t)(lv_obj_t* viewer, const char* object_name,
                                                          void* user_data);

/**
 * @brief Register callback for object long-press events
 * @param obj Viewer widget
 * @param callback Function to call when an object is long-pressed (NULL to clear)
 * @param user_data User data passed to callback
 *
 * The callback is invoked when user long-presses (500ms) on an object without moving.
 * Use this to implement the exclude object confirmation flow - long-press to exclude
 * is more intentional than tap, preventing accidental exclusions.
 */
void gcode_viewer_set_object_long_press_callback(lv_obj_t* obj,
                                                 gcode_viewer_object_long_press_callback_t callback,
                                                 void* user_data);

// ==============================================
// Parsed Data Access
// ==============================================

} // namespace helix::ui

namespace helix::gcode {
struct ParsedGCodeFile;
} // namespace helix::gcode

namespace helix::ui {

/**
 * @brief Get the parsed G-code file data from the viewer
 * @param obj Viewer widget
 * @return Pointer to parsed G-code file, or nullptr if no data loaded or segments cleared
 *
 * The returned pointer is valid as long as the viewer widget exists and has data loaded.
 * In streaming mode, this returns nullptr (streaming mode doesn't hold the full file).
 */
const helix::gcode::ParsedGCodeFile* gcode_viewer_get_parsed_file(lv_obj_t* obj);

/**
 * @brief The set of tools the loaded file actually prints with.
 *
 * Mode-independent: full-load reads ParsedGCodeFile::tools_used_indices, streaming reads the
 * used-tool set the layer index accumulates during its scan. Callers that went
 * straight to the parsed file got an empty answer on every streamed file — and
 * a tool changer (Snapmaker U1, 961MB RAM) streams everything above a few MB,
 * so on that printer it was empty on every large print and the whole model
 * rendered in one tool's colour.
 *
 * Both halves answer identically, including ParsedGCodeFile's single-extruder
 * convention: a file with a colour palette but no `Tn` at all reports {0}.
 *
 * @param obj Viewer widget
 * @return Logical tool indices, or empty when nothing is loaded / the file
 *         names no tools and carries no palette.
 */
std::set<int> gcode_viewer_get_tools_used(lv_obj_t* obj);

/**
 * @brief The loaded file's model box, for the file-fits-printer check.
 *
 * Mode-independent like the tool queries: the full parse's global bounding
 * box, or the extents the streaming layer index accumulates. Both cover the
 * extruding moves outside purge and wipe-tower geometry, in G-code coordinates.
 *
 * @param obj Viewer widget
 * @return nullopt when nothing is loaded or nothing extruded.
 */
std::optional<helix::FitBox> gcode_viewer_get_model_bounds(lv_obj_t* obj);

/**
 * @brief The scheduled pauses and layer marks of the loaded file, with its
 *        progress axis.
 *
 * Mode-independent like the tool queries: the streaming layer-index scan and
 * the full-load parse loop both collect them on the pass they already make
 * over the file (see gcode_pause_scan.h). The axis says which function of the
 * file its progress bar fills on, so the caller can place each marker on the
 * axis the bar actually uses.
 *
 * @param obj Viewer widget
 * @return The shared scan (empty lists = pause-free file), or null when
 *         nothing is loaded, so callers degrade to no markers.
 */
helix::gcode::PauseScanPtr gcode_viewer_get_pause_scan(lv_obj_t* obj);

/**
 * @brief Adopt the viewer's recovered palette into @p colors when @p colors is
 *        empty, and say whether it did.
 *
 * The backfill both print surfaces need, in one place. Moonraker's metadata
 * omits filament_colors for several slicer/firmware combinations (every
 * OrcaSlicer file on a K2 Plus, and the Snapmaker variants), and the panel's
 * cached-G-code fast path skips the metadata fetch entirely — but the viewer has
 * read the file either way, so it can answer when the metadata could not.
 *
 * A no-op when @p colors is already populated: metadata, when present, is the
 * file's own statement and outranks anything recovered afterwards.
 *
 * @param obj    Viewer widget (null-safe).
 * @param colors Per-tool palette to fill in place.
 * @return true if @p colors was empty and has now been filled — the caller's cue
 *         to redo whatever it derived from an empty palette.
 */
bool gcode_viewer_adopt_palette_if_empty(lv_obj_t* obj, std::vector<std::string>& colors);

/**
 * @brief How far along the viewer's current load is, 0.0 to 1.0.
 *
 * Only the streaming path can answer: it scans the whole file to build a layer
 * index before anything can render, and on a large file that dominates the
 * wait (a 133MB / 5M-line print took 69s on a K2 Plus). The full-load path has
 * no equivalent checkpoint and reports 0.0 while it works.
 *
 * @param obj Viewer widget
 * @return Progress fraction; 1.0 when idle or complete, 0.0 when unknown.
 */
float gcode_viewer_get_load_progress(lv_obj_t* obj);

/**
 * @brief Advance a hidden 2D preview's build; true once it can be revealed.
 *
 * The viewer normally builds as a side effect of being drawn, so a widget kept
 * hidden until it has real content would never start. A caller that stacks a
 * thumbnail over the viewer and swaps on readiness drives this from a timer
 * instead, then shows the viewer when it returns true.
 *
 * 2D only, and it returns false for a 3D viewer rather than claiming
 * readiness: 3D uploads its VBOs during the draw pass, so it is never hidden
 * and reveals from its own first-frame callback instead.
 *
 * @param obj Viewer widget
 * @return true when there is content worth swapping in.
 */
bool gcode_viewer_pump_offscreen_2d(lv_obj_t* obj);

/// Shortest gap between two frame requests of a hidden 3D viewer.
inline constexpr uint32_t k3dHiddenPostMinMs = 5000;
/// hidden_3d_last_layer before a hidden 3D viewer's first request.
inline constexpr int kNoHidden3dPost = INT32_MIN;

/**
 * @brief Should a hidden 3D viewer ask its renderer for a frame now?
 *
 * Only when the print's layer moved since the last request, or no frame of
 * this scene exists yet, and no sooner than k3dHiddenPostMinMs after the last
 * request. The first request (@p last_layer == kNoHidden3dPost) goes at once.
 *
 * @param now        current tick (ms)
 * @param last       tick of the last request
 * @param layer      the layer the frame would show
 * @param last_layer the layer last requested, or kNoHidden3dPost
 * @param has_frame  a frame of the current scene is installed
 */
constexpr bool should_post_hidden_3d(uint32_t now, uint32_t last, int layer, int last_layer,
                                     bool has_frame) {
    if (last_layer == kNoHidden3dPost) {
        return true;
    }
    return (layer != last_layer || !has_frame) && (now - last) >= k3dHiddenPostMinMs;
}

/**
 * @brief Keep a hidden preview's render up with the print.
 *
 * 2D: gcode_viewer_pump_offscreen_2d(), then the renderer follows the print
 * progress layer (every layer when none is set) and runs one progressive step
 * with no draw pass. 3D: a frame request to the renderer's worker, throttled
 * by should_post_hidden_3d(); a renderer that has failed flips the viewer to
 * 2D. A paused viewer still advances this way.
 *
 * @return true when the render has content to show.
 */
bool gcode_viewer_pump_offscreen_progress(lv_obj_t* obj);

/**
 * @brief Draw the viewer's current frame, cropped to the model, scaled into
 *        @p dest (contain fit), from whichever renderer is in use.
 *
 * Reads the renderer at the call and keeps no pointer to it. Never resizes
 * the viewer's own buffers.
 *
 * @return false when the viewer has no renderer or nothing drawable yet.
 */
bool gcode_viewer_draw_frame(lv_obj_t* obj, lv_layer_t* layer, const lv_area_t& dest);

/// The renderer in use's frame_version(), or 0 without one. Equal values from
/// the same renderer mean the same picture.
uint32_t gcode_viewer_frame_version(lv_obj_t* obj);

/// The renderer in use has a frame worth showing: the 2D renderer's first
/// output, or an installed 3D frame of the current geometry.
bool gcode_viewer_has_first_frame(lv_obj_t* obj);

/**
 * @brief Can another surface show a viewer's frames?
 *
 * 2D always. 3D only with a renderer that has not failed, and never on a
 * constrained device: a 3D render held for the whole print keeps its VBOs
 * and readback resident, which such a device cannot spare. The same rule
 * decides whether the tile is ready and whether a hidden viewer renders.
 *
 * @param is_2d       the viewer renders in 2D
 * @param renderer_ok the 3D renderer exists and has not failed
 * @param constrained MemoryInfo::is_constrained_device()
 */
constexpr bool frames_shareable(bool is_2d, bool renderer_ok, bool constrained) {
    return is_2d || (renderer_ok && !constrained);
}

/// frames_shareable() for this viewer.
bool gcode_viewer_shares_frames(lv_obj_t* obj);

/// A 3D viewer whose renderer has failed goes on in 2D now, as its next draw
/// would. For a hidden viewer, which has no draw to notice the failure.
/// @return true when the viewer's 3D renderer has failed.
bool gcode_viewer_apply_pending_fallback(lv_obj_t* obj);

// ==============================================
// Test Seam
// ==============================================

} // namespace helix::ui

#include <memory>

namespace helix::gcode {
class GCodeLayerRenderer;
class GCodeGLESRenderer;
} // namespace helix::gcode

namespace helix::test_access {
/**
 * @brief Run the viewer's budget-forced 2D fallback over @p file.
 *
 * Production reaches that branch only when GeometryBudgetManager refuses to
 * build 3D geometry for a file, which a test on a machine with free memory
 * cannot arrange. This enters the same branch body with @p file standing in for
 * the completed load, and takes ownership of it the way a load does.
 *
 * @return the 2D renderer the fallback left on the viewer, or nullptr if it
 *         created none.
 */
const helix::gcode::GCodeLayerRenderer*
gcode_viewer_budget_force_2d(lv_obj_t* viewer, std::unique_ptr<helix::gcode::ParsedGCodeFile> file);

/// Hand @p file to the viewer as a completed full load that built no 3D
/// geometry, the state a file loaded in 2D is in.
void gcode_viewer_install_loaded_file(lv_obj_t* viewer,
                                      std::unique_ptr<helix::gcode::ParsedGCodeFile> file);

/// Wait for the viewer's build thread to finish without cancelling it, so the
/// result it queued is still delivered.
void gcode_viewer_wait_for_build(lv_obj_t* viewer);

/// The per-tool AMS color overrides the viewer has pushed at its renderers
/// (0xRRGGBB by tool); empty when they are on the file's own slicer palette.
std::vector<uint32_t> gcode_viewer_tool_colors(lv_obj_t* viewer);

/// Drop those overrides and return to the file's own colors. No-op when none
/// are applied. set_tool_colors() cannot express this: an empty vector means
/// "nothing knowable" to every layer below.
void gcode_viewer_clear_tool_colors(lv_obj_t* viewer);

/// The viewer's current load generation (0 for a non-viewer).
uint64_t gcode_viewer_load_generation(lv_obj_t* viewer);

/// The viewer's 2D layer renderer, or null while it has none.
const helix::gcode::GCodeLayerRenderer* gcode_viewer_2d_renderer(lv_obj_t* viewer);

/// The viewer's 3D renderer; null in a build without one.
helix::gcode::GCodeGLESRenderer* gcode_viewer_3d_renderer(lv_obj_t* viewer);

/// Stand the viewer in for one on a constrained (or roomy) device.
void gcode_viewer_set_constrained_device(lv_obj_t* viewer, bool constrained);

/// The viewer camera's viewport, width then height.
std::pair<int, int> gcode_viewer_camera_viewport(lv_obj_t* viewer);

/// The layer of a hidden 3D viewer's last frame request, or kNoHidden3dPost.
int gcode_viewer_hidden_3d_post_layer(lv_obj_t* viewer);

/// The 3D renderer's geometry palette; empty with no geometry or no 3D renderer.
std::vector<uint32_t> gcode_viewer_3d_palette(lv_obj_t* viewer);

/// The render mode last set on the viewer, before per-file fallbacks.
helix::GcodeViewerRenderMode gcode_viewer_render_mode(lv_obj_t* viewer);

/// What the stall watchdog carries between ticks (-2 = never sampled).
struct GcodeViewerWatchdogTrack {
    int prev_cached = -2;
    int prev_target = -2;
    int stall_streak = 0;
};

/// Read or seed the watchdog's between-tick state, which production only
/// reaches through a 2D render stalling on a live print.
GcodeViewerWatchdogTrack gcode_viewer_watchdog_track(lv_obj_t* viewer);
void gcode_viewer_set_watchdog_track(lv_obj_t* viewer, const GcodeViewerWatchdogTrack& track);
/// Run one tick of the viewer's stall watchdog now, as its timer would.
void gcode_viewer_run_watchdog_tick(lv_obj_t* viewer);

/// Install @p file as a finished load drawn by the 2D renderer, past the first
/// frame, so the next refresh runs the real draw pass. Returns that renderer.
helix::gcode::GCodeLayerRenderer*
gcode_viewer_show_2d(lv_obj_t* viewer, std::unique_ptr<helix::gcode::ParsedGCodeFile> file);

/// The exclude badges the viewer holds and the fill colour it resolved for each.
std::vector<helix::ui::ObjectBadge> gcode_viewer_object_badges(lv_obj_t* viewer);
/// Invoke the registered object tap callback as a tap on @p name would.
void gcode_viewer_fire_object_tap(lv_obj_t* viewer, const char* name);
bool gcode_viewer_excluded_badges_pickable(lv_obj_t* viewer);
std::vector<lv_color_t> gcode_viewer_badge_fills(lv_obj_t* viewer);
std::vector<lv_color_t> gcode_viewer_badge_texts(lv_obj_t* viewer);

/// A badge the last frame drew: its object and widget-local centre.
struct GcodeViewerDrawnBadge {
    std::string name;
    glm::vec2 center{0.0f, 0.0f};
};
std::vector<GcodeViewerDrawnBadge> gcode_viewer_drawn_badges(lv_obj_t* viewer);
} // namespace helix::test_access

#endif
