// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The unit view's labels over a drawn unit, their ticks, the lane numbers under its art, and
// the size a drawn unit takes to leave its path room.

#include "ui_ams_detail_labels.h"

#include "ui_ams_detail.h"
#include "ui_ams_detail_tray.h"
#include "ui_ams_lane_spool.h"
#include "ui_ams_slot.h"
#include "ui_ams_slot_layout.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_spool_canvas.h"
#include "ui_toolhead_badge.h"
#include "ui_toolhead_view.h"
#include "ui_unit_art.h"
#include "ui_utils.h"

#include "ams_lane_state.h"
#include "ams_state.h"
#include "ams_tray_projection.h"
#include "core/update_queue.h"
#include "filament_tube_stroker.h"
#include "filament_variants.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix/ui/text_metrics.h"
#include "panel_widget_size.h"
#include "path_view_scale.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using helix::ui::ams_tray::s_tray;
namespace tray = helix::ui::tray;

namespace helix::ui::ams_detail_layout {

/// The column the unit view and its path stand in, or null where they have none: the AMS
/// panel's column (a single unit), or the overview's page for one unit.
lv_obj_t* view_column(lv_obj_t* from) {
    for (lv_obj_t* o = from; o; o = lv_obj_get_parent(o)) {
        const char* name = lv_obj_get_name(o);
        if (name && (std::strcmp(name, "left_column") == 0 ||
                     std::strcmp(name, "unit_detail_container") == 0))
            return o;
    }
    return nullptr;
}

namespace {
/// A drawn unit too tall for the path below it at full size takes smaller spools: the size
/// ams_detail_sync_lane_entry() found for one unit, slot count, width and screen.
struct SpoolHeightCap {
    int unit = -2;
    int slot_count = 0;
    int32_t available_width = 0, screen_w = 0, screen_h = 0;
    int32_t spool = 0;
};

bool same_key(const SpoolHeightCap& a, const SpoolHeightCap& b) {
    return a.unit == b.unit && a.slot_count == b.slot_count &&
           a.available_width == b.available_width && a.screen_w == b.screen_w &&
           a.screen_h == b.screen_h;
}

/**
 * How large a drawn unit's spools are, so the path under it gets the room it needs.
 *
 * The rule: a unit takes the size its row gives it (natural_spool_layout()) unless the path
 * under it, at the least height that lays the path out, then runs past the column's foot (or,
 * under a view scale, the drawing past the column's top). Then its spools shrink by what the
 * path lacks, never below a floor: half its row's size with no view scale, where a head too
 * tall for what is left shrinks instead (compute_linear_hub_frame()); a third under a view
 * scale, whose head keeps its size at every height, so the unit gives up more. Under a view
 * scale the unit also grows back into room the path leaves.
 *
 * The loop: the panel lays the unit out at spool_for(); ams_detail_sync_lane_entry() measures
 * the path and asks fit_*(); a true answer makes the panel lay the unit's slots out again at
 * the new size (AmsPanel::resize_slots(), AmsOverviewPanel::resize_detail_slots()). It ends
 * because each answer moves toward a size that stays: without a view scale the cap only ever
 * falls for one row; with one, a size once seen too tall is never grown back to, a size the row
 * draws a pixel off counts as settled, and a settled row stays until its path no longer fits.
 * The panel's pass limit (kAmsDetailMaxRelayoutPasses) bounds it whatever the drawing does.
 *
 * Every size is kept for one key (unit, slot count, row width, screen): a new key starts over.
 */
class UnitSizer {
  public:
    /// A new view: nothing is known about its rows.
    void reset() {
        *this = {};
    }

    /// The spools are drawn at @p size: a cap the row draws a pixel off (its rounding) is the
    /// size it shows.
    void note_drawn(int32_t size) {
        if (cap_.spool > 0 && std::abs(cap_.spool - size) <= 1)
            cap_.spool = size;
    }

    /// The size @p natural's row draws its spools at: its own, or less where it was capped.
    int32_t spool_for(const SpoolHeightCap& natural) const {
        if (cap_.spool > 0 && same_key(cap_, natural))
            return std::min(natural.spool, cap_.spool);
        return natural.spool;
    }

    /// With no view scale: the unit drawn at @p now spools, its drawing @p art_h tall, has a
    /// path @p overflow px past the column's foot. True when it must be laid out again smaller.
    bool fit_unscaled(float now, int32_t art_h, int32_t overflow, const SpoolHeightCap& layout);

    /// Under a view scale: as fit_unscaled(), @p overflow negative where the path leaves room.
    /// Solves for the size whose overflow is zero in one step, growing as well as shrinking.
    /// True when the unit must be laid out again at a new size. @p exact allows no slack past
    /// the foot: a content-high path ends at the screen's foot, its head with it.
    bool fit_scaled(int32_t now, int32_t art_h, int32_t overflow, const SpoolHeightCap& layout,
                    bool exact = false);

  private:
    void cap_at(const SpoolHeightCap& layout, int32_t spool) {
        cap_ = layout;
        cap_.spool = spool;
    }

    SpoolHeightCap cap_;         ///< the size the row is to draw at, for its key
    SpoolHeightCap settled_;     ///< the key the unit settled at (view scale)
    SpoolHeightCap too_big_;     ///< the smallest size seen too tall for its key (view scale)
    SpoolHeightCap tried_;       ///< the last size tried for a key (view scale) ...
    int32_t tried_overflow_ = 0; ///< ... and how far its path ran over
};
UnitSizer s_sizer;

int s_layout_unit = -2;         // the unit ams_detail_create_slots() lays out
bool s_layout_path_art = false; // that unit's selector is drawn in the path, under its tray
// A widget of the view it lays out; it lets go when the view is deleted.
helix::ui::WidgetRef s_layout_view;
helix::ui::PathViewScale s_view_scale;

/// The height a path container that fills its column (flex grow) stands short of the room the
/// column gives it: flex sizes a growing item without its margins, so a negative top margin
/// (the container tucked up under the unit) lifts its bottom by as much. The canvas reaches
/// down by it, as far as the column's foot where nothing follows the container, and no further
/// than the container's bottom margin keeps what does follow clear (the AMS panel's
/// endless-spool status, the overview's page dots).
int32_t tucked_container_shortfall(lv_obj_t* box) {
    if (lv_obj_get_style_flex_grow(box, LV_PART_MAIN) <= 0)
        return 0;
    int32_t reach = std::max<int32_t>(0, -lv_obj_get_style_margin_top(box, LV_PART_MAIN));
    lv_obj_t* parent = lv_obj_get_parent(box);
    bool after = false;
    for (uint32_t i = 0; parent && i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t* sibling = lv_obj_get_child(parent, (int32_t)i);
        if (sibling == box) {
            after = true;
        } else if (after && !lv_obj_is_hidden(sibling) && !lv_obj_is_floating(sibling)) {
            reach = std::min(
                reach, std::max<int32_t>(0, lv_obj_get_style_margin_bottom(box, LV_PART_MAIN)));
            break;
        }
    }
    return reach;
}

/// A column sized to its content (portrait, the sidebar below it) takes this share of the
/// viewport it scrolls in.
constexpr float kStackedColumnShare = 0.7f;

/// The height the column may take: its own where the screen sizes it (landscape); where it is
/// sized to its content (portrait), a fixed share of the viewport it scrolls in, so what the
/// sidebar shows for one unit or another never changes the scale.
int32_t view_column_height(lv_obj_t* column) {
    if (lv_obj_get_style_height(column, LV_PART_MAIN) != LV_SIZE_CONTENT ||
        lv_obj_get_style_flex_grow(column, LV_PART_MAIN) > 0)
        return lv_obj_get_content_height(column);
    for (lv_obj_t* o = lv_obj_get_parent(column); o; o = lv_obj_get_parent(o)) {
        if (lv_obj_get_style_height(o, LV_PART_MAIN) != LV_SIZE_CONTENT)
            return (int32_t)std::lround((float)lv_obj_get_content_height(o) * kStackedColumnShare);
    }
    return lv_obj_get_content_height(column);
}

int32_t head_glyph_width(int32_t scale) {
    const helix::ui::GlyphBounds b = helix::ui::toolhead_glyph_bounds(0, 0, scale);
    return b.right - b.left;
}

/// Recomputes the view scale from the column @p from (a live widget of the view) stands in.
/// The shared scale changes only once the new one is whole; it is logged when it changes.
const helix::ui::PathViewScale& refresh_view_scale(lv_obj_t* from) {
    static int32_t s_logged_column = -1;
    lv_obj_t* column = from ? view_column(from) : nullptr;
    if (!column) {
        s_view_scale = {};
        return s_view_scale;
    }
    const int32_t h = view_column_height(column);
    const char* font_name = lv_xml_get_const(nullptr, "font_small");
    const lv_font_t* font = font_name ? lv_xml_get_font(nullptr, font_name) : nullptr;
    const helix::ui::PathViewScale scale = helix::ui::path_view_scale(
        h, helix::ui::kPathTubeLimits, head_glyph_width, font ? lv_font_get_line_height(font) : 0);
    s_view_scale = scale;
    if (h != s_logged_column) {
        s_logged_column = h;
        spdlog::debug("[AmsDetail] View scale: column {} unit {:.2f} tube {} sensor_r {} hub_h {} "
                      "cap_h {} head {} (w {}) hub_min_w {} spool_max {} in_hub {} "
                      "badge {} label {}",
                      h, scale.unit, scale.tube_gauge, scale.sensor_r, scale.hub_h, scale.cap_h,
                      scale.head_scale, head_glyph_width(scale.head_scale), scale.hub_min_w,
                      scale.spool_max, scale.buffer_in_hub, scale.badge_d, scale.label_font_px);
    }
    return s_view_scale;
}

/// The faces of the theme's small text, in ascending size: the labels and badge numbers over a
/// unit take the one nearest the view scale's size that this build links.
struct LightFace {
    int32_t px;
    const char* name;
};
constexpr LightFace kLightFaces[] = {
    {10, "noto_sans_light_10"}, {11, "noto_sans_light_11"}, {12, "noto_sans_light_12"},
    {14, "noto_sans_light_14"}, {16, "noto_sans_light_16"}, {18, "noto_sans_light_18"},
    {20, "noto_sans_light_20"}, {26, "noto_sans_light_26"}, {32, "noto_sans_light_32"},
};

/// The linked light face nearest @p px; null with none linked.
const lv_font_t* light_face(int32_t px) {
    int32_t sizes[std::size(kLightFaces)];
    const lv_font_t* fonts[std::size(kLightFaces)];
    int n = 0;
    for (const LightFace& f : kLightFaces) {
        if (const lv_font_t* font = lv_xml_get_font_silent(nullptr, f.name)) {
            sizes[n] = f.px;
            fonts[n++] = font;
        }
    }
    const int32_t want = helix::ui::nearest_face_px(px, sizes, n);
    for (int i = 0; i < n; ++i) {
        if (sizes[i] == want)
            return fonts[i];
    }
    return nullptr;
}

/// What @p unit's spools in a row @p available_width wide of @p slot_count slots size to on
/// this screen with no cap: the key a cap is kept under, and the size it caps.
SpoolHeightCap natural_spool_layout(int unit, int32_t available_width, int slot_count,
                                    lv_obj_t* view) {
    SpoolHeightCap k;
    k.unit = unit;
    k.slot_count = slot_count;
    k.available_width = available_width;
    lv_display_t* disp = lv_display_get_default();
    if (disp) {
        k.screen_w = lv_display_get_horizontal_resolution(disp);
        k.screen_h = lv_display_get_vertical_resolution(disp);
    }
    const int32_t shorter = std::min(k.screen_w, k.screen_h);
    const helix::ui::PathViewScale& scale = refresh_view_scale(view);
    // Units grow to the view scale's spool, except a tray-drawn one whose selector the path
    // draws: it keeps the screen's share as well, which leaves that drawing its room.
    const bool path_art = unit == s_layout_unit && s_layout_path_art;
    const int32_t share = shorter > 0 ? shorter / 5 : helix::ui::ams_slot_spool_size();
    const int32_t cap = scale.spool_max <= 0 ? share
                        : path_art           ? std::min(scale.spool_max, share)
                                             : scale.spool_max;
    k.spool = tray::fit_spool_size((float)available_width, slot_count, cap);
    // Under a view scale a unit already drawn takes the width its drawing allows: the drawing
    // scales with its spools, often narrower than the generic tray the fit above measures.
    lv_area_t drawn;
    if (scale.unit > 0 && s_tray.art && s_tray.art_obj && s_tray.unit_index == unit &&
        s_tray.lane_count == slot_count && s_tray.spool_size > 0 &&
        helix::ui::unit_art_drawn_area(s_tray.art_obj, drawn) && lv_area_get_width(&drawn) > 0) {
        const float per_spool = (float)lv_area_get_width(&drawn) / s_tray.spool_size;
        k.spool = std::min<int32_t>(cap, (int32_t)((float)available_width / per_spool));
    }
    return k;
}
} // namespace

namespace {
/// The width the whole text of @p slot's material label takes, in its @p short_form or not.
int32_t label_whole(lv_obj_t* slot, bool short_form) {
    lv_obj_t* label = ui_ams_slot_get_material_label(slot);
    return helix::ui::text_width(ui_ams_slot_get_material_text(slot, short_form).c_str(),
                                 lv_obj_get_style_text_font(label, LV_PART_MAIN),
                                 lv_obj_get_style_text_letter_space(label, LV_PART_MAIN)) +
           1;
}

/// The room beside @p slot's label its tool tag takes (place_tool_badges()): its width on each
/// side, since the label stays centered on its spool; 0 with no tag shown. A unit on a page of
/// a paged hub counts no tag in its rows, so its hub stands still from page to page; there the
/// tag keeps to the label's own room.
int32_t label_tag_room(lv_obj_t* slot) {
    int32_t side = 0;
    lv_obj_t* tag = ui_ams_slot_get_tool_badge(slot);
    if (s_tray.unit_index < 0 && tag && !lv_obj_is_hidden(tag) &&
        lv_obj_get_style_opa(tag, LV_PART_MAIN) > 0) {
        lv_obj_update_layout(tag);
        side = lv_obj_get_width(tag) + 3;
    }
    return 2 * side;
}

/// Characters a label over a drawn unit keeps before its ellipsis, at the least.
constexpr int kLabelReadableChars = 3;

/// The width @p slot's material label over a drawn unit asks for: its whole text, or at least
/// its first kLabelReadableChars characters and an ellipsis; in its @p short_form or not.
int32_t label_need(lv_obj_t* slot, bool short_form) {
    lv_obj_t* label = ui_ams_slot_get_material_label(slot);
    const std::string text = ui_ams_slot_get_material_text(slot, short_form);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t space = lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);
    const int32_t whole = helix::ui::text_width(text.c_str(), font, space);
    std::string head;
    int chars = 0;
    for (const char* p = text.c_str(); *p && chars <= kLabelReadableChars; ++p) {
        if ((static_cast<unsigned char>(*p) & 0xC0) != 0x80 && ++chars > kLabelReadableChars)
            break;
        head += *p;
    }
    if (chars <= kLabelReadableChars)
        return whole;
    return std::min(whole, helix::ui::text_width((head + "...").c_str(), font, space));
}

/// Which of @p slot's lane sensors its backend reports a fault at.
helix::LaneSensor lane_sensor_fault(lv_obj_t* slot) {
    const int global = slot ? (int)reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot)) : -1;
    helix::AmsBackend* backend = helix::AmsState::instance().get_backend();
    if (!backend || global < 0)
        return helix::LaneSensor::NONE;
    const helix::SlotInfo info = backend->get_slot_info(global);
    return info.error ? info.error->sensor : helix::LaneSensor::NONE;
}

