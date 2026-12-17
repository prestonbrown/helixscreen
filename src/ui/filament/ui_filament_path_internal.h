// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file ui_filament_path_internal.h
 * @brief Shared internals of the filament_path_canvas widget (AMS detail panel).
 *
 * ARCHITECTURE
 *
 * The widget follows the project's XML → Subjects → C++ pattern: panels create
 * it from XML (or via ui_filament_path_canvas_create) and push printer state in
 * through the C setters in ui_filament_path_canvas.h. All per-widget state
 * lives in one FilamentPathData, owned by a registry keyed on the lv_obj_t*.
 *
 * Rendering is split across two layers so per-frame animation never repaints
 * the expensive tube geometry:
 *   1. overlay canvas — lv_canvas child; the full topology render (lanes, hub,
 *      sensors, nozzle) painted by the active topology renderer
 *   2. DRAW_POST pass — flow chevrons / heat glow / moving filament tip, drawn
 *      directly every frame on top of the cached canvas
 * Setters call layered_mark_dirty() which flags the canvas and schedules an
 * async repaint (ui_filament_path_layers.cpp). Animation ticks only invalidate
 * the widget, re-running the cheap DRAW_POST pass.
 *
 * The render pass also RECORDS two things consumed later:
 *   - the active filament path (FilamentPathData::path_cache) — replayed by the
 *     DRAW_POST pass to place flow chevrons and the segment-transition tip
 *   - hit rectangles (FilamentPathData::hits) — the exact boxes drawn for the
 *     hub/selector, buffer, and bypass, read by the click handler so taps test
 *     against precisely what is on screen (no geometry re-derivation)
 *
 * FILE MAP
 *   ui_filament_path_canvas.cpp   widget lifecycle, theme, click dispatch, C API
 *   ui_filament_path_topology.cpp the three topology renderers + DRAW_POST pass
 *   ui_filament_path_plan.cpp     frames → route plans → layered tube and band paint
 *   ui_filament_path_glyphs.cpp   hub box, buffer, nozzle, filament tip, badges
 *   ui_filament_path_anim.cpp     the five lv_anim-driven animation systems
 *   ui_filament_path_layers.cpp   canvas buffer management + async refresh
 */

#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_toolhead_badge.h"
#include "ui_toolhead_view.h"

#include "ams_types.h"
#include "core/coalesced_timer.h"
#include "filament_motion.h"
#include "filament_path_geometry.h"
#include "filament_tube_stroker.h"
#include "hub_buffer_meter.h"
#include "lvgl/lvgl.h"
#include "lvgl_offscreen.h"

#include <array>
#include <cmath>
#include <functional>
#include <optional>

// The configured head is drawn by ui_toolhead_view; the path code names it unqualified.
using helix::ui::draw_toolhead;
using helix::ui::toolhead_glyph_bounds;

namespace helix::ui::fpath {

namespace pg = helix::ui::pathgeo;

// ============================================================================
// Constants
// ============================================================================

// Default dimensions
inline constexpr int32_t kDefaultWidth = 300;
inline constexpr int32_t kDefaultHeight = 200;
inline constexpr int kDefaultSlotCount = 4;

// LINEAR/HUB layout ratios (as fraction of widget height)
// Entry points at very top to connect visually with slot grid above
inline constexpr float kEntryYRatio =
    -0.12f; // Top entry points (above canvas, very close to spool box)
inline constexpr float kPrepYRatio = 0.10f;     // Prep sensor position
inline constexpr float kMergeYRatio = 0.20f;    // Where lanes merge
inline constexpr float kHubYRatio = 0.30f;      // Hub/selector center
inline constexpr float kHubHeightRatio = 0.10f; // Hub box height
// Note: output sensor Y is computed as hub_bottom (butted against hub, no separate ratio)
inline constexpr float kToolheadYRatio = 0.68f; // Toolhead sensor
// The toolhead glyph stands on this line, so a tall head's art stays on the
// canvas at every breakpoint; linear_hub_nozzle_y() turns it into the nozzle row.
inline constexpr float kToolheadGlyphBottomRatio = 0.96f;

// Bypass position (right side of widget)
inline constexpr float kBypassXRatio = 0.85f; // Right side for bypass spool
// Bypass merge point: where bypass path joins the center path, BELOW the hub output sensor.
// This is where a physical or virtual bypass sensor lives.
inline constexpr float kBypassMergeYRatio = 0.58f;
// Buffer element position (between hub output and bypass merge)
inline constexpr float kBufferYRatio = 0.46f;

// PARALLEL topology (tool changer): the toolhead glyphs stand on this line,
// and each tool's entry sensor sits this fraction of the way from the lane
// entries down to its toolhead. parallel_rows() turns them into Ys for the
// renderer and the click hit-test alike.
inline constexpr float kParallelGlyphBottomRatio = 0.74f;
inline constexpr float kParallelSensorFraction = 0.75f;
// MIXED topology: the shared head and the per-lane heads stand on this line.
inline constexpr float kMixedGlyphBottomRatio = 0.80f;

// Slot-entry click hit-test padding (click handler only; no renderer
// counterpart — these widen the entry band so taps near the spool grid still
// register on the nearest slot).
inline constexpr int32_t kEntryHitMarginTop = 10;    // px above entry_y
inline constexpr int32_t kEntryHitMarginBottom = 20; // px below prep_y

// Line widths (scaled by space_xs for responsiveness)
inline constexpr int kLineWidthIdleBase = 2;
inline constexpr int kLineWidthActiveBase = 3;
inline constexpr int kSensorRadiusBase = 4;

// Default filament color (used when no active filament)
inline constexpr uint32_t kDefaultFilamentColor = 0x4488FF;

// Animation constants
inline constexpr int kSegmentAnimDurationMs = 300; // Duration for segment-to-segment animation
inline constexpr int kErrorPulseDurationMs = 800;  // Error pulse cycle duration
inline constexpr lv_opa_t kErrorPulseOpaMin = 100; // Minimum opacity during error pulse
inline constexpr lv_opa_t kErrorPulseOpaMax = 255; // Maximum opacity during error pulse
inline constexpr int kHeatPulseDurationMs = 800;   // Heat pulse cycle duration
inline constexpr lv_opa_t kHeatPulseOpaMin = 100;  // Minimum opacity during heat pulse
inline constexpr lv_opa_t kHeatPulseOpaMax = 255;  // Maximum opacity during heat pulse
inline constexpr int kFlowAnimDurationMs = 1000;   // One chevron spacing of travel
inline constexpr lv_opa_t kFlowChevronOpa = 220;   // Opacity of the flow chevrons
inline constexpr int kOutputXAnimDurationMs = 250;

// ============================================================================
// Widget state
// ============================================================================

// Animation direction
enum class AnimDirection {
    NONE = 0,
    LOADING = 1,  // Animating toward nozzle
    UNLOADING = 2 // Animating away from nozzle
};

// Per-slot filament state for visualizing all installed filaments
struct SlotFilamentState {
    PathSegment segment = PathSegment::NONE; // How far filament extends
    uint32_t color = 0x808080;               // Filament color (gray default)
};

// Theme-derived colors, sizes, and font — loaded once by load_theme_colors()
// and cached so the render path never queries the theme manager per frame.
struct ThemeCache {
    lv_color_t color_idle;
    lv_color_t color_error;
    lv_color_t color_hub_bg;
    lv_color_t color_hub_border;
    lv_color_t color_selected;
    lv_color_t color_text;
    lv_color_t color_bg;        // Canvas background (for hollow tube bore)
    lv_color_t color_success;   // Success color (cached for draw callbacks)
    lv_color_t color_warning;   // Dryer glyph on an off-page stub
    lv_color_t color_muted;     // Off-page stub label
    lv_color_t color_accent;    // Active route walls and halo ("primary")
    lv_color_t color_buffer[3]; // Buffer box by ClogMeterStatus: text_muted, warning, danger

