// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file ui_unit_art.h
 * @brief <unit_art tier="full|thumb">: a baked drawing of a filament unit with live lane colours.
 *
 * Layers, bottom to top: the shell's back, each filled lane's tinted region and its shading,
 * then the shell's front. A unit with a sliding selector has one more layer on top, moved to
 * the active gate. A unit with no matching art hides the widget.
 */

#include "ams_unit_shell.h"
#include "dryer_spool_positions.h"
#include "lvgl/lvgl.h"
#include "spool_spin.h"
#include "unit_colors.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace helix {
struct AmsSystemInfo;
struct AmsUnit;
struct SlotInfo;
} // namespace helix

namespace helix::ui::tray {
struct UnitShell;
}

namespace helix::ui {

enum class UnitArtTier { Full, Thumb };

/// How the art shows that its unit is heating.
enum class UnitArtGlow { Off, Steady, Pulsing };

/// Off unless the unit is drying and the board can afford the effect; it only moves where
/// animations are on.
UnitArtGlow unit_art_glow_for(bool drying, bool animations_enabled, bool reduced_effects);

/// Where the chamber lights up, one byte per pixel of a @p w by @p h drawing: the union of the
/// lane regions, softened and spread a little around them, then shadowed by whatever the front
/// layer draws over it. Solid case and frame pieces stay dark; glass lets the light through.
std::vector<uint8_t> unit_art_chamber_mask(const std::vector<uint8_t>& lane_alpha,
                                           const std::vector<uint8_t>& front_alpha, int w, int h);

/// Strength of the glow at one pixel, from the chamber mask and the drawing's own alpha.
uint8_t unit_art_glow_alpha(uint8_t chamber, uint8_t art_alpha);

struct UnitArtLane {
    bool filled = false;
    uint32_t color = 0;
    float fill = 1.0f;        ///< how full its spool is drawn, 0..1
    bool translucent = false; ///< drawn tinted over the swatch checkerboard
};

/// Which drawing a unit that holds no spools uses: spools behind it, or tube stubs.
enum class FeederLook { Spools, Stubs };

/// The look named by the HELIX_UNIT_ART_FEEDER value @p value; Spools unless it says stubs.
FeederLook parse_feeder_look(const char* value);

/// The asset path, without extension or layer, of a unit's drawing at @p lanes bays.
std::string unit_art_base_stem(const tray::UnitShell& shell, int lanes, UnitArtTier tier,
                               FeederLook look);

/// What one bay shows.
UnitArtLane unit_art_lane(const SlotInfo& slot);

/// The drawing this printer's user picked for each of @p info's units (Settings > Multi-Filament
/// System Management > Unit Type), as the resolver takes them. Every unit picture reads it.
tray::ShellChoices unit_art_choices(const AmsSystemInfo& info);

/// The colors this printer's user picked for @p unit (Colors in the unit's settings): the
/// regions its drawing bakes masks for take them.
UnitColors unit_art_colors(const AmsUnit& unit);

/// The picks that take effect, by unit identity: a unit whose pick the resolver draws. A
/// screen laid out for one set lays itself out again when the set changes; units coming,
/// going or reordering with no pick in play change nothing.
std::map<std::string, std::string> unit_art_effective_picks(const AmsSystemInfo& info);

/// What the labels over the lanes carry that takes room, and so sizes the drawing: the lanes
/// with several tools, whose badges widen with them, and which units have a lane that says what is
/// left on its spool. A change lays the unit view out again, as a new drawing pick does; a new
/// number does not.
std::string lane_labels_layout_key(const AmsSystemInfo& info);

/// The shell unit @p unit_index is drawn with: the user's pick, else detection.
const tray::UnitShell* unit_art_shell_for(const AmsSystemInfo& info, int unit_index,
                                          bool has_dryer = false);

/// What a picture shows: the one unit, or the whole device it is part of. They differ only for
/// a device a backend reports as several units (tray::device_shell_for).
enum class UnitArtScope { Unit, Device };

/// Whether the unit, or its device, has art for exactly the bays it reports.
bool unit_art_available(const AmsSystemInfo& info, int unit_index, bool has_dryer = false,
                        UnitArtScope scope = UnitArtScope::Unit);

/// Whether the drawing named @p drawing_id (a tray::UnitShell id) has art at its own lane count.
bool unit_art_drawing_available(const std::string& drawing_id);

/// How many spools the drawing named @p drawing_id holds, or 0 when it has no art.
int unit_art_drawing_bays(const std::string& drawing_id);

void register_unit_art_widget();
lv_obj_t* unit_art_create(lv_obj_t* parent, UnitArtTier tier);
void unit_art_set_unit(lv_obj_t* art, const AmsSystemInfo& info, int unit_index,
                       bool has_dryer = false, UnitArtScope scope = UnitArtScope::Unit);

/// Show the drawing named @p drawing_id for a device with no filament system behind it, such as
/// a standalone dryer, with @p lanes in its bays (a bay past them is a bare reel). Empty
/// @p lanes: nothing says what the bays hold, so each shows a stand-in spool. Hides the
/// widget when the drawing has no art.
void unit_art_set_drawing(lv_obj_t* art, const std::string& drawing_id,
                          const std::vector<UnitArtLane>& lanes = {});

/// The bays of a standalone dryer's drawing, from what the user said each of its @p bays
/// places holds: each assigned place its spool, each other place a bare reel. Empty when
/// nothing is assigned, which leaves unit_art_set_drawing() its stand-ins.
std::vector<UnitArtLane> dryer_drawn_lanes(const standalone_dryer::SpoolPositions& positions,
                                           int bays, const standalone_dryer::LaneReader& read_lane);

/// Whether the widget currently shows its single flattened image.
bool unit_art_is_flattened(lv_obj_t* art);

/// While one lives, no drawing builds its flattened image; each that asked builds it once
/// when the last hold ends, at the size it then has. A view that lays a drawing out at several
/// sizes before it settles holds it, so the image is built once instead of per size.
/// Meanwhile a held drawing has no pixel outline (unit_art_row_right_edges(),
/// unit_art_column_tops()) at its new size.
class UnitArtFlattenHold {
  public:
    UnitArtFlattenHold();
    ~UnitArtFlattenHold();
    UnitArtFlattenHold(const UnitArtFlattenHold&) = delete;
    UnitArtFlattenHold& operator=(const UnitArtFlattenHold&) = delete;
};

/// Show @p glow inside the drawing. A widget without a drawing yet shows none.
void unit_art_set_glow(lv_obj_t* art, UnitArtGlow glow);

/// The glow image, or nullptr when no glow has been shown.
lv_obj_t* unit_art_glow_obj(lv_obj_t* art);

/// The tinted image of @p lane, or nullptr before the widget has art.
lv_obj_t* unit_art_lane_color_obj(lv_obj_t* art, int lane);

/// The drawing's width over its height, or 0 when it has no baked lane geometry.
float unit_art_aspect(lv_obj_t* art);

/// Where lane @p lane's spool (its flanges' bounds) and outlet stand in @p art at its current
/// size, relative to the widget, from the bake's lane geometry. False without geometry.
bool unit_art_lane_place(lv_obj_t* art, int lane, lv_area_t& spool, lv_point_t& outlet);

/// The part of @p art at lane @p lane's outlet that its number badge stands clear of, at the
/// widget's current size, relative to the widget. False where the drawing marks none.
bool unit_art_lane_mark(lv_obj_t* art, int lane, lv_area_t& mark);

/// The two ends of the unit's bottom edge as drawn at @p art's current size, relative to the
/// widget, from the bake. False without geometry.
bool unit_art_bottom_edge(lv_obj_t* art, lv_point_t& a, lv_point_t& b);

/// Whether the drawing shows its lanes' prep sensors (they redden on a fault).
bool unit_art_draws_prep(lv_obj_t* art);

/// What the drawing covers at @p art's current size, relative to the widget.
bool unit_art_drawn_area(lv_obj_t* art, lv_area_t& out);

/// Whether each show sizes a center-aligned @p art so the drawing itself, not the frame it is
/// baked in, is as large as its parent's content box allows and centered in it; XML
/// `fit="drawing"`. The widget's transparent margin may then reach past the parent. Takes effect
/// at the next show, which a parent that changes size must call once its layout has settled.
void unit_art_set_fit_drawing(lv_obj_t* art, bool fit);

/// The rightmost x the unit covers in each row of @p art, relative to the widget, read from
/// its flattened image (its soft shadow does not count): -1 where a row is empty. False while the
/// drawing is not flattened at its current size.
bool unit_art_row_right_edges(lv_obj_t* art, std::vector<int32_t>& out);

/// The topmost y the unit covers in each column of @p art, relative to the widget, read as
/// unit_art_row_right_edges() reads its rows: -1 where a column is empty. False while the
/// drawing is not flattened at its current size.
bool unit_art_column_tops(lv_obj_t* art, std::vector<int32_t>& out);

/// How one lane of the drawing is marked.
struct UnitArtLaneMark {
    bool glow = false; ///< soft light just behind the spool, in @p color
    lv_color_t color{};
    bool dim = false;    ///< the spool faded into the card, as a bay that is not there
    bool absent = false; ///< no spool in the bay: its spool is not drawn at all
    bool ghost = false;  ///< a remembered spool, not confirmed there: see-through, grayed, dashed
    bool prep_fault = false; ///< its prep sensor reports a fault: the drawn sensor turns red
    bool outline = false;    ///< a finger is down on it: a bright solid ring on both flanges
};

/// Marks each lane of @p art, in its own place in the drawing's depth: a glow just behind
/// the lane's spool and a dim just in front of it, so whatever stands nearer covers both.
/// Lanes past @p marks keep none.
void unit_art_set_lane_marks(lv_obj_t* art, const std::vector<UnitArtLaneMark>& marks);

/// The mark lane @p lane shows.
UnitArtLaneMark unit_art_lane_mark(lv_obj_t* art, int lane);

/// The drawing's layers in the order they are composed, back to front: "back", each lane's
/// stack left to right ("lane<N>_glow", "lane<N>_body", "lane<N>_tint", "lane<N>_shade",
/// "lane<N>_dim", "lane<N>_rim", as the drawing has them), then "front" and, on a full
/// drawing, "sensor_faults". A unit colored by the user (unit_art_colors) whose drawing bakes
/// region masks adds "back_<region>_tint" and "back_<region>_shade" after "back", and
/// "front_<region>_tint" and "front_<region>_shade" after "front".
std::vector<std::string> unit_art_compose_order(lv_obj_t* art);

/// Whether lane @p lane's filament is masked to a part-wound spool, and to what percent.
int unit_art_lane_fill_pct(lv_obj_t* art, int lane);

/// Turn lane @p lane's spool as @p spin says (decide_spool_spin): both flanges' vents rotate
/// together in their own planes, under whatever stands in front of them. Only a full drawing whose
/// bake has the vents apart turns; a stopped spool holds its angle. A spin asked of an art that is
/// off screen is kept and starts when the art is next drawn.
void unit_art_set_lane_spin(lv_obj_t* art, int lane, const SpoolSpin& spin);

/// Pause every unit art's turning spools while the display sleeps and resume them on wake.
/// Application's display sleep callback calls it; each spool keeps its requested spin.
void unit_art_set_display_asleep(bool asleep);

/// How far lane @p lane's near flange has turned in its own plane, in degrees within
/// (-180, 180]: positive from the unit's back toward up, so its front edge moves down.
float unit_art_lane_spin_angle(lv_obj_t* art, int lane);

/// The image drawing lane @p lane's turning near flange (or @p far_flange), or nullptr before
/// it first turns.
lv_obj_t* unit_art_lane_spin_obj(lv_obj_t* art, int lane, bool far_flange = false);

/// The image currently showing the sliding selector, or nullptr for a unit without one.
lv_obj_t* unit_art_carriage_obj(lv_obj_t* art);

} // namespace helix::ui