/// Whether a lane over a drawn unit shows its label: a lane with no spool shows a "+" in its
/// bay instead; a ghost keeps the name it remembers. Read from the backend, which the spool's
/// own drawing may not have caught up with yet.
bool lane_shows_label(lv_obj_t* slot) {
    if (!slot)
        return false;
    const int global = (int)reinterpret_cast<intptr_t>(lv_obj_get_user_data(slot));
    helix::AmsBackend* backend = helix::AmsState::instance().get_backend();
    if (backend && global >= 0)
        return helix::ui::classify_lane(backend->get_slot_info(global)) !=
               helix::ui::LaneState::Empty;
    lv_obj_t* spool = lv_obj_find_by_name(slot, "lane_spool");
    return !(spool && helix::ui::ams_lane_spool_empty(spool));
}

/// Gives each of a unit's @p n lanes that shows a label its short form, kept apart from the
/// others' (filament::short_labels()), before anything measures them.
void give_short_labels(lv_obj_t* const slots[], int n) {
    std::vector<std::string> names;
    std::vector<lv_obj_t*> shown;
    for (int i = 0; i < n; ++i) {
        if (!lane_shows_label(slots[i]))
            continue;
        names.push_back(ui_ams_slot_get_material_text(slots[i], false));
        shown.push_back(slots[i]);
    }
    const std::vector<std::string> shorts = ::filament::short_labels(names);
    for (size_t k = 0; k < shown.size(); ++k)
        ui_ams_slot_set_short_material(shown[k], names[k], shorts[k]);
}
} // namespace

const lv_font_t* leader_label_font(lv_obj_t* view) {
    const helix::ui::PathViewScale& scale = refresh_view_scale(view);
    const lv_font_t* font = scale.unit > 0 ? light_face(scale.label_font_px) : nullptr;
    return font ? font : theme_manager_get_font("font_small");
}

LaneBadgeLook lane_badge_look(lv_obj_t* view) {
    const helix::ui::PathViewScale& scale = refresh_view_scale(view);
    const lv_font_t* font = scale.unit > 0 ? light_face(scale.badge_font_px) : nullptr;
    if (!font)
        return {0, theme_manager_get_font("font_small")};
    return {scale.badge_d, font};
}

void note_drawn_spool_size(int32_t size) {
    s_sizer.note_drawn(size);
}

void forget_layout_memory() {
    s_sizer.reset();
    s_tray.label_rows = {};
}

void set_layout_unit(int unit_index, lv_obj_t* view, bool path_art) {
    s_layout_unit = unit_index;
    s_layout_path_art = path_art;
    if (!s_layout_view.get() || view != s_layout_view.get())
        s_sizer.reset();
    s_layout_view = view;
}

/// The most rows the labels over the lanes take: two on a compact screen, whose height the unit
/// needs more than a third row of names; the labels shorten instead.
static bool over_lane_labels_compact() {
    return helix::widget_size::current_breakpoint() <= UiBreakpoint::Tiny;
}

static int over_lane_label_max_rows() {
    return over_lane_labels_compact() ? 2 : helix::ui::kAmsOverLaneMaxRows;
}

/// How the labels over the lanes stand: their short forms (filament::short_labels()) or their
/// whole names, and
/// whether a crowded row packs them (helix::ui::ams_over_lane_label_spans()).
struct OverLaneLabelForm {
    bool short_form = false;
    bool pack = false;
};

/// The form of the labels over the lanes at @p x, @p whole wide with their whole names and
/// @p base wide with their short forms, which are single words where @p base_one_word. On a
/// compact screen, where a second row of names costs the unit its height, they read their short
/// forms when their whole names take more than one row and the short forms, packed, take one;
/// or when the whole names fit in none of its rows. Elsewhere, whole names unpacked.
static OverLaneLabelForm over_lane_label_form(const float x[], const int32_t whole[],
                                              const int32_t base[], bool base_one_word, int n,
                                              int32_t gap, float lo, float hi) {
    using helix::ui::ams_over_lane_labels_fit;
    if (!over_lane_labels_compact() || ams_over_lane_labels_fit(x, whole, n, gap, lo, hi, 1))
        return {};
    if (base_one_word && ams_over_lane_labels_fit(x, base, n, gap, lo, hi, 1, true))
        return {true, true};
    for (int rows = 2; rows <= over_lane_label_max_rows(); ++rows) {
        if (ams_over_lane_labels_fit(x, whole, n, gap, lo, hi, rows))
            return {};
    }
    return {true, base_one_word};
}

/// Whether @p slot's label reads one word in its base-material form.
static bool label_base_one_word(lv_obj_t* slot) {
    return ui_ams_slot_get_material_text(slot, true).find(' ') == std::string::npos;
}