    int32_t line_width_idle = kLineWidthIdleBase;
    int32_t line_width_active = kLineWidthActiveBase;
    int32_t tube_gauge = kLineWidthActiveBase + 2; // tube outer width, walls included
    int32_t sensor_radius = kSensorRadiusBase;
    int32_t hub_width = 60;
    int32_t border_radius = 6;
    int32_t extruder_scale = 10; // Scale unit for extruder (based on space_md)
    int32_t tool_tag_h = 0;      // a head's tool tag, which hangs half below the head
    int32_t tool_tag_w = 0;      // the widest tool tag, which overhangs a head's lower right
    int32_t tool_tag_inset = 0;  // how far a tool tag stays from its head's center column
    int32_t tool_tag_step = 0;   // the least step between heads whose tags stand clear

    const lv_font_t* label_font = nullptr;

    // Which theme the colors above were read from (refresh_theme_colors()).
    bool colors_loaded = false;
    int generation = 0;
    bool dark_mode = false;
};

// State of the five lv_anim-driven animation systems
// (ui_filament_path_anim.cpp). The render path only READS these; the anim
// callbacks write them and invalidate the widget.
struct AnimState {
    // Segment transition (filament tip slides between path segments)
    int prev_segment = 0; // Previous segment (for smooth transition)
    AnimDirection direction = AnimDirection::NONE;
    bool segment_active = false; // Segment transition animation running
    int progress = 0;            // Transition progress 0-100

    // Error pulse (error segment opacity throb)
    bool error_pulse_active = false;
    lv_opa_t error_pulse_opa = LV_OPA_COVER;

    // Heat glow pulse around the nozzle tip
    bool heat_active = false; // input: nozzle actively heating (drives the pulse)
    bool heat_pulse_active = false;
    lv_opa_t heat_pulse_opa = LV_OPA_COVER;

    // Flow chevrons along the active path. flow_active covers a load/unload;
    // manual_motion a manual Extrude / Retract (the filament_manual_motion
    // subject). Either one shows the stream; one lv_anim moves it for both.
    bool flow_active = false;
    // The filament operation the system runs (set_action): which way the
    // stream flows, and whether it outlives the segment slide that started it.
    AnimDirection operation = AnimDirection::NONE;
    // When the operation's tip left its current sensor, and where that was (an arc length on
    // the run): a sensor reading moves fill_end, and the tip starts its next run from there.
    uint32_t run_start_tick = 0;
    float run_fill_end = -1.0f;
    helix::FilamentMotion manual_motion = helix::FilamentMotion::Idle;
    // A lane the unit moves filament along on its own (set_lane_motion), and which way: its
    // own run to the hub streams while no operation does. -1: none.
    int lane_motion_slot = -1;
    bool lane_motion_back = false;
    int32_t flow_offset = 0; // 0 → flow_span, cycles continuously
    int32_t flow_span = 1;   // chevron spacing the running cycle covers