int over_lane_label_rows(const helix::ui::WidgetRef slot_widgets[], int count,
                         const AmsSlotLayout& layout, lv_obj_t* slot_area) {
    const int32_t gap = theme_manager_get_spacing("space_xs");
    // Rows estimated at the slots' pitch, to reserve their height; the tray places them
    // over the drawn spools.
    float x[kAmsDetailMaxSlots];
    int32_t whole[kAmsDetailMaxSlots], base[kAmsDetailMaxSlots], need[kAmsDetailMaxSlots];
    int lane_of[kAmsDetailMaxSlots];
    int shown = 0;
    bool one_word = true;
    lv_obj_t* slots[kAmsDetailMaxSlots] = {};
    for (int i = 0; i < count && i < kAmsDetailMaxSlots; ++i)
        slots[i] = slot_widgets[i];
    give_short_labels(slots, std::min(count, kAmsDetailMaxSlots));
    // Measured in the face they are drawn in over the unit.
    const lv_font_t* font = leader_label_font(slot_area);
    for (int i = 0; i < count && shown < kAmsDetailMaxSlots; ++i) {
        lv_obj_t* label =
            slot_widgets[i] ? ui_ams_slot_get_material_label(slot_widgets[i]) : nullptr;
        if (label) {
            // DECLARATIVE_OK: computed font; the labels over a unit grow with its drawing
            lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
        }
        if (!label || !lane_shows_label(slot_widgets[i]))
            continue;
        x[shown] = (float)(i * (layout.slot_width - layout.overlap));
        whole[shown] = label_whole(slot_widgets[i], false);
        base[shown] = label_whole(slot_widgets[i], true);
        one_word = one_word && label_base_one_word(slot_widgets[i]);
        lane_of[shown++] = i;
    }
    const float row_w = (float)lv_obj_get_content_width(slot_area);
    const float start = (float)(layout.centering_offset + layout.slot_width / 2);
    const OverLaneLabelForm form =
        over_lane_label_form(x, whole, base, one_word, shown, gap, -start, row_w - start);
    for (int k = 0; k < shown; ++k) {
        lv_obj_t* slot = slot_widgets[lane_of[k]];
        if (form.short_form)
            whole[k] = base[k];
        need[k] = label_need(slot, form.short_form);
    }
    return helix::ui::ams_over_lane_label_rows(x, whole, need, shown, gap, -start, row_w - start,
                                               over_lane_label_max_rows(), form.pack);
}

/// How far below where a lane's tube leaves a drawn unit's bottom edge its sensor band stands:
/// just under the foot, the lane's number standing on the unit's face above it.
int32_t art_lane_band_drop() {
    return std::max<int32_t>(2, theme_manager_get_spacing("space_xs"));
}

namespace {
/// Where a drawn unit's bottom edge crosses screen column @p x, from its two ends.
float edge_y_at(lv_point_t a, lv_point_t b, float x) {
    return b.x == a.x ? (float)a.y
                      : (float)a.y + (float)(b.y - a.y) * (x - (float)a.x) / (float)(b.x - a.x);
}

/// How tall @p obj's content stands, though a flex parent may have squeezed it shorter:
/// down to the lowest visible descendant, and its bottom padding.
int32_t natural_height(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int32_t lowest = a.y2;
    std::vector<lv_obj_t*> pending{obj};
    while (!pending.empty()) {
        lv_obj_t* o = pending.back();
        pending.pop_back();
        for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
            lv_obj_t* c = lv_obj_get_child(o, (int32_t)i);
            if (lv_obj_is_hidden(c))
                continue;
            lv_area_t ca;
            lv_obj_get_coords(c, &ca);
            lowest = std::max(lowest, ca.y2);
            pending.push_back(c);
        }
    }
    return lowest - a.y1 + 1 + lv_obj_get_style_pad_bottom(obj, LV_PART_MAIN);
}

/// The lowest the diagram holding @p obj may reach on screen: the bottom of the nearest
/// ancestor that scrolls (what lies below it there is reached by scrolling), else of its
/// topmost ancestor below the screen; less, in each column that does not scroll, what stands
/// below the diagram at its natural height.
int32_t on_screen_bottom(lv_obj_t* obj) {
    int32_t below = 0;
    lv_obj_t* top = obj;
    for (lv_obj_t* o = obj; lv_obj_get_parent(o) && lv_obj_get_parent(lv_obj_get_parent(o));
         o = lv_obj_get_parent(o)) {
        lv_obj_t* parent = lv_obj_get_parent(o);
        top = parent;
        if (lv_obj_is_scrollable(parent) && (lv_obj_get_scroll_dir(parent) & LV_DIR_VER))
            break;
        if (lv_obj_get_style_flex_flow(parent, LV_PART_MAIN) != LV_FLEX_FLOW_COLUMN)
            continue;
        bool after = false;
        for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
            lv_obj_t* sibling = lv_obj_get_child(parent, (int32_t)i);
            if (sibling == o)
                after = true;
            else if (after && !lv_obj_is_hidden(sibling) && !lv_obj_is_floating(sibling))
                below += natural_height(sibling);
        }
    }
    lv_area_t a;
    lv_obj_get_coords(top, &a);
    return a.y2 - below;
}

bool UnitSizer::fit_scaled(int32_t now, int32_t art_h, int32_t overflow,
                           const SpoolHeightCap& layout, bool exact) {
    // A path a pixel or two past the foot still shows whole, where the column's foot is not the
    // screen's (@p exact: a content-high path ends at it, its head with it).
    const int32_t slack = exact ? 0 : 2;
    // Below this many pixels of overflow per spool pixel the two sizes tried say nothing
    // reliable about the path's response.
    constexpr float kMinOverflowPerPx = 0.05f;
    if (art_h <= 0 || now <= 0)
        return false;
    // Once a unit has settled at a size for its row and screen, later passes (a lane filling,
    // a label changing) leave it there unless the path no longer fits: it does not hunt.
    if (same_key(settled_, layout) && overflow <= slack) {
        cap_at(layout, now);
        return false;
    }
    // Growing the unit by a fraction moves the path's foot down by its own height times that
    // fraction: the size whose overflow is zero. The bus under it follows the unit's own edge,
    // so it asks no more height as the unit grows.
    const float growth_fraction = -(float)overflow / (float)art_h;
    // The drawing scales with its spools only roughly: a size seen too tall for this row is
    // never grown back to, so the size settles instead of trading a pixel back and forth.
    if (!same_key(too_big_, layout)) {
        too_big_ = layout;
        too_big_.spool = INT32_MAX;
    }
    const bool over = overflow > slack;
    if (over)
        too_big_.spool = std::min(too_big_.spool, now);
    // It never shrinks below a third of its row's size, and never grows to get there.
    const int32_t floor_spool = over ? std::min(layout.spool / 3, now) : layout.spool / 3;
    float estimate = (float)now * (1.0f + growth_fraction);
    // A second size tried at this row: the overflow it gave against the one now gives the
    // path's real response to the unit's size.
    if (same_key(tried_, layout) && tried_.spool != now) {
        const float per_px = (float)(tried_overflow_ - overflow) / (float)(tried_.spool - now);
        if (per_px > kMinOverflowPerPx)
            estimate = (float)now - (float)overflow / per_px;
    }
    tried_ = layout;
    tried_.spool = now;
    tried_overflow_ = overflow;
    int32_t spool =
        std::clamp<int32_t>((int32_t)std::floor(estimate), floor_spool,
                            std::max(floor_spool, std::min(layout.spool, too_big_.spool - 1)));
    // A row that rounds to a size above the cap it was given draws no smaller for the same
    // cap again: ask below what it drew by as much as it overshot.
    if (over && same_key(cap_, layout) && cap_.spool > 0 && now > cap_.spool && spool >= cap_.spool)
        spool = std::max(floor_spool, cap_.spool - (now - cap_.spool));
    if (spool == now || (over && spool > now) || (!over && spool <= now + 1)) {
        // Settled: the cap is the size it shows.
        settled_ = layout;
        cap_at(layout, now);
        return false;
    }
    settled_ = {};
    cap_at(layout, spool);
    spdlog::debug("[AmsDetail] Unit {} drawn at {} for a path {} px {}: spools at {}", layout.unit,
                  now, std::abs(overflow), overflow > 0 ? "over" : "under", spool);
    return true;
}

bool UnitSizer::fit_unscaled(float now, int32_t art_h, int32_t overflow,
                             const SpoolHeightCap& layout) {
    if (overflow <= 0)
        return false;
    // The drawing scales with its spools: shrinking it by the overflow gives the path that room.
    // A unit keeps at least half the size its width gives it, so its drawing still reads; where
    // that is not enough the head below gives up the rest.
    const int32_t floor_spool = layout.spool / 2;
    const int32_t spool =
        std::max<int32_t>(floor_spool, (int32_t)(now * (float)(art_h - overflow) / (float)art_h));
    const bool same = same_key(cap_, layout);
    if (spool >= now || (same && cap_.spool > 0 && spool >= cap_.spool))
        return false;
    cap_at(layout, spool);
    spdlog::debug("[AmsDetail] Unit {} overflows its path by {} px: spools capped at {}",
                  layout.unit, overflow, spool);
    return true;
}

/// The path under a drawn unit gets its full-size height; see ams_detail_sync_lane_entry().
/// @p layout is the shown unit's row at its natural size, which a cap is kept under.
bool ams_detail_fit_unit_to_path(lv_obj_t* canvas, int32_t reach, const SpoolHeightCap& layout) {
    const int32_t need = ui_filament_path_canvas_required_height(canvas);
    if (need <= 0 || !s_tray.art || s_tray.art_drawn_h <= 0)
        return false;
    lv_obj_t* box = lv_obj_get_parent(canvas);
    const bool fills_column = lv_obj_get_style_flex_grow(box, LV_PART_MAIN) > 0;
    if (!fills_column) {
        // DECLARATIVE_OK: measured layout; a fixed-height path grows to what its stack needs
        const int32_t token = theme_manager_get_spacing("ams_portrait_path_h");
        // Under a view scale the path is exactly as tall as it needs: the unit takes the rest.
        const int32_t want = s_view_scale.unit > 0 ? need - reach : std::max(token, need - reach);
        if (lv_obj_get_height(box) != want) {
            lv_obj_set_height(box, want);
            lv_obj_update_layout(lv_obj_get_parent(box));
            const int32_t h = lv_obj_get_content_height(box) + reach;
            if (lv_obj_get_style_height(canvas, LV_PART_MAIN) != h && reach > 0)
                lv_obj_set_height(canvas, h);
            lv_obj_update_layout(lv_obj_get_parent(box));
        }
    }
    lv_area_t cc, bc;
    lv_obj_get_coords(canvas, &cc);
    lv_obj_get_coords(box, &bc);
    const int32_t bottom = cc.y1 + std::max(lv_area_get_height(&cc), need) - 1;
    int32_t limit = on_screen_bottom(canvas);
    if (fills_column)
        limit = std::min(limit, bc.y2 + tucked_container_shortfall(box));
    const int32_t overflow = bottom - limit;
    // Under a view scale the unit is sized from the path once the path is set up for this
    // unit's slots: a path still laid out for the slots before them would size it wrongly.
    if (s_view_scale.unit > 0) {
        // The drawing must also stay below its column's top: a unit with no labels over it
        // (every lane empty) otherwise grows until the drawing runs off the top.
        lv_area_t drawn, art_coords;
        lv_obj_t* column = view_column(canvas);
        int32_t over_top = INT32_MIN;
        bool moved = false;
        if (column && s_tray.art_obj && helix::ui::unit_art_drawn_area(s_tray.art_obj, drawn)) {
            lv_area_t col;
            lv_obj_get_coords(column, &col);
            lv_obj_get_coords(s_tray.art_obj, &art_coords);
            over_top = col.y1 - (art_coords.y1 + drawn.y1);
            // A drawing taller over its spools than the row reserves (a deep lid) moves the row
            // down by what it lacks rather than shrinking, where the path below has the room:
            // the next pass places it there.
            if (lv_obj_t* grid = s_tray.slot_grid) {
                const int32_t pad = lv_obj_get_style_pad_top(grid, LV_PART_MAIN);
                const int32_t room = limit - (cc.y1 + need - 1);
                const int32_t want = std::max<int32_t>(0, pad + std::min(over_top, room));
                if (want != pad && (over_top > 0 || pad > 0)) {
                    // DECLARATIVE_OK: measured layout; the row clears its drawing's top
                    lv_obj_set_style_pad_top(grid, want, LV_PART_MAIN);
                    lv_obj_update_layout(column);
                    lv_obj_get_coords(canvas, &cc);
                    over_top -= want - pad;
                    moved = true;
                }
            }
        }
        int32_t over = std::max(cc.y1 + need - 1 - limit, over_top);
        // A row that moved lays out again even where the unit's size holds.
        const bool refit = ui_filament_path_canvas_get_slot_grid(canvas) == s_tray.slot_grid &&
                           s_sizer.fit_scaled((int32_t)s_tray.spool_size, s_tray.art_drawn_h, over,
                                              layout, !fills_column);
        return refit || moved;
    }
    return s_sizer.fit_unscaled(s_tray.spool_size, s_tray.art_drawn_h, overflow, layout);
}
} // namespace

/// Marks each lane of the unit view's art as its slot shows it: the slot's glow round the
/// spool's outline, a bay that is not there dimmed, and an empty lane's "+" and error dot on
/// its number badge.
void refresh_unit_view_marks() {
    lv_obj_t* art = s_tray.art_obj;
    if (!s_tray.art || !art)
        return;
    std::vector<helix::ui::UnitArtLaneMark> marks(static_cast<size_t>(s_tray.lane_count));
    for (int i = 0; i < s_tray.lane_count; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        if (!slot)
            continue;
        lv_obj_t* spool = lv_obj_find_by_name(slot, "lane_spool");
        helix::ui::UnitArtLaneMark& m = marks[static_cast<size_t>(i)];
        m.dim = lv_obj_has_state(slot, LV_STATE_DISABLED);
        m.glow = spool && helix::ui::ams_lane_spool_glow(spool, m.color);
        // A bay with no spool draws none (a "+" stands in it); a remembered one is a ghost.
        m.ghost = spool && helix::ui::ams_lane_spool_ghosted(spool);
        m.absent = spool && helix::ui::ams_lane_spool_empty(spool);
        m.prep_fault = lane_sensor_fault(slot) == helix::LaneSensor::PREP;
        // A lane a finger is down on is outlined whole: a bright ring round its spool (or its
        // empty bay) and one on its number.
        const bool pressed = i == s_tray.pressed_lane;
        m.outline = pressed;
        if (lv_obj_t* badge = ui_ams_slot_get_status_badge(slot)) {
            // DECLARATIVE_OK: per-lane press state with no subject behind it
            lv_obj_set_style_outline_width(badge, pressed ? 2 : 0, LV_PART_MAIN);
            lv_obj_set_style_outline_color(badge, theme_manager_get_color("text"), LV_PART_MAIN);
            lv_obj_set_style_outline_pad(badge, 1, LV_PART_MAIN);
        }
        helix::SlotError::Severity severity = helix::SlotError::Severity::INFO;
        const bool error = spool && helix::ui::ams_lane_spool_error_dot(spool, severity);
        ui_ams_slot_set_badge_marks(
            slot, s_tray.badge_plus && spool && helix::ui::ams_lane_spool_empty(spool), error,
            severity, m.absent);
    }
    helix::ui::unit_art_set_lane_marks(art, marks);
}

/// The width @p label's text takes, not the whole width the label was given.
int32_t shown_text_width(lv_obj_t* label) {
    return helix::ui::text_width(lv_label_get_text(label),
                                 lv_obj_get_style_text_font(label, LV_PART_MAIN),
                                 lv_obj_get_style_text_letter_space(label, LV_PART_MAIN));
}

namespace {
/// Whether @p a and @p b share a pixel.
bool areas_touch(const lv_area_t& a, const lv_area_t& b) {
    return a.x1 <= b.x2 && b.x1 <= a.x2 && a.y1 <= b.y2 && b.y1 <= a.y2;
}
} // namespace

bool shown_area(lv_obj_t* obj, lv_area_t& out) {
    bool any = false;
    // Up to the view's column: past it the panel may still be sliding into the screen.
    lv_obj_t* column = view_column(obj);
    for (lv_obj_t* a = obj; a; a = a == column ? nullptr : lv_obj_get_parent(a)) {
        if (a != obj && lv_obj_is_overflow_visible(a))
            continue;
        lv_area_t own;
        lv_obj_get_coords(a, &own);
        if (any)
            out = {std::max(out.x1, own.x1), std::max(out.y1, own.y1), std::min(out.x2, own.x2),
                   std::min(out.y2, own.y2)};
        else
            out = own;
        any = true;
        if (out.x1 > out.x2 || out.y1 > out.y2)
            return false;
    }
    return any;
}

int32_t reserved_labels_top(LabelRowMemory& memory, int unit, int lanes, int32_t label_bottom,
                            int rows_shown, int32_t row_h) {
    if (lanes <= 0)
        return INT32_MAX;
    lv_display_t* display = lv_display_get_default();
    const int32_t screen_w = display ? lv_display_get_horizontal_resolution(display) : 0;
    const int32_t screen_h = display ? lv_display_get_vertical_resolution(display) : 0;
    if (memory.unit != unit || memory.lanes != lanes || memory.screen_w != screen_w ||
        memory.screen_h != screen_h)
        memory = {unit, lanes, screen_w, screen_h, 0, 0};
    memory.rows = std::max(
        {memory.rows, rows_shown, std::min(lanes > 1 ? 2 : 1, over_lane_label_max_rows())});
    memory.row_h = std::max(memory.row_h, row_h);
    return label_bottom - memory.rows * memory.row_h -
           (memory.rows - 1) * theme_manager_get_spacing("space_xxs") + 1;
}