    // Output-X slide (LINEAR: output exits beneath active slot)
    int32_t output_x_current = 0;
    int32_t output_x_target = 0;
    bool output_x_active = false;
};

// Layered renderer state. The widget hosts one lv_canvas child backed by an
// ARGB8888 draw_buf; LVGL composites it natively under a DRAW_POST animation
// pass. Managed by ui_filament_path_layers.cpp.
struct LayerState {
    lv_obj_t* overlay_canvas = nullptr;
    lv_draw_buf_t* overlay_buf = nullptr;
    bool overlay_dirty = true; // canvas needs repaint of state-tied content
    int32_t canvas_w = 0;      // current canvas buffer size — tracks widget resize
    int32_t canvas_h = 0;
    // Carries the pending out-of-render-pass repaint. Leading-edge, so a state
    // update that moves ten setters costs one repaint rather than ten, and the
    // repaint still lands on the next tick however many setters follow. Owning
    // it here is also what makes the repaint safe: this state dies with the
    // widget's FilamentPathData, and ~CoalescedTimer cancels the timer, so a
    // scheduled repaint can never reach a freed widget.
    helix::ui::CoalescedTimer refresh_timer{0};
    // Re-attempts a canvas buffer allocation that failed; bounded by
    // alloc_retries_left so a heap that never frees cannot retry forever. It
    // reaches -1 once the give-up has been logged.
    helix::ui::CoalescedTimer alloc_retry_timer{1000};
    int alloc_retries_left = 0;
    // Set when a refresh found the widget hidden or out of view and left the
    // canvas dirty; the next draw of the widget schedules that refresh.
    bool refresh_deferred = false;
    int render_count = 0; // full topology repaints, for tests and logs
    // Where the widget stood at the last repaint: the canvas holds absolute screen coordinates,
    // so a widget that moves is painted again.
    int32_t painted_x = INT32_MIN, painted_y = INT32_MIN;
};

// Hit rectangles recorded by the renderer (absolute display coords, with the
// widget's origin at that render) so the click handler tests against EXACTLY
// what was drawn, wherever the widget has moved since. The LINEAR selector's Y
// is butted against the prep sensors and its width spans the slot row; the
// buffer box internally clamps its size; the bypass rect tracks the visibility
// gate (show_bypass). Any re-derivation in the click handler
// would drift from the visible geometry. Single source of truth: render
// writes, click reads. valid flags reset each render.
struct HitRects {
    lv_area_t hub = {0, 0, 0, 0};
    bool hub_valid = false;
    /// Where the hub stands, drawn as a box or not (a lone lane's bare tube): the off-page chips
    /// stand beside it.
    lv_area_t hub_anchor = {0, 0, 0, 0};
    bool hub_anchor_valid = false;
    lv_area_t buffer = {0, 0, 0, 0};
    bool buffer_valid = false;
    lv_area_t bypass = {0, 0, 0, 0};
    bool bypass_valid = false;
    lv_area_t offpage[2] = {}; ///< the off-page chips: [0] earlier pages, [1] later
    bool offpage_valid[2] = {};
#if HELIX_HAS_PATH_SENSORS
    lv_area_t sensor_mark = {0, 0, 0, 0}; ///< the "!" beside a sensor that contradicts the path
    bool sensor_mark_valid = false;
#endif
    /// A band the pulse rings in DRAW_POST: an error's, or the one a homing move seeks.
    struct PulseMark {
        lv_point_t at = {0, 0};
        bool error = false; ///< ringed in the error color, else the accent
    };
    static constexpr int kMaxPulseMarks = 4;
    PulseMark pulse_marks[kMaxPulseMarks] = {};
    int pulse_mark_count = 0;
    lv_point_t origin = {0, 0}; ///< Widget's top-left when the rects were recorded
};

// LINEAR/HUB active-path cache. Populated by the state-tied renderer;
// consumed by the animation DRAW_POST pass (flow chevrons, segment tip position)
// without re-running the state-tied code each animation tick. Path length is
// cheap to recompute from the path so it isn't cached.
struct PathCache {
    pg::FilamentPath path = {};
    int32_t center_x = 0;   // last state-tied draw's center_x
    int32_t nozzle_y = 0;   // last state-tied draw's nozzle_y
    int32_t tool_scale = 0; // and its toolhead glyph's scale
    int32_t sensor_r = 0;   // last state-tied draw's sensor radius
    // Widget's top-left at that draw. Everything above is in display
    // coordinates, so the DRAW_POST pass shifts it by however far the widget
    // has moved since (a panel sliding in moves it with no state change).
    lv_point_t origin = {0, 0};
    // Per segment of path: false where it runs hidden inside an opaque box
    // (hub, buffer), so no chevron is drawn over the box.
    bool seg_shown[pg::FilamentPath::kMaxSegs] = {};
    // The working lane's own filled run (set_working_slot), and its shown segments.
    pg::FilamentPath work_path = {};
    bool work_shown[pg::FilamentPath::kMaxSegs] = {};
    lv_color_t work_color = {};
    // The moving lane's run to the hub inlet (set_lane_motion), and its shown segments.
    pg::FilamentPath motion_path = {};
    bool motion_shown[pg::FilamentPath::kMaxSegs] = {};
    lv_color_t motion_color = {};
    // The run the operation's tip moves along (fpath::tip_run()), on the route that flows.
    pg::FilamentPath tip_path = {};
    float tip_fill_end = 0.0f;
    float tip_prev = 0.0f;
    float tip_next = 0.0f;
    bool tip_next_is_head = false;
    bool tip_valid = false;
    lv_color_t tip_color = {};
    bool valid = false;
};

/// A piece of the hub's face (its label, its buffer meter) painted once into its own buffer and
/// sheared there by the bus slope, then drawn as one image while its key holds. LVGL's software
/// renderer has no skew, so the shear is done here on the pixels, each column moved by the face's
/// drop to the nearest whole row. Owns its buffer, freed with the canvas.
class ShearedPiece {
  public:
    /// Paints the piece into @p layer with its top-left at @p area's.
    using Paint = helix::ui::OffscreenPaint;

    ShearedPiece() = default;
    ShearedPiece(const ShearedPiece&) = delete;
    ShearedPiece& operator=(const ShearedPiece&) = delete;
    ~ShearedPiece() {
        release();
    }