/// Lays the labels over the unit out from s_tray: which lanes show one (an empty lane's "+"
/// badge says it), each over its own spool, centered where the room allows, in the fewest rows
/// (cycling label by label) that give every label its text or at least a few readable
/// characters, each clear of the ticks rising past it; the lanes' climate readings over their
/// labels; and each label's tick straight down to its spool. Returns the highest top any of
/// them reaches, INT32_MAX with none.
int32_t place_unit_labels_pass(bool& dropped_any) {
    dropped_any = false;
    lv_obj_t* layer = s_tray.labels_layer;
    lv_obj_t* container = s_tray.container;
    if (!layer || !container)
        return INT32_MAX;
    const int n = s_tray.lane_count;
    lv_area_t c;
    lv_obj_get_coords(container, &c);
    const lv_point_t origin{c.x1, c.y1};
    const int32_t label_bottom = s_tray.label_bottom;
    float shown_x[kAmsDetailMaxSlots];
    int32_t need[kAmsDetailMaxSlots], text_w[kAmsDetailMaxSlots], base_w[kAmsDetailMaxSlots];
    int lane_of[kAmsDetailMaxSlots];
    int shown = 0;
    bool one_word = true;
    lv_obj_t* slots[kAmsDetailMaxSlots] = {};
    for (int i = 0; i < n && i < kAmsDetailMaxSlots; ++i)
        slots[i] = s_tray.slot[i];
    give_short_labels(slots, std::min(n, kAmsDetailMaxSlots));
    const lv_font_t* font = leader_label_font(container);
    for (int i = 0; i < n; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        lv_obj_t* label = slot ? ui_ams_slot_get_material_label(slot) : nullptr;
        s_tray.label_shown[i] = false;
        if (!label || lv_obj_get_parent(label) != layer)
            continue;
        // DECLARATIVE_OK: computed font; the labels over a unit grow with its drawing
        lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
        const bool show = lane_shows_label(slot);
        s_tray.label_shown[i] = show;
        // DECLARATIVE_OK: measured layout; an empty lane's badge stands in for its label
        lv_obj_set_hidden(label, !show);
        if (!show)
            continue;
        shown_x[shown] = s_tray.label_x[i];
        s_tray.label_whole_w[i] = label_whole(slot, false);
        text_w[shown] = s_tray.label_whole_w[i] + label_tag_room(slot);
        base_w[shown] = label_whole(slot, true) + label_tag_room(slot);
        one_word = one_word && label_base_one_word(slot);
        lane_of[shown++] = i;
    }
    const int32_t label_gap = theme_manager_get_spacing("space_xs");
    // Labels keep inside the unit's row.
    const float row_w = (float)lv_obj_get_width(container);
    const OverLaneLabelForm form =
        over_lane_label_form(shown_x, text_w, base_w, one_word, shown, label_gap, 0.0f, row_w);
    const bool short_form = form.short_form;
    for (int i = 0; i < n; ++i) {
        if (s_tray.slot[i])
            ui_ams_slot_set_label_short(s_tray.slot[i], short_form);
    }
    for (int k = 0; k < shown; ++k) {
        lv_obj_t* slot = s_tray.slot[lane_of[k]];
        if (short_form)
            text_w[k] = base_w[k];
        need[k] = label_need(slot, short_form) + label_tag_room(slot);
    }
    const int rows =
        helix::ui::ams_over_lane_label_rows(shown_x, text_w, need, shown, label_gap, 0.0f, row_w,
                                            over_lane_label_max_rows(), form.pack);
    int row_of[kAmsDetailMaxSlots];
    helix::ui::AmsLabelSpan span[kAmsDetailMaxSlots];
    for (int k = 0; k < shown; ++k)
        row_of[k] = helix::ui::ams_alternate_row(k, rows).row;
    // Each label takes the room its whole text asks, as far as its neighbours allow.
    helix::ui::ams_over_lane_label_spans(shown_x, row_of, text_w, shown, label_gap, 0.0f, row_w,
                                         span, form.pack);
    // On a drawn tray a lane's climate reading stands over its label, so a row of labels steps
    // up past the tallest reading too; on a unit's drawing it stands beside the label.
    int32_t reading_h = 0;
    // A label's own height, shown or not: its font's line.
    int32_t label_row_h = 0;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* label = s_tray.slot[i] ? ui_ams_slot_get_material_label(s_tray.slot[i]) : nullptr;
        if (label && lv_obj_get_parent(label) == layer) {
            const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
            label_row_h = std::max(label_row_h, font ? lv_font_get_line_height(font) : 0);
        }
    }
    for (int k = 0; k < shown && rows > 1 && !s_tray.art; ++k) {
        lv_obj_t* reading = ui_ams_slot_get_lane_humidity(s_tray.slot[lane_of[k]]);
        if (reading && !lv_obj_is_hidden(reading)) {
            lv_obj_update_layout(reading);
            reading_h = std::max(reading_h, lv_obj_get_height(reading) + 1);
        }
    }
    for (int k = 0; k < shown; ++k) {
        lv_obj_t* label = ui_ams_slot_get_material_label(s_tray.slot[lane_of[k]]);
        // Held to its rows, a label without room for a few characters is left out rather than
        // shown as a sliver; its lane's number and the picker still name it.
        const bool dropped =
            rows >= over_lane_label_max_rows() && span[k].left + span[k].right < need[k];
        // DECLARATIVE_OK: measured layout; a label shows only where it reads
        lv_obj_set_hidden(label, dropped);
        if (dropped) {
            dropped_any = true;
            // A multi-tool lane's badge stands alone where its label would, so the lane still
            // says what feeds from it; the label is laid out as if shown to give it the place.
            if (!ui_ams_slot_shows_multi_tool_badge(s_tray.slot[lane_of[k]]))
                continue;
        }
        // A centered label takes all the room either side allows evenly, so a longer name
        // that fits needs no new layout; a slid one keeps to its span.
        const bool centered = span[k].left == span[k].right;
        const int32_t even = 2 * std::min(span[k].room_left, span[k].room_right);
        // DECLARATIVE_OK: measured layout; the label's width and place follow its drawn spool
        lv_obj_set_width(
            label, std::max<int32_t>(1, centered ? std::max(even, span[k].left + span[k].right)
                                                 : span[k].left + span[k].right));
        clear_translate(label);
        lv_obj_update_layout(label);
        lv_area_t la;
        lv_obj_get_coords(label, &la);
        const int32_t row_step =
            lv_area_get_height(&la) + reading_h + theme_manager_get_spacing("space_xxs");
        // Its middle over the spool, or slid toward the side with room.
        const float middle = shown_x[k] + (float)(span[k].right - span[k].left) / 2.0f;
        int32_t dx = origin.x + (int32_t)std::lround(middle) - (la.x1 + la.x2) / 2;
        // Rounded to whole pixels it still stands over its own tick.
        const float tick = (float)origin.x + shown_x[k];
        if ((float)(la.x1 + dx) > tick)
            dx -= (int32_t)std::ceil((float)(la.x1 + dx) - tick);
        else if ((float)(la.x2 + dx) < tick)
            dx += (int32_t)std::ceil(tick - (float)(la.x2 + dx));
        lv_obj_set_style_translate_x(label, dx, LV_PART_MAIN);
        // The nearest row stands space_md over the unit, each other a row above.
        lv_obj_set_style_translate_y(label, label_bottom - row_of[k] * row_step - la.y2,
                                     LV_PART_MAIN);
    }
    int32_t highest = INT32_MAX;
    lv_obj_update_layout(layer);
    // The bottom of the label row nearest the unit.
    int32_t nearest_row = INT32_MIN;
    for (int j = 0; j < n; ++j) {
        lv_obj_t* other = s_tray.slot[j];
        lv_obj_t* other_label = other ? ui_ams_slot_get_material_label(other) : nullptr;
        if (other_label && !lv_obj_is_hidden(other_label) &&
            lv_obj_get_parent(other_label) == layer) {
            lv_area_t oa;
            lv_obj_get_coords(other_label, &oa);
            nearest_row = std::max(nearest_row, oa.y2);
        }
    }
    for (int i = 0; i < n; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        lv_obj_t* label = slot ? ui_ams_slot_get_material_label(slot) : nullptr;
        if (!label || lv_obj_get_parent(label) != layer)
            continue;
        if (lv_obj_is_hidden(label)) {
            // On a unit's drawing a lane's reading stands only beside its label: a lane that
            // shows none (an empty one) shows no reading either, which would otherwise stand
            // over the drawing's spool.
            lv_obj_t* row = ui_ams_slot_get_lane_humidity(slot);
            if (s_tray.art && row && !lv_obj_is_hidden(row)) {
                // DECLARATIVE_OK: measured layout; the reading shows only beside a label
                lv_obj_set_style_opa(row, LV_OPA_TRANSP, LV_PART_MAIN);
            }
            continue;
        }
        lv_area_t la;
        lv_obj_get_coords(label, &la);
        highest = std::min<int32_t>(highest, la.y1);
        // On a unit's drawing a lane's own climate reading stands beside its label on the
        // label's row, left of the text (its tool tag takes the right), so the readings add no
        // rows over the unit; where it would touch another label or reading it is left out.
        lv_obj_t* row = ui_ams_slot_get_lane_humidity(slot);
        if (!row || lv_obj_is_hidden(row))
            continue;
        // DECLARATIVE_OK: measured layout; the reading shows only where it has room
        lv_obj_set_style_opa(row, LV_OPA_COVER, LV_PART_MAIN);
        clear_translate(row);
        lv_obj_update_layout(row);
        lv_area_t ra;
        lv_obj_get_coords(row, &ra);
        if (!s_tray.art) {
            // A drawn tray's per-lane lids carry their readings over the labels, two lines tall.
            lv_obj_set_style_translate_x(row, (la.x1 + la.x2 - ra.x1 - ra.x2) / 2, LV_PART_MAIN);
            lv_obj_set_style_translate_y(row, la.y1 - 1 - ra.y2, LV_PART_MAIN);
            highest = std::min<int32_t>(highest, la.y1 - 1 - (ra.y2 - ra.y1));
            continue;
        }
        const int32_t text_w = shown_text_width(label);
        const int32_t text_left = std::max(la.x1, (la.x1 + la.x2) / 2 - text_w / 2);
        // A clear gap, so the reading never reads as part of the name.
        const int32_t gap = theme_manager_get_spacing("space_sm");
        lv_obj_set_style_translate_x(row, text_left - gap - ra.x2, LV_PART_MAIN);
        lv_obj_set_style_translate_y(row, (la.y1 + la.y2) / 2 - (ra.y1 + ra.y2) / 2, LV_PART_MAIN);
        lv_obj_update_layout(row);
        lv_obj_get_coords(row, &ra);
        bool touches = false;
        for (int j = 0; j < n && !touches; ++j) {
            lv_obj_t* other = s_tray.slot[j];
            lv_obj_t* other_label = other ? ui_ams_slot_get_material_label(other) : nullptr;
            if (!other_label || lv_obj_is_hidden(other_label))
                continue;
            lv_area_t oa;
            lv_obj_get_coords(other_label, &oa);
            if (j != i) {
                // Its text, not the whole width the label was given.
                const int32_t ow = shown_text_width(other_label);
                const int32_t ocx = (oa.x1 + oa.x2) / 2;
                oa.x1 = std::max(oa.x1, ocx - ow / 2);
                oa.x2 = std::min(oa.x2, ocx + ow / 2);
                touches = areas_touch(oa, ra);
            }
            lv_obj_t* other_row = j < i && other ? ui_ams_slot_get_lane_humidity(other) : nullptr;
            if (!touches && other_row && !lv_obj_is_hidden(other_row) &&
                lv_obj_get_style_opa(other_row, LV_PART_MAIN) > 0) {
                lv_obj_get_coords(other_row, &oa);
                touches = areas_touch(oa, ra);
            }
        }
        // Only beside a label in the row nearest the unit: an upper row stands past the slots'
        // own box, which clips its readings.
        const bool upper = la.y2 < nearest_row - 2;
        if (touches || upper || ra.x1 < origin.x) {
            // DECLARATIVE_OK: as above
            lv_obj_set_style_opa(row, LV_OPA_TRANSP, LV_PART_MAIN);
        }
    }
    // Each label's tick drops straight from just under it to the top of its spool, which
    // stands directly below: a lower row's labels keep clear of the ticks rising past them.
    s_tray.leader_count = 0;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        if (!slot)
            continue;
        ui_ams_slot_hide_leader(slot);
        lv_obj_t* label = ui_ams_slot_get_material_label(slot);
        if (!label || lv_obj_get_parent(label) != layer)
            continue;
        const bool alone = lv_obj_is_hidden(label) && s_tray.label_shown[i] &&
                           ui_ams_slot_shows_multi_tool_badge(slot);
        if (lv_obj_is_hidden(label) && !alone)
            continue;
        lv_area_t la;
        lv_obj_get_coords(label, &la);
        const float x = s_tray.label_x[i];
        const float y = (float)(la.y2 + 2 - origin.y);
        tray::PointF* leader = s_tray.leader[s_tray.leader_count++];
        leader[0] = {x, y};
        leader[1] = {x, y};
        leader[2] = {x, std::max(y, s_tray.tick_end_y[i])};
    }
    lv_obj_invalidate(layer);
    return std::min(highest,
                    reserved_labels_top(s_tray.label_rows, s_tray.unit_index, s_tray.lane_count,
                                        label_bottom, rows, label_row_h + reading_h));
}

/// place_unit_labels_pass() with each multi-tool lane's badge reading "T2 +2"; when a label
/// is then left out for want of room, again with them reading "T2 +", which stands narrower.
/// One-tool lanes' badges never change.
int32_t place_unit_labels() {
    bool dropped = false;
    bool multi = false;
    for (int i = 0; i < s_tray.lane_count; ++i)
        multi = (s_tray.slot[i] && ui_ams_slot_set_tool_compact(s_tray.slot[i], false)) || multi;
    int32_t top = place_unit_labels_pass(dropped);
    if (multi && dropped) {
        for (int i = 0; i < s_tray.lane_count; ++i) {
            if (s_tray.slot[i])
                ui_ams_slot_set_tool_compact(s_tray.slot[i], true);
        }
        top = place_unit_labels_pass(dropped);
    }
    return top;
}

/// Over the art each lane's tool badge stands just right of its label, off the drawing.
void place_tool_badges() {
    const int32_t tool_inset = theme_manager_get_spacing("ams_slot_tool_badge_inset");
    lv_obj_t* layer = s_tray.labels_layer;
    for (int i = 0; i < s_tray.lane_count; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        lv_obj_t* tool = slot ? ui_ams_slot_get_tool_badge(slot) : nullptr;
        if (!tool)
            continue;
        lv_obj_t* label = ui_ams_slot_get_material_label(slot);
        const bool beside = layer && label && !lv_obj_is_hidden(label) &&
                            lv_obj_get_parent(label) == layer && !lv_obj_is_hidden(tool);
        if (!beside && layer && label && lv_obj_is_hidden(label) && s_tray.label_shown[i] &&
            lv_obj_get_parent(label) == layer && !lv_obj_is_hidden(tool) &&
            ui_ams_slot_shows_multi_tool_badge(slot)) {
            // Its label left out for want of room: the badge stands over the lane's tick in
            // the label's place.
            ui_ams_slot_move_tool_badge_to_layer(slot, layer);
            clear_translate(tool);
            lv_obj_update_layout(tool);
            lv_area_t la, layer_area;
            lv_obj_get_coords(label, &la);
            lv_obj_get_coords(layer, &layer_area);
            const int32_t x = (la.x1 + la.x2) / 2 - lv_obj_get_width(tool) / 2;
            const int32_t y = la.y2 - lv_obj_get_height(tool);
            // DECLARATIVE_OK: measured layout; the badge takes its dropped label's place
            lv_obj_set_pos(tool, x - layer_area.x1, y - layer_area.y1);
            continue;
        }
        if (!beside) {
            // In its default spot, the corner of the slot it belongs to; a tag already on the
            // labels layer takes that corner there.
            // DECLARATIVE_OK: measured layout; the badge's place depends on the drawn unit
            lv_obj_set_style_translate_x(tool, tool_inset, LV_PART_MAIN);
            lv_obj_set_style_translate_y(tool, tool_inset, LV_PART_MAIN);
            if (layer && lv_obj_get_parent(tool) == layer) {
                lv_area_t sa, layer_area;
                lv_obj_get_coords(slot, &sa);
                lv_obj_get_coords(layer, &layer_area);
                // DECLARATIVE_OK: as above
                lv_obj_set_pos(tool, sa.x1 - layer_area.x1, sa.y1 - layer_area.y1);
            }
            continue;
        }
        // Beside its lane's label, on the labels layer with it, which leaves it the room
        // (label_tag_room()): on a drawing or a drawn tray alike.
        ui_ams_slot_move_tool_badge_to_layer(slot, layer);
        clear_translate(tool);
        lv_obj_update_layout(tool);
        lv_area_t la, layer_area;
        lv_obj_get_coords(label, &la);
        lv_obj_get_coords(layer, &layer_area);
        const int32_t text_right = (la.x1 + la.x2) / 2 + shown_text_width(label) / 2;
        const int32_t x = std::min(text_right, la.x2) + 3;
        const int32_t y = (la.y1 + la.y2) / 2 - lv_obj_get_height(tool) / 2;
        // DECLARATIVE_OK: measured layout; the tag follows its label
        lv_obj_set_pos(tool, x - layer_area.x1, y - layer_area.y1);
    }
}

/// A lane filled or emptied, or its name changed width, while the unit is shown: its label comes,
/// goes or takes new room, and the labels and ticks are laid out again. Where the labels then rise
/// past the unit row's top, the whole tray is laid out again (ams_detail_update_tray), which makes
/// the room; otherwise only the labels move.
void relabel_if_lanes_changed() {
    if (!s_tray.valid || !s_tray.labels_layer || !s_tray.container)
        return;
    const int n = s_tray.lane_count;
    bool changed = false;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* slot = s_tray.slot[i];
        lv_obj_t* label = slot ? ui_ams_slot_get_material_label(slot) : nullptr;
        if (label && lv_obj_get_parent(label) == s_tray.labels_layer) {
            const bool show = lane_shows_label(slot);
            changed |= show != s_tray.label_shown[i] ||
                       (show && label_whole(slot, false) != s_tray.label_whole_w[i]);
        }
    }
    if (!changed)
        return;
    const int32_t highest = place_unit_labels();
    update_env_pill();
    lv_area_t c;
    lv_obj_get_coords(s_tray.container, &c);
    bool relayout = highest != INT32_MAX && highest < c.y1;
    if (relayout && s_tray.slot_grid && s_tray.slot_tray) {
        AmsDetailWidgets w;
        w.slot_grid = s_tray.slot_grid;
        w.slot_tray = s_tray.slot_tray;
        w.labels_layer = s_tray.labels_layer;
        w.badge_layer = s_tray.badge_layer;
        w.env_indicator = s_tray.env_indicator;
        helix::ui::WidgetRef slots[kAmsDetailMaxSlots];
        for (int i = 0; i < n; ++i)
            slots[i].reset(s_tray.slot[i]);
        ams_detail_update_tray(w, slots, n, s_tray.unit_index);
        return;
    }
    place_tool_badges();
    lv_obj_invalidate(s_tray.container);
}

bool s_relabel_queued = false;

/// A lane's spool changed what it shows: its label comes or goes; on the art, its color and fill
/// reach the drawing and its glow the marks. The labels are laid out on the next UI update,
/// once the lane's label text, which the same backend update sets after its spool, is in.
static void queue_relabel() {
    if (!s_relabel_queued) {
        s_relabel_queued = true;
        helix::ui::queue_update("AmsDetail::relabel", [] {
            s_relabel_queued = false;
            relabel_if_lanes_changed();
        });
    }
}

void unit_view_lane_changed(void* /*user*/) {
    queue_relabel();
    if (!s_tray.art || !s_tray.art_obj)
        return;
    refresh_unit_view_art();
    refresh_unit_view_marks();
}

void refresh_unit_view_art() {
    lv_obj_t* art = s_tray.art_obj;
    if (!s_tray.art || !art)
        return;
    const auto info = helix::AmsState::instance().system_info();
    if (!info)
        return;
    const int u = view_unit(*info, s_tray.unit_index);
    if (u < 0 || u >= static_cast<int>(info->units.size()))
        return;
    helix::ui::unit_art_set_unit(art, *info, u, helix::ui::unit_reports_climate(s_tray.unit_index));
}

} // namespace helix::ui::ams_detail_layout

using namespace helix::ui::ams_detail_layout;

namespace {
/// The environment pill keeps clear of the bypass spool @p canvas's path keeps room for: noted,
/// and the pill placed again.
void keep_env_pill_clear_of_bypass(lv_obj_t* canvas) {
    s_tray.path_canvas = canvas;
    update_env_pill();
}
} // namespace

void helix::ui::ams_detail_keep_env_pill_clear(lv_obj_t* canvas) {
    keep_env_pill_clear_of_bypass(canvas);
}

namespace {
/// The unit view's drawn unit, as the bypass spool must clear it: the drawing's own outline
/// where it is flattened, else the box it is drawn in. Absolute coordinates.
class UnitOutline {
  public:
    explicit UnitOutline(lv_obj_t* art) {
        lv_area_t drawn;
        lv_obj_get_coords(art, &art_);
        if (!helix::ui::unit_art_drawn_area(art, drawn))
            drawn = {0, 0, -1, -1};
        box_ = {art_.x1 + drawn.x1, art_.y1 + drawn.y1, art_.x1 + drawn.x2, art_.y1 + drawn.y2};
        outline_ = helix::ui::unit_art_row_right_edges(art, edge_);
    }

    /// The rightmost x the unit covers in rows @p top to @p bottom; INT32_MIN where none.
    int32_t right_in(int32_t top, int32_t bottom) const {
        if (!outline_)
            return top <= box_.y2 && bottom >= box_.y1 ? box_.x2 : INT32_MIN;
        int32_t right = INT32_MIN;
        const int32_t from = std::max(top, art_.y1);
        const int32_t to = std::min<int32_t>(bottom, art_.y1 + (int32_t)edge_.size() - 1);
        for (int32_t y = from; y <= to; ++y) {
            const int32_t x = edge_[static_cast<size_t>(y - art_.y1)];
            if (x >= 0)
                right = std::max(right, art_.x1 + x);
        }
        return right;
    }

    /// The lowest row the unit covers at or right of @p x; INT32_MIN where none.
    int32_t bottom_right_of(int32_t x) const {
        if (!outline_)
            return box_.x2 >= x ? box_.y2 : INT32_MIN;
        for (int32_t i = (int32_t)edge_.size() - 1; i >= 0; --i) {
            const int32_t e = edge_[static_cast<size_t>(i)];
            if (e >= 0 && art_.x1 + e >= x)
                return art_.y1 + i;
        }
        return INT32_MIN;
    }

  private:
    lv_area_t art_{};
    lv_area_t box_{};
    std::vector<int32_t> edge_;
    bool outline_ = false;
};

/// The top of the view the bypass spool's card and its material label may rise to, leaving the
/// environment pill, which rises clear of the card, room above it.
int32_t bypass_room_top(lv_obj_t* canvas) {
    lv_area_t c;
    lv_obj_get_coords(canvas, &c);
    int32_t top = c.y1;
    if (lv_obj_t* column = view_column(canvas)) {
        lv_area_t v;
        lv_obj_get_coords(column, &v);
        top = v.y1;
    }
    if (lv_obj_t* pill = s_tray.env_indicator; pill && !lv_obj_is_hidden(pill))
        top += lv_obj_get_height(pill) + theme_manager_get_spacing("space_xs");
    return top;
}

/// Where the bypass spool stands on @p canvas's merge line at @p merge_y, starting from its
/// default centre @p home_x: beside the unit view's drawn unit, as large as the unit's spools
/// where it can be, else wherever its card is larger, beside the unit or below it right of
/// the hub.
helix::ui::BypassSpoolSpot bypass_spot_for_unit(lv_obj_t* canvas,
                                                const helix::ui::BypassSpoolWidgets& w,
                                                int32_t home_x, int32_t merge_y) {
    const int32_t token = helix::ui::ams_slot_spool_size();
    lv_obj_t* art = s_tray.art_obj;
    lv_area_t drawn;
    if (!s_tray.art || !art || s_tray.spool_size <= 0 || view_column(art) != view_column(canvas) ||
        !helix::ui::unit_art_drawn_area(art, drawn))
        return {token, helix::ui::bypass_spool_box_size(token), home_x};
    const UnitOutline unit(art);
    const int32_t lane = (int32_t)s_tray.spool_size;
    const int32_t gap = theme_manager_get_spacing("space_sm");
    lv_area_t c, p;
    lv_obj_get_coords(canvas, &c);
    lv_obj_get_coords(lv_obj_get_parent(w.box), &p);
    const int32_t right = std::min(c.x2, p.x2) - gap;

    helix::ui::BypassSpoolRoom beside;
    beside.home_cx = home_x;
    beside.right = right;
    beside.box_bottom = helix::ui::bypass_spool_card_bottom_on(merge_y);
    beside.gap = gap;
    beside.top = bypass_room_top(canvas);
    const helix::ui::BypassSpoolSpot by =
        helix::ui::bypass_spool_spot(lane, token, beside, [&](int32_t top, int32_t bottom) {
            return unit.right_in(top, bottom);
        });
    if (by.clear && by.spool >= lane)
        return by;

    // Below the unit, right of everything the trunk carries down from the hub.
    lv_area_t hub, head;
    int32_t left = INT32_MIN;
    if (helix::ui::filament_path_get_hub_box_unclipped(canvas, &hub))
        left = std::max(left, hub.x2);
    if (ui_filament_path_canvas_get_toolhead_box(canvas, &head))
        left = std::max(left, head.x2);
    if (left == INT32_MIN)
        return by;
    helix::ui::BypassSpoolBelowRoom below;
    below.left = left + gap;
    below.right = right;
    below.bottom = c.y2 - helix::ui::bypass_spool_label_below_room(w);
    below.merge_y = merge_y;
    below.gap = gap;
    // Clear of the card's rounded corner, with a little straight edge to spare.
    below.side_entry_clear =
        theme_manager_get_spacing("border_radius") + theme_manager_get_spacing("space_xs");
    below.floor = c.y2;
    below.labels_w = helix::ui::bypass_spool_labels_width(w);
    below.labels_h = helix::ui::bypass_spool_labels_height(w);
    const helix::ui::BypassSpoolSpot under = helix::ui::bypass_spool_spot_below(
        lane, token, below, [&](int32_t x) { return unit.bottom_right_of(x); });
    return helix::ui::bypass_spool_better(by, under, lane);
}
} // namespace