    /// Draws on @p layer the piece @p area covers when level, sheared by @p slope about column
    /// @p cx. @p key names everything @p paint draws from (text, font, colors, state); the piece
    /// is painted and sheared again only when it, the piece's size, @p cx or @p slope changes.
    void draw(lv_layer_t* layer, uint64_t key, const lv_area_t& area, int32_t cx, float slope,
              const Paint& paint);
    void release();

    /// Times the piece was painted and sheared.
    int builds() const {
        return builds_;
    }
    /// The sheared image, nullptr before the first draw().
    const lv_draw_buf_t* image() const {
        return buf_;
    }
    /// Rows the image's top stands above the level piece's.
    int32_t image_top() const {
        return top_;
    }

  private:
    void build(const lv_area_t& area, int32_t cx, float slope, const Paint& paint);

    lv_draw_buf_t* buf_ = nullptr;
    uint64_t key_ = 0;
    int32_t top_ = 0;
    int builds_ = 0;
};

/// Mixes @p v into the key @p h (FNV-1a over its bytes).
inline uint64_t shear_key(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; ++i, v >>= 8)
        h = (h ^ (v & 0xffu)) * 1099511628211ull;
    return h;
}
inline constexpr uint64_t kShearKeySeed = 14695981039346656037ull;

// All per-widget state. Plain fields are the widget's CONFIG (pushed in via
// the public setters / XML attributes); the named sub-structs hold derived or
// subsystem-owned state.
#if HELIX_HAS_PATH_SENSORS
/// What the path's sensors say about one lane, beyond how far its filament reached: which of
/// its sensors are disabled, which one contradicts the tracked position, and which one a
/// homing move seeks. Masks are keyed by PathSegment (bit 1 << segment).
struct SlotSensorMarks {
    int slot = -1;
    uint8_t disabled = 0;
    PathSegment conflict = PathSegment::NONE;
    PathSegment homing = PathSegment::NONE;
    bool operator==(const SlotSensorMarks& o) const {
        return slot == o.slot && disabled == o.disabled && conflict == o.conflict &&
               homing == o.homing;
    }
};
#endif // HELIX_HAS_PATH_SENSORS

struct FilamentPathData {
    // --- Configuration ---
    int topology = 1;                   // 0=LINEAR, 1=HUB (PathTopology values)
    int slot_count = kDefaultSlotCount; // Number of slots
    int active_slot = -1;               // Currently active slot (-1=none)
    int filament_segment = 0;           // PathSegment enum value (target)
    int error_segment = 0;              // Error location (0=none)
    uint32_t filament_color = kDefaultFilamentColor;
    int32_t slot_overlap = 0; // Overlap between slots in pixels (for 5+ gates)
    int32_t slot_width = 90;  // Dynamic slot width (fallback when slot_grid unavailable)

    // Live slot position measurement: each slot in slot_grid is read on every use, for
    // pixel-perfect lane alignment at any screen size. A rebuild moves the old slots out of the
    // grid at once, so nothing read here can be a slot on its way to deletion.
    lv_obj_t* slot_grid = nullptr;
    // The spool box's front edge below slot_grid's top, INT32_MIN when none.
    int32_t lane_entry_offset = INT32_MIN;
    static constexpr int kMaxSlots = helix::kAmsMaxSlots;
    // The grid's slots at the last set_slot_grid, to tell a changed row; never dereferenced.
    const void* slot_ids[kMaxSlots] = {};

    // Per-slot filament state (for showing all installed filaments, not just active)
    SlotFilamentState slot_filament_states[kMaxSlots] = {};

    // Per-slot prep sensor capability (true = slot has prep/pre-gate sensor)
    bool slot_has_prep_sensor[kMaxSlots] = {};
    // Under a drawn unit whose bottom edge slants, how far above the edge's lowest point each
    // lane's tube starts, and how far below its start it stands its prep band.
    int32_t lane_entry_rise[kMaxSlots] = {};
    int32_t lane_band_drop[kMaxSlots] = {};
    // Per-slot load sensor (AFC's `load`, read as LANE), where it stands
    helix::ui::LoadSensorPlace slot_load_sensor[kMaxSlots] = {};
    // Lanes leaving a unit's drawing (ui_filament_path_canvas_set_art_sensors): its prep
    // sensors drawn in the art, so no prep band on the tube; each load sensor a short marker
    // where the tube leaves the unit, along its bottom edge (unit_edge_slope()), red on a fault.
    bool art_sensors = false;
    bool art_draws_prep = false;
    bool lane_load_fault[kMaxSlots] = {};
    // Per-slot error the slot reports (SlotInfo::error at ERROR severity)
    bool slot_has_error[kMaxSlots] = {};
    // How much of the bowden (OUTPUT) tube a load or unload has filled, in
    // percent from the hub end; -1 when the backend reports no progress.
    int bowden_fill = -1;
    // How long the backend expects a bowden move to take (ms), -1 unknown.
    int bowden_move_ms = -1;

    // Per-slot tool mapping (actual AFC map values, not slot index)
    int mapped_tool[kMaxSlots];              // -1 = use slot index as fallback
    bool slot_is_hub_routed[kMaxSlots] = {}; // true = lane routes through hub (MIXED topology)

    // Caption naming the lane whose spool feeds this one ("ACE 2 · 3"), for a
    // lane fed from storage upstream of it. Empty = the lane's spool is its
    // own. Copied on set; drawn small and muted on the lane's column.
    static constexpr int kUpstreamCaptionBytes = 24;
    char slot_upstream_caption[kMaxSlots][kUpstreamCaptionBytes] = {};

    // The badge on the toolhead each lane feeds, as the head-label family
    // spells it (active_slot_head_badge_label()). Empty = no badge handed in:
    // the lane's mapped tool is drawn as its G-code name.
    static constexpr int kHeadBadgeBytes = 16;
    char head_badge[kMaxSlots][kHeadBadgeBytes] = {};
    // The Klipper extruder of the toolhead each lane feeds (active_slot_head_extruder()), for
    // the colors that head is drawn in. Empty = the active tool's head.
    std::string head_extruder[kMaxSlots];