void helix::ui::ams_detail_place_bypass_spool(lv_obj_t* canvas, BypassSpoolWidgets& w) {
    if (!canvas || !w.valid())
        return;
    int32_t home_x = 0;
    int32_t merge_y = 0;
    // A hidden spool whose room the path keeps is placed all the same: the pill clears it.
    if (!helix::ui::filament_path_get_bypass_home(canvas, &home_x, &merge_y)) {
        // Off the path, the spool leaves the canvas nothing to clear or route to.
        helix::ui::filament_path_set_bypass_spot(canvas, -1, 0, false);
        keep_env_pill_clear_of_bypass(canvas);
        return;
    }
    const BypassSpoolSpot spot = bypass_spot_for_unit(canvas, w, home_x, merge_y);
    bypass_spool_set_size(w, spot.spool);
    const bool home = !spot.side_entry && spot.cx == home_x && spot.spool == ams_slot_spool_size();
    lv_area_t parent_abs;
    lv_obj_get_content_coords(lv_obj_get_parent(w.box), &parent_abs);
    if (spot.side_entry)
        bypass_spool_set_card_position(w, spot.cx - parent_abs.x1, spot.top - parent_abs.y1,
                                       spot.labels_beside);
    else
        bypass_spool_set_position(w, spot.cx - parent_abs.x1, merge_y - parent_abs.y1);
    // Hidden, the spool keeps its room for the pill to clear but gives the path no spot to
    // route to. Standing across the merge line, the tube runs up to its drawn rim on the
    // tube's rows.
    const bool shown = !lv_obj_is_hidden(w.box);
    lv_area_t c;
    lv_obj_get_coords(canvas, &c);
    int32_t rim_x = -1;
    if (shown && spot.side_entry && !home) {
        lv_obj_update_layout(w.box);
        lv_area_t sc;
        lv_obj_get_coords(w.spool_canvas, &sc);
        const int32_t half = (helix::ui::filament_path_tube_width(canvas) + 1) / 2;
        const int32_t rim =
            helix::ui::spool_canvas_silhouette_edge(w.spool_canvas, helix::ui::SilhouetteSide::Left,
                                                    merge_y - half - sc.y1, merge_y + half - sc.y1);
        if (rim >= 0)
            rim_x = sc.x1 + rim - c.x1;
    }
    helix::ui::filament_path_set_bypass_spot(canvas, home || !shown ? -1 : spot.cx - c.x1,
                                             home || !shown ? 0 : spot.spool,
                                             shown && spot.side_entry, rim_x);
    keep_env_pill_clear_of_bypass(canvas);
}

namespace {
/// Shows the lanes' remaining lines where the lanes stand in one row and the lines all fit side by
/// side under their spools, and none otherwise. @p bottom gets where a tube may start below each
/// shown line, INT32_MIN for a lane with none.
void place_remaining_lines(lv_obj_t* slot_grid, int n, int32_t* bottom) {
    lv_obj_t* line[kAmsDetailMaxSlots] = {};
    std::fill_n(bottom, n, INT32_MIN);
    lv_obj_update_layout(slot_grid);
    // A front row of spools stands right below the back row's slots: a line there has no room.
    bool one_row = true;
    for (int i = 1; i < n; ++i)
        one_row = one_row && lv_obj_get_y(lv_obj_get_child(slot_grid, i)) ==
                                 lv_obj_get_y(lv_obj_get_child(slot_grid, 0));
    for (int i = 0; i < n; ++i) {
        lv_obj_t* l = lv_obj_find_by_name(lv_obj_get_child(slot_grid, i), "lane_remaining");
        if (!l || lv_label_get_text(l)[0] == '\0')
            continue;
        line[i] = l;
        // DECLARATIVE_OK: measured layout; a line left out before may fit now.
        lv_obj_set_hidden(l, !one_row);
    }
    lv_obj_update_layout(slot_grid);
    if (!one_row)
        return;
    const int32_t gap = theme_manager_get_spacing("space_xxs");
    bool fit = true;
    int32_t last_x2 = INT32_MIN / 2;
    for (int i = 0; i < n; ++i) {
        if (!line[i])
            continue;
        lv_area_t a;
        lv_obj_get_coords(line[i], &a);
        fit = fit && a.x1 >= last_x2 + gap;
        last_x2 = a.x2;
        bottom[i] = a.y2 + gap; // the tube's end cap reaches above its start
    }
    if (fit)
        return;
    std::fill_n(bottom, n, INT32_MIN);
    for (int i = 0; i < n; ++i) {
        if (line[i]) {
            // DECLARATIVE_OK: measured layout, as above.
            lv_obj_set_hidden(line[i], true);
        }
    }
    lv_obj_update_layout(slot_grid);
}
} // namespace

bool helix::ui::ams_detail_sync_lane_entry(lv_obj_t* canvas, lv_obj_t* slot_grid) {
    if (!canvas)
        return false;
    // The path takes the view's scale.
    ui_filament_path_canvas_set_view_scale(canvas, refresh_view_scale(canvas));
    int32_t offset = INT32_MIN;
    // How far above the lowest spool's flanges each loose lane leaves its own: a back row's.
    int32_t loose_rise[kAmsDetailMaxSlots] = {};
    // Each lane's tube starts below its remaining line, where it shows one.
    int32_t line_bottom[kAmsDetailMaxSlots];
    std::fill(std::begin(line_bottom), std::end(line_bottom), INT32_MIN);
    // A unit's drawing hides them.
    if (slot_grid && !(s_tray.valid && s_tray.art)) {
        place_remaining_lines(
            slot_grid, std::min<int>((int)lv_obj_get_child_count(slot_grid), kAmsDetailMaxSlots),
            line_bottom);
    }
    if (slot_grid && s_tray.valid && s_tray.container == lv_obj_get_parent(slot_grid)) {
        lv_area_t c, g;
        lv_obj_get_coords(s_tray.container, &c);
        lv_obj_get_coords(slot_grid, &g);
        offset = c.y1 + (int32_t)std::lround(s_tray.box.fb) - g.y1;
        for (int32_t bottom : line_bottom)
            offset = std::max(offset, bottom != INT32_MIN ? bottom - g.y1 : bottom);
    } else if (slot_grid && !draws_tray()) {
        // With no housing each lane leaves from under its own spool's flanges, read where the
        // slot grid stands it: a staggered back row's higher than the front's.
        lv_obj_update_layout(slot_grid);
        lv_area_t g;
        lv_obj_get_coords(slot_grid, &g);
        const int n = std::min<int>((int)lv_obj_get_child_count(slot_grid), kAmsDetailMaxSlots);
        int32_t bottom[kAmsDetailMaxSlots];
        std::fill(std::begin(bottom), std::end(bottom), INT32_MIN);
        for (int i = 0; i < n; ++i) {
            float x = 0, y = 0;
            int32_t size = 0;
            lv_obj_t* slot = lv_obj_get_child(slot_grid, i);
            lv_obj_t* holder = ui_ams_slot_get_spool_container(slot);
            // A cleared slot's hidden spool has no place of its own to measure.
            if ((holder && lv_obj_is_hidden(holder)) ||
                !spool_centre(slot, {g.x1, g.y1}, x, y, size))
                continue;
            bottom[i] = (int32_t)std::lround(y + tray::kSpoolFlangeRadius * size);
            if (line_bottom[i] != INT32_MIN)
                bottom[i] = std::max(bottom[i], line_bottom[i] - g.y1);
            offset = std::max(offset, bottom[i]);
        }
        for (int i = 0; i < n; ++i)
            loose_rise[i] = bottom[i] != INT32_MIN ? offset - bottom[i] : 0;
    }
    const bool art = slot_grid && s_tray.valid && s_tray.art && s_tray.art_obj &&
                     s_tray.container == lv_obj_get_parent(slot_grid);
    lv_point_t edge_a{}, edge_b{};
    // The canvas fills its container's height; under a drawn unit it also reaches up into the
    // unit, so it is that much taller, and down past a tucked container's bottom by the height
    // the tuck costs it (tucked_container_shortfall()). Each change
    // is made only when it changes something: a resize repaints the canvas.
    const auto fill_container = [canvas](int32_t reach) {
        // DECLARATIVE_OK: measured layout; the canvas reaches up only under a drawn unit
        if (reach <= 0) {
            if (lv_obj_get_style_flex_grow(canvas, LV_PART_MAIN) != 1)
                lv_obj_set_style_flex_grow(canvas, 1, LV_PART_MAIN);
            return;
        }
        lv_obj_t* box = lv_obj_get_parent(canvas);
        const int32_t h = lv_obj_get_content_height(box) + reach + tucked_container_shortfall(box);
        if (lv_obj_get_style_flex_grow(canvas, LV_PART_MAIN) != 0)
            lv_obj_set_style_flex_grow(canvas, 0, LV_PART_MAIN);
        if (lv_obj_get_style_height(canvas, LV_PART_MAIN) != h)
            lv_obj_set_height(canvas, h);
    };
    if (!art || !helix::ui::unit_art_bottom_edge(s_tray.art_obj, edge_a, edge_b)) {
        ui_filament_path_canvas_set_art_sensors(canvas, false, false, nullptr, 0);
        fill_container(0);
        // DECLARATIVE_OK: measured layout; the canvas reaches up only under a drawn unit
        lv_obj_set_style_margin_top(canvas, 0, LV_PART_MAIN);
        ui_filament_path_canvas_set_lane_entry(canvas, offset);
        for (int i = 0; i < kAmsDetailMaxSlots; ++i) {
            ui_filament_path_canvas_set_lane_entry_rise(canvas, i, loose_rise[i]);
            ui_filament_path_canvas_set_lane_band_drop(canvas, i, 0);
        }
        return false;
    }
    // Under a drawn unit each lane's tube starts on the unit's bottom edge, slanted as drawn,
    // where it crosses the lane's column; its band and number stand on a line parallel to it.
    lv_area_t art_area, g;
    lv_obj_get_coords(s_tray.art_obj, &art_area);
    lv_obj_get_coords(slot_grid, &g);
    edge_a = {edge_a.x + art_area.x1, edge_a.y + art_area.y1};
    edge_b = {edge_b.x + art_area.x1, edge_b.y + art_area.y1};
    const int n = std::min<int>((int)lv_obj_get_child_count(slot_grid), kAmsDetailMaxSlots);
    float start[kAmsDetailMaxSlots] = {};
    float lowest = -INFINITY, highest = INFINITY;
    for (int i = 0; i < n; ++i) {
        lv_obj_t* holder = ui_ams_slot_get_spool_container(lv_obj_get_child(slot_grid, i));
        lv_area_t ha{};
        if (holder)
            lv_obj_get_coords(holder, &ha);
        start[i] = edge_y_at(edge_a, edge_b, (float)(ha.x1 + ha.x2) / 2.0f);
        lowest = std::max(lowest, start[i]);
        highest = std::min(highest, start[i]);
    }
    if (n <= 0)
        return false;
    const int32_t entry = (int32_t)std::lround(lowest);
    ui_filament_path_canvas_set_lane_entry(canvas, entry - g.y1);
    {
        // Each lane's load sensor marks where its tube leaves the drawing, along its foot.
        bool load_fault[kAmsDetailMaxSlots] = {};
        for (int i = 0; i < n; ++i)
            load_fault[i] =
                lane_sensor_fault(lv_obj_get_child(slot_grid, i)) == helix::LaneSensor::LOAD;
        ui_filament_path_canvas_set_art_sensors(
            canvas, true, helix::ui::unit_art_draws_prep(s_tray.art_obj), load_fault, n);
    }
    for (int i = 0; i < kAmsDetailMaxSlots; ++i) {
        ui_filament_path_canvas_set_lane_entry_rise(
            canvas, i, i < n ? entry - (int32_t)std::lround(start[i]) : 0);
        ui_filament_path_canvas_set_lane_band_drop(canvas, i, i < n ? art_lane_band_drop() : 0);
    }
    // The canvas reaches up to the edge's highest crossing, so it draws every lane from there.
    // DECLARATIVE_OK: measured layout; the canvas reaches up only under a drawn unit
    lv_obj_set_style_margin_top(canvas, 0, LV_PART_MAIN);
    lv_obj_update_layout(lv_obj_get_parent(canvas));
    lv_area_t cc;
    lv_obj_get_coords(canvas, &cc);
    const int32_t reach = std::max<int32_t>(0, cc.y1 - (int32_t)std::floor(highest) + 1);
    // DECLARATIVE_OK: as above
    lv_obj_set_style_margin_top(canvas, -reach, LV_PART_MAIN);
    lv_obj_refresh_ext_draw_size(lv_obj_get_parent(canvas));
    fill_container(reach);
    lv_obj_update_layout(lv_obj_get_parent(canvas));
    lv_obj_update_layout(s_tray.container);
    const bool refit = ams_detail_fit_unit_to_path(
        canvas, reach,
        natural_spool_layout(s_tray.unit_index, lv_obj_get_content_width(s_tray.container),
                             s_tray.lane_count, canvas));
    keep_env_pill_clear_of_bypass(canvas);
    return refit;
}