    // Bypass mode state
    bool bypass_active = false;       // External spool bypass mode
    uint32_t bypass_color = 0x888888; // Default gray for bypass filament
    bool bypass_has_spool = false;    // true when external spool is assigned
    bool show_bypass = true; // false = hide bypass path/spool entirely (e.g. tool changers)
    // The path keeps the bypass's room whether or not it is drawn: a unit with a bypass that
    // comes and goes (AFC's, drawn only while engaged) lays out the same either way.
    bool bypass_room = false;
    // Where the bypass spool stands and how large, once a unit view has placed it beside a
    // drawn unit: its centre across the canvas (-1 = kBypassXRatio) and its edge (0 = the
    // lane spool token).
    int32_t bypass_spool_cx = -1;
    int32_t bypass_spool_size = 0;
    // The spool stands across the merge line right of the hub: the tube runs into its card's
    // side instead of dropping from its bottom.
    bool bypass_side_entry = false;
    // Standing across the merge line, where the spool's drawn rim crosses the tube's rows, px
    // from the canvas's left edge: the tube runs up to it (-1: to the card's side).
    int32_t bypass_rim_x = -1;

    // Paging: units of this hub shown on other pages, before and after the one
    // on screen (0 = none). The hub draws each side's as one dashed stub.
    int offpage_before = 0;
    int offpage_after = 0;
    bool offpage_before_drying = false;
    bool offpage_after_drying = false;
    // Columns kept clear at both ends of the widget (controls overlaid there), over the
    // rows keepout_y0..keepout_y1 (absolute); an empty range means every row.
    int32_t edge_reserve = 0;
    int32_t keepout_y0 = 0;
    int32_t keepout_y1 = 0;
    // A view scale (ui_filament_path_canvas_set_view_scale): the hub and capsule heights it
    // sets, and whether the buffer rides in the hub box. 0 = the hub is a share of the height.
    int32_t view_hub_h = 0;
    int32_t view_cap_h = 0;
    float view_unit = 0.0f; // its pixels per unit (path_view_scale.h); the hub's height is
                            // floored by its label's, so lengths that shrink with the view use this
    bool buffer_in_hub = false;

    // The unit's hub (or selector) output sensor.
    bool has_hub_sensor = false;
    bool hub_sensor_triggered = false;
    // Hub co-located with the toolhead: the merge box sits just above the
    // toolhead and the shared hub->nozzle run is a short stub (printers whose
    // combiner mounts on the print head; the per-lane tubes run the whole way).
    bool hub_on_toolhead = false;
    bool fixed_selector = false; // the on-head selector is a fixed block, a port per lane
    // A selector rail drawn head-on in place of the bar: static generated table entry, and the
    // unit whose art it is.
    const helix::ui::tray::RailFaceArt* rail_art = nullptr;
    const char* rail_unit = nullptr;
    bool rail_carriage = false;   // the art has a carriage layer that rides to the active gate
    bool rail_art_failed = false; // its images did not load: the bar is drawn instead
    // The rail art as last painted, for the per-frame carriage: offsets from the widget's corner.
    bool rail_drawn = false;
    int32_t rail_left = 0;
    int32_t rail_top = 0;
    int32_t rail_w = 0;
    int32_t rail_h = 0;
    // The LINEAR/HUB path continues past the hub to a toolhead. False for a unit
    // that feeds no nozzle: its lanes end at the hub, with nothing drawn below it.
    bool feeds_toolhead = true;
    bool eject_mode = false;         // true = allow segment to drop below LANE (past slot sensor)
    bool has_toolhead_sensor = true; // the unit reports a toolhead filament sensor
    bool toolhead_sensor_triggered = false; // and it reads filament now
    int working_slot = -1; // a lane an operation works off the active route (set_working_slot)

    // The buffer's tension control on the trunk
    int buffer_fault_state = 0;       // -1=untinted, 0=healthy, 1=warning/approaching, 2=fault
    bool buffer_present = false;      // true = draw the control between hub and toolhead
    int buffer_state = 0;             // 0=neutral, 1=compressed, 2=expanded (switched buffers)
    float buffer_bias = -2.0f;        ///< Position [-1.0,1.0], -2=unavailable (use buffer_state)
    const char* buffer_label = "BUF"; ///< The reading's name; a static string, never translated

    // Callbacks
    filament_path_slot_cb_t slot_callback = nullptr;
    void* slot_user_data = nullptr;
    filament_path_slot_cb_t toolhead_callback = nullptr;
    void* toolhead_user_data = nullptr;
    filament_path_bypass_cb_t bypass_callback = nullptr;
    void* bypass_user_data = nullptr;
    filament_path_buffer_cb_t buffer_callback = nullptr;
    void* buffer_user_data = nullptr;
#if HELIX_HAS_PATH_SENSORS
    filament_path_buffer_cb_t sensor_mark_callback = nullptr;
    void* sensor_mark_user_data = nullptr;
    SlotSensorMarks sensor_marks;
#endif
    hub_callback_t hub_callback = nullptr;
    offpage_callback_t offpage_callback = nullptr;
    void* offpage_user_data = nullptr;
    // The hub opens a menu of actions (a selector's), so it carries a gear; else a plain box.
    bool hub_has_actions = true;
    void* hub_user_data = nullptr;

    // --- Subsystem state ---
    ThemeCache theme;
    AnimState anim;
    LayerState layers;
    HitRects hits;
    PathCache path_cache;
    // The hub face's label and buffer meter, sheared to the bus slope.
    ShearedPiece hub_label_shear;
    ShearedPiece hub_meter_shear;

    FilamentPathData() {
        std::fill(std::begin(mapped_tool), std::end(mapped_tool), -1);
    }
};

/**
 * @brief Write the toolhead badge for one lane
 *
 * The badge handed in for @p lane (ui_filament_path_canvas_set_head_badges());
 * without one, @p fallback_tool's G-code name.
 *
 * @param data          Canvas data block
 * @param lane          Lane index owning the toolhead, or <0 when unknown
 * @param fallback_tool The lane's mapped tool, for a canvas handed no badges
 */
void format_tool_badge_label(const FilamentPathData* data, int lane, int fallback_tool, char* out,
                             size_t out_size);

// ============================================================================
// Registry + geometry helpers (ui_filament_path_canvas.cpp)
// ============================================================================

/// Look up the widget's data block (nullptr when obj isn't a filament path canvas).
FilamentPathData* get_data(lv_obj_t* obj);

/// Whether the path lays itself out around a bypass: one drawn, or one whose room it keeps.
inline bool lays_out_bypass(const FilamentPathData& data) {
    return data.show_bypass || data.bypass_room;
}

/// Slot center X relative to the canvas left edge.
/// Primary: uses cached spool_container pointers for pixel-perfect alignment.
/// Fallback: computes position from slot_width/overlap when slot_grid unavailable.
int32_t get_slot_x(const FilamentPathData* data, int slot_index, int32_t canvas_x1);

/// How far a row of lanes runs past the container it scrolls in, on each side (px). Both 0
/// when the row fits.
struct RowOverflow {
    int32_t before = 0; ///< scrolled out of view on the left
    int32_t after = 0;  ///< still out of view on the right
};
/// The overflow of @p slot_grid's row in its parent, the container it scrolls in.
RowOverflow lane_row_overflow(lv_obj_t* slot_grid);

// Canvas dimensions + pre-computed per-slot X positions, shared across all
// topology renderers. Computed once per draw to avoid repeated get_slot_x()
// calls inside the per-slot phase loops.
/// The bypass spool's centre across a canvas whose left edge is @p x_off and @p width wide.
inline int32_t bypass_spool_x(const FilamentPathData& data, int32_t x_off, int32_t width) {
    return x_off +
           (data.bypass_spool_cx >= 0 ? data.bypass_spool_cx : (int32_t)(width * kBypassXRatio));
}

/// Where the bypass tube leaves the spool along the merge line: under the spool's centre, or
/// at its card's left side when it stands across the line.
inline int32_t bypass_feed_x(const FilamentPathData& data, int32_t x_off, int32_t width) {
    const int32_t cx = bypass_spool_x(data, x_off, width);
    return data.bypass_side_entry
               ? cx - helix::ui::bypass_spool_box_size(data.bypass_spool_size) / 2
               : cx;
}

struct BaseGeometry {
    int32_t x_off = 0; // canvas left edge (absolute display coords)
    int32_t y_off = 0; // canvas top edge
    int32_t width = 0;
    int32_t height = 0;
    int slot_count = 0;
    int32_t slot_x[FilamentPathData::kMaxSlots] = {}; // absolute X per slot
    int32_t center_x = 0; // midpoint between first and last slot, or canvas mid
    // A row of lanes that scrolls (lane_row_overflow()): its narrowest lane pitch; 0 when the
    // row fits its container.
    int32_t scroll_pitch = 0;
    // The spool box's front edge, where the lanes enter the path; INT32_MIN
    // when no box is drawn above the canvas.
    int32_t lane_entry_y = INT32_MIN;
};

BaseGeometry compute_base_geometry(lv_obj_t* obj, const FilamentPathData* data);

// Derived per-slot drawing state. Computed in one pass so each topology body
// reads from the array instead of rederiving inline.
struct SlotRenderState {
    PathSegment segment = PathSegment::NONE;
    lv_color_t color = lv_color_make(0, 0, 0); // valid only when has_filament
    bool has_filament = false;
    bool is_mounted = false;
    bool at_sensor = false; // segment >= TOOLHEAD (consumed by PARALLEL/MIXED)
    bool at_nozzle = false; // segment >= NOZZLE
    bool has_error = false; // the slot reports an error of its own
#if HELIX_HAS_PATH_SENSORS
    uint8_t sensors_disabled = 0; // SlotSensorMarks::disabled
    PathSegment sensor_conflict = PathSegment::NONE;
    PathSegment sensor_homing = PathSegment::NONE;
#endif
};

using SlotRenderStates = std::array<SlotRenderState, FilamentPathData::kMaxSlots>;

SlotRenderStates compute_slot_render_states(const FilamentPathData* data);

/// True when a segment should be drawn "active" (filament present at or past it).
bool is_segment_active(PathSegment segment, PathSegment filament_segment);

// Color manipulation helpers — thin aliases over the shared stroker color math
// so the many local call sites (filament tip, hub tinting, buffer coil) stay
// terse.
inline lv_color_t ph_darken(lv_color_t c, uint8_t amt) {
    return helix::ui::tube_darken(c, amt);
}
inline lv_color_t ph_lighten(lv_color_t c, uint8_t amt) {
    return helix::ui::tube_lighten(c, amt);
}
inline lv_color_t ph_blend(lv_color_t c1, lv_color_t c2, float factor) {
    return helix::ui::tube_blend(c1, c2, factor);
}

// Everything a draw helper needs besides its own glyph parameters: the target
// layer, the widget state (theme cache, config), and the per-draw geometry.
// Passed by reference through the topology phases and glyph helpers so their
// signatures carry only the truly per-call values.
struct RenderCtx {
    lv_layer_t* layer;
    FilamentPathData* data;
    BaseGeometry geo;
};

// ============================================================================
// Glyphs (ui_filament_path_glyphs.cpp)
// ============================================================================