namespace {
/// The room a spool in a row with no box takes beside its own ring: its badge's slack and a gap.
int32_t loose_spool_slack() {
    return helix::ui_px(helix::ui::kAmsLaneSpoolBadgeMarginPx) +
           theme_manager_get_spacing("space_xs");
}

/// Most lanes a row of loose spools stands at their full size, as calculate_ams_slot_layout()
/// lays out up to four evenly.
constexpr int kLooseRowFullLanes = 4;

/// A row of loose spools in two staggered rows, where one row cannot hold them at full size:
/// the view scale's spool, no larger than a row of kLooseRowFullLanes leaves each, nor smaller
/// than the theme's. spool_rows 1 where one row holds them, or where the spools keep the
/// theme's size.
helix::ui::AmsStaggeredSpoolRow loose_staggered_row(int32_t available_width, int slot_count) {
    if (draws_tray() || unit_has_physical_tray())
        return {};
    const helix::ui::PathViewScale& scale = refresh_view_scale(s_layout_view.get());
    if (scale.spool_max <= 0)
        return {};
    const int32_t theme = helix::ui::ams_slot_spool_size();
    helix::ui::AmsLooseSpoolSizes sizes;
    sizes.slack = loose_spool_slack();
    sizes.full = std::max(
        theme, std::min(scale.spool_max, available_width / kLooseRowFullLanes - sizes.slack));
    sizes.least = helix::ui_px(helix::ui::kAmsUsableSpoolPx);
    // A back lane's tube keeps a box's gap from the front spools either side, as the path keeps
    // its tubes from a box: half a gauge, never under 2 px, and a pixel for rounding.
    const int32_t gauge = std::max(scale.tube_gauge, helix::ui::kPathTubeLimits.floor);
    sizes.tube = helix::ui::haloed_tube_width(gauge) + std::max<int32_t>(4, gauge) + 2;
    sizes.head = helix::ui::tool_badge_row_step(helix::ui::tool_badge_look());
    const helix::ui::AmsStaggeredSpoolRow row =
        helix::ui::calculate_ams_staggered_spool_row(available_width, slot_count, sizes);
    spdlog::debug("[AmsDetail] Loose row: {} spools in {} px (full {}, least {}, slack {}, tube "
                  "{}, head {}): {} row(s), spool {}",
                  slot_count, available_width, sizes.full, sizes.least, sizes.slack, sizes.tube,
                  sizes.head, row.layout.spool_rows, row.spool);
    return row;
}
} // namespace

int32_t helix::ui::ams_detail_spool_size(int32_t available_width, int slot_count) {
    if (slot_count <= 0 || available_width <= 0)
        return helix::ui::ams_slot_spool_size();
    if (!draws_tray()) {
        // A spool per tool, with no unit around it, grows to the view scale's spool like every
        // drawn unit's, as far as a row of them fits the width; the flat style keeps its size.
        // A row too long for that staggers into two at the spool those leave.
        const int32_t theme = helix::ui::ams_slot_spool_size();
        if (unit_has_physical_tray())
            return theme;
        const helix::ui::PathViewScale& scale = refresh_view_scale(s_layout_view.get());
        if (scale.spool_max <= 0)
            return theme;
        if (const helix::ui::AmsStaggeredSpoolRow two =
                loose_staggered_row(available_width, slot_count);
            two.layout.spool_rows > 1)
            return two.spool;
        const int32_t fits = available_width / slot_count - loose_spool_slack();
        return std::max(theme, std::min(scale.spool_max, fits));
    }
    const SpoolHeightCap natural =
        natural_spool_layout(s_layout_unit, available_width, slot_count, s_layout_view.get());
    return s_sizer.spool_for(natural);
}

AmsSlotLayout helix::ui::ams_detail_slot_layout(int32_t available_width, int slot_count) {
    const float spool = (float)helix::ui::ams_detail_spool_size(available_width, slot_count);
    if (spool <= 0)
        return calculate_ams_slot_layout(available_width, slot_count);
    // Loose spools keep a compact row with no box to clear: a ring, its badge slack and a gap
    // apart, never closer than a usable lane; more than that fits scroll sideways.
    if (!draws_tray()) {
        if (const helix::ui::AmsStaggeredSpoolRow two =
                loose_staggered_row(available_width, slot_count);
            two.layout.spool_rows > 1)
            return two.layout;
        return calculate_ams_slot_layout(available_width, slot_count,
                                         (int32_t)spool + loose_spool_slack(),
                                         helix::ui_px(helix::ui::kAmsUsableSpoolPx));
    }
    // Spools stand at the real units' pitch, each slot a spool wide, so neighbours
    // overlap. The drawn unit runs from the first lane's end cap to the last's plus
    // the right side face, and is centered in the width.
    const float pitch = tray::spool_pitch(spool);
    const float skew = tray::kDepthSkew * tray::box_depth(spool);
    const float cap = tray::end_cap_width(nullptr, spool);
    AmsSlotLayout layout;
    if (slot_count <= 0 || available_width <= 0)
        return layout;
    layout.slot_width = (int32_t)spool;
    layout.overlap = std::max<int32_t>(0, layout.slot_width - (int32_t)pitch);
    const float drawn = (float)(slot_count - 1) * pitch + 2 * cap + skew;
    const float left = ((float)available_width - drawn) / 2.0f;
    // A spool's front-plane centre sits skew/2 left of its slot's centre.
    layout.centering_offset =
        (int32_t)std::lround(left + cap + skew / 2 - (float)layout.slot_width / 2);
    return layout;
}

void ams_detail_update_labels(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[],
                              int slot_count, const AmsSlotLayout& layout) {
    if (!w.labels_layer || slot_count <= 0)
        return;

    helix::ui::safe_clean_children(w.labels_layer);

    int32_t slot_spacing = layout.slot_width - layout.overlap;
    const int32_t gap = theme_manager_get_spacing("space_xs");
    int32_t label_width = helix::ui::ams_stagger_label_width(
        slot_spacing, helix::widget_size::current_breakpoint(), gap);
    // A drawn unit's labels stand over their own lanes (ams_detail_update_tray() centers
    // each over its spool), keeping to what their row leaves them.
    if (layout.label_rows > 0)
        label_width = layout.label_rows * slot_spacing - gap;

    for (int i = 0; i < slot_count; ++i) {
        if (slot_widgets[i]) {
            // Formula matches slot_grid flex positions, plus centering offset
            int32_t center_x = layout.centering_offset + layout.slot_width / 2 + i * slot_spacing;
            ui_ams_slot_move_label_to_layer(slot_widgets[i], w.labels_layer, center_x, label_width);
        }
    }

    spdlog::debug("[AmsDetail] Moved {} labels to overlay layer", slot_count);
}

void ams_detail_update_badges(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[],
                              int slot_count, const AmsSlotLayout& layout) {
    if (!w.badge_layer)
        return;

    // Clean stale badges from previous unit view (badges are reparented here
    // from slot widgets, so they persist across unit switches if not cleaned)
    helix::ui::safe_clean_children(w.badge_layer);

    int32_t slot_spacing = layout.slot_width - layout.overlap;
    lv_obj_update_layout(w.badge_layer);

    for (int i = 0; i < slot_count; ++i) {
        if (slot_widgets[i]) {
            int32_t slot_center_x =
                layout.centering_offset + layout.slot_width / 2 + i * slot_spacing;
            ui_ams_slot_move_badge_to_layer(slot_widgets[i], w.badge_layer, slot_center_x);
        }
    }

    spdlog::debug("[AmsDetail] Moved {} badges to overlay layer", slot_count);
}