/// Where a hub box's gear may stand.
enum class GearPlace : uint8_t {
    InBox,      ///< the box grows to hold its label, gear and slot
    BesideBox,  ///< a roomy box holds its label and slot; the gear stands just outside its
                ///< right edge where that stays clear, else in the box's right end
    InRoomyBox, ///< a roomy box whose right face takes lanes: the gear stays in its right end
};

/// What a hub box carries beyond its label and gear, and where it put them.
struct HubBoxExtras {
    GearPlace gear = GearPlace::InBox;
    int32_t slot_w = 0; ///< a slot this wide at the box's right end, inside it
    /// The gear stays left of this x: an outside gear that would cross it stands inside the
    /// box's right end instead.
    int32_t max_right = INT32_MAX;
    /// The face the box stands on (a parallelogram in the unit's perspective, its label and slot
    /// sheared onto it by ShearedPiece); none, or one sheared under half a pixel, draws the plain
    /// rounded box.
    const pg::HubFace* face = nullptr;
    lv_area_t slot{}; ///< out: the slot's area, level; drawn sheared onto the face
    lv_area_t box{};  ///< out: the box drawn (its bounds when sheared), without an outside gear
    int32_t gear_right = 0; ///< out: the right edge of what was drawn, the gear included
};

/// Where a hub box stands once its label and gear fit it.
struct HubBoxShape {
    int32_t cx = 0;
    int32_t width = 0;
    bool gear_outside = false;
};

/// The box @p width wide about @p cx grown until a label @p label_w wide and a gear @p gear_w
/// wide (0: none) fit, as draw_hub_box() draws it: the gear just outside its right edge where
/// @p extras asks and that stays left of extras->max_right, else inside; a box whose right end
/// then crosses max_right grows leftward instead.
HubBoxShape hub_box_shape(int32_t cx, int32_t width, int32_t label_w, int32_t gear_w,
                          const HubBoxExtras* extras);

/// The LINEAR/HUB hub box's label: "SELECTOR" for a selector, else "HUB".
const char* hub_section_label(const FilamentPathData& data);

/// Whether the LINEAR/HUB hub box carries a gear: it has a callback and actions, and is no
/// fixed selector.
bool hub_section_interactive(const FilamentPathData& data);

/// Labeled rounded box (HUB / SELECTOR / BUF). Text color, font and corner
/// radius come from the theme cache in ctx. An interactive box carries a gear
/// inside its right edge and grows about @p cx until the label and gear fit;
/// @p extras can stand the gear outside the edge and keep a slot inside it.
/// Returns the box's width.
int32_t draw_hub_box(const RenderCtx& ctx, int32_t cx, int32_t cy, int32_t width, int32_t height,
                     lv_color_t bg_color, lv_color_t border_color, const char* label,
                     lv_opa_t bg_opa = LV_OPA_COVER, bool interactive = false,
                     HubBoxExtras* extras = nullptr);

/// The buffer's state in a hub box's slot: a small meter on its side, as the slot card's.
void draw_hub_buffer_glyph(const RenderCtx& ctx, const lv_area_t& slot);
/// The width draw_hub_buffer_glyph() takes in a hub box @p hub_h tall.
int32_t hub_buffer_glyph_width(int32_t hub_h);

/// Thumb positions further than this from center are drawn in the off-center tint.
inline constexpr float kBufferOffCenter = helix::ui::kBufferMeterOffCenter;

/// Where the buffer sits on its travel, +1 fully compressed .. -1 fully expanded: the
/// proportional bias when there is one, else the switched state snapped like the card's.
float buffer_tension_position(const FilamentPathData& data);

/// The thumb's color: the buffer bands' warning or danger token on a fault, else the
/// accent, tinted lighter off center (normal operation).
lv_color_t buffer_thumb_color(const FilamentPathData& data);

/// The buffer's tension control across the tube at (@p cx, @p cy): a capsule @p cap_h tall
/// the tube passes through, a thumb at buffer_tension_position(), chevrons marking the
/// compressed (left) and expanded (right) ends, and the detail button in the capsule's
/// right end, no wider than @p max_w when it is > 0. Writes the area a tap opens the detail
/// from into @p hit.
void draw_buffer_tension(const RenderCtx& ctx, int32_t cx, int32_t cy, int32_t cap_h,
                         lv_area_t* hit, int32_t max_w = 0);

/// Animated filament tip: a glowing dot that moves along the path.
void draw_filament_tip(lv_layer_t* layer, int32_t x, int32_t y, lv_color_t color, int32_t radius);

/// Pulsing orange glow halo around the nozzle tip while heating.
void draw_heat_glow(lv_layer_t* layer, int32_t cx, int32_t cy, int32_t radius, lv_opa_t pulse_opa);
/// A ring of soft halos around a point, at pulse_opa: draw_heat_glow's shape in any color.
void draw_glow_rings(lv_layer_t* layer, int32_t cx, int32_t cy, int32_t radius, lv_color_t color,
                     lv_opa_t pulse_opa);

/// Chevron size for this widget's tube gauge.
pg::ChevronSize flow_chevron_size(const FilamentPathData& data);

/// Whether the operation's stream runs: a load/unload or a manual move.
bool stream_flows(const FilamentPathData& data);

/// Whether any flow chevrons show: the operation's stream, or a lane the unit moves on its own.
bool flow_visible(const FilamentPathData& data);

/// Whether the chevrons travel back toward the spool: a manual retract while
/// one runs, otherwise an unload.
bool flow_reversed(const FilamentPathData& data);

/// Flow chevrons along a path in the color of the filament they ride on, travelling back toward
/// the spool where @p reversed, none over a segment @p seg_shown marks hidden (null: all shown)
/// or touching one of the @p n_avoid boxes.
void draw_flow(lv_layer_t* layer, const FilamentPathData& data, const pg::FilamentPath& path,
               lv_color_t filament, bool reversed, const bool* seg_shown = nullptr,
               const pg::PathBox* avoid = nullptr, int n_avoid = 0);

/// Y of the nozzle tip for the configured toolhead style (heat glow anchor).
int32_t toolhead_tip_y(int32_t nozzle_y, int32_t extruder_scale);
struct BoxColors {
    lv_color_t bg, border;
};
/// The buffer box's fill and border for its fault state and bias.
BoxColors buffer_box_colors(const FilamentPathData& data, bool has_filament,
                            lv_color_t filament_color);

/// Topmost drawn Y of the toolhead glyph for the configured style (its cap or
/// shroud, above the nozzle inlet at nozzle_y - extruder_scale * 2).
int32_t toolhead_top_y(int32_t nozzle_y, int32_t extruder_scale);
/// The nozzle row at which draw_toolhead()'s glyph for the configured style,
/// at base @p scale, ends on @p bottom_y.
int32_t toolhead_standing_on(int32_t bottom_y, int32_t scale);
/// The configured head's filament inlet at this nozzle row and scale.
helix::ui::ToolheadInlet path_toolhead_inlet(int32_t nozzle_y, int32_t extruder_scale);

/// The tool badge ("T0", "T1", …) on the corner of draw_toolhead()'s glyph,
/// at full opacity. Paint it after every glyph.
void draw_tool_badge(const RenderCtx& ctx, int32_t cx, int32_t cy, int32_t scale,
                     const char* label);

// ============================================================================
// Animations (ui_filament_path_anim.cpp)
// ============================================================================

void start_segment_animation(lv_obj_t* obj, FilamentPathData* data, int from_segment,
                             int to_segment);
void stop_segment_animation(lv_obj_t* obj, FilamentPathData* data);
void start_error_pulse(lv_obj_t* obj, FilamentPathData* data);
void stop_error_pulse(lv_obj_t* obj, FilamentPathData* data);
/// The error pulse runs while there is an error segment or a homing target, else stops.
void sync_pulse(lv_obj_t* obj, FilamentPathData* data);
void start_heat_pulse(lv_obj_t* obj, FilamentPathData* data);
void stop_heat_pulse(lv_obj_t* obj, FilamentPathData* data);
void start_flow_animation(lv_obj_t* obj, FilamentPathData* data);
void stop_flow_animation(lv_obj_t* obj, FilamentPathData* data);
/// Show (or end) the flow for a manual Extrude / Retract. With animations off
/// the chevrons stand still in the travel direction.
void set_manual_motion(lv_obj_t* obj, FilamentPathData* data, helix::FilamentMotion motion);
/// Show (or end) the stream along lane @p slot the unit moves filament along on its own,
/// back toward the unit where @p back. -1: none.
void set_lane_motion(lv_obj_t* obj, FilamentPathData* data, int slot, bool back);
/// Record the system's filament operation. Ending it stops a stream that is no
/// longer riding a segment slide.
void set_operation(lv_obj_t* obj, FilamentPathData* data, helix::AmsAction action);
void start_output_x_animation(lv_obj_t* obj, FilamentPathData* data, int32_t from_x, int32_t to_x);

/// Delete every lv_anim this widget may have running (widget teardown).
void delete_all_animations(lv_obj_t* obj);

/// Re-read the theme-derived colors when the theme or dark mode changed since
/// they were last read. Returns true when they were re-read.
bool refresh_theme_colors(FilamentPathData* data);

// ============================================================================
// Layered canvas machinery (ui_filament_path_layers.cpp)
// ============================================================================

/// Create the two canvas children, allocate buffers, schedule the first render.
bool layered_setup_canvases(lv_obj_t* obj, FilamentPathData* data);

/// Mark which layered surfaces need a repaint and schedule an async refresh.
/// Use this from setters instead of bare lv_obj_invalidate().
void layered_mark_dirty(lv_obj_t* obj);

/// Flag the canvas for a repaint and schedule the refresh, without invalidating
/// the widget: safe to call from inside its draw event.
void layered_schedule_repaint(lv_obj_t* obj, FilamentPathData* data);

// Called from the widget's draw: runs a refresh that was deferred while the
// widget could not be seen.
void layered_on_draw(lv_obj_t* obj, FilamentPathData* data);

// Free the canvas buffer; the next draw allocates it again and repaints.
void layered_release_buffer(FilamentPathData* data);

/// LV_EVENT_SIZE_CHANGED handler — re-schedules the refresh once layout
/// assigns a real size (the create-time refresh may have bailed pre-layout).
void layered_size_changed_cb(lv_event_t* e);

/// Widget teardown: cancel the pending async refresh and free canvas buffers.
/// The lv_canvas children themselves are deleted by LVGL with the parent.
void layered_teardown(lv_obj_t* obj, FilamentPathData* data);

// ============================================================================
// Topology renderers (ui_filament_path_topology.cpp)
// ============================================================================

/// Paint the full state-tied topology (dispatches on data->topology) into the
/// given layer. Called by the layers module when repainting the overlay canvas.
void render_overlay_content(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data);

/// Paint the per-frame animation overlay (flow chevrons, heat glow, segment tip).
/// Called from the widget's DRAW_POST event every frame.
void render_animation_overlay(lv_obj_t* obj, lv_layer_t* layer, FilamentPathData* data);

/// The number badges of the slots now in the canvas's slot grid, read live from each slot, so a
/// rebuilt grid never leaves a stale badge behind. Returns how many it wrote to @p out.
int lane_badges(const FilamentPathData& data, lv_obj_t* out[FilamentPathData::kMaxSlots]);

} // namespace helix::ui::fpath
