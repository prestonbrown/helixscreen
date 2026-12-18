// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AmsOverviewPanel's unit cards and tiles and the system path they anchor.

#include "ui_ams_lane_bar.h"
#include "ui_ams_slot_layout.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_panel_ams_overview.h"
#include "ui_row_text.h"
#include "ui_system_path_canvas.h"
#include "ui_system_path_plan.h"
#include "ui_unit_art.h"
#include "ui_utils.h"
#include "ui_widget_ref.h"

#include "ams_backend.h"
#include "ams_dryer.h"
#include "ams_lane_nouns.h"
#include "ams_shared_spool_lanes.h"
#include "ams_state.h"
#include "ams_types.h"
#include "ams_unit_pages.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "hub_buffer_meter.h"
#include "lane_count_label.h"
#include "lvgl.h"
#include "printer_detector.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

using namespace helix;

/// Minimum bar width for mini slot bars (prevents invisible bars)
static constexpr int32_t kMiniBarMinWidthPx = 6;

/// Maximum bar width for mini slot bars
static constexpr int32_t kMiniBarMaxWidthPx = 14;

/// A tile's art stands this tall against its width: the drawings run close to 4:3.
static constexpr int32_t kTileArtHeightPct = 75;

/// A tile in a row too long for the screen is at least this share of the largest the
/// height allows.
static constexpr int32_t kTileMinSharePct = 45;

/// Height of each mini slot bar on a card (decorative, no need for responsive scaling)
static constexpr int32_t kMiniBarHeightPx = 40;

/// A tall bar is never shorter than this, however little art area the tile has.
static constexpr int32_t kTallBarMinHeightPx = 6;

/// A tile's lane bars are at most this many times taller than wide.
static constexpr int32_t kTileBarAspect = 4;

int32_t helix::ui::overview_peek_card_width(int32_t row_width, int32_t gap,
                                            const std::vector<int32_t>& min_widths) {
    if (min_widths.empty())
        return 0;
    const int count = static_cast<int>(min_widths.size());
    int32_t needed = (count - 1) * gap;
    int32_t floor_width = 0;
    for (int32_t w : min_widths) {
        needed += w;
        floor_width = LV_MAX(floor_width, w);
    }
    if (needed <= row_width)
        return 0;

    // k whole cards and gaps, then two fifths of the next: width = (row - k*gap) / (k + 2/5).
    // The most cards that still clear every card's floor.
    for (int k = count - 1; k >= 1; --k) {
        const int32_t width = (row_width - k * gap) * 5 / (5 * k + 2);
        if (width >= floor_width)
            return width;
    }
    return floor_width;
}

helix::ui::OverviewTileFit helix::ui::overview_tile_fit(int count, int32_t row_w, int32_t gap,
                                                        int32_t art_room_h, int32_t min_w) {
    OverviewTileFit fit;
    if (count <= 0 || row_w <= 0)
        return fit;
    // The art stands 3:4, so the height left for it caps the width. A row of many units
    // scrolls rather than shrink its tiles below a little under half that size: a tile is a
    // tap target first.
    const int32_t tallest = LV_MAX(LV_MAX(1, min_w), art_room_h * 100 / kTileArtHeightPct);
    min_w = LV_MAX(LV_MAX(1, min_w), tallest * kTileMinSharePct / 100);
    const int whole_at_min = static_cast<int>(LV_MAX(1, (row_w + gap) / (min_w + gap)));
    fit.across = LV_MIN(count, whole_at_min);
    const int32_t share = (row_w - (fit.across - 1) * gap) / fit.across;
    fit.width = LV_MAX(1, fit.across < count ? share : LV_MIN(share, tallest));
    return fit;
}

// overflow_visible only widens the clip by the extended draw size, and the readout hangs past
// the tile's corner by this much.
static void tile_readout_ext_draw_cb(lv_event_t* e) {
    lv_event_set_ext_draw_size(e, theme_manager_get_spacing("space_lg"));
}

/// Set a label to "N slots" / "N lanes" text, with null-safety
static void set_slot_count_label(lv_obj_t* label, helix::ui::LaneNoun noun, int slot_count) {
    if (!label) {
        return;
    }
    lv_label_set_text(label, helix::ui::lane_count_label(noun, slot_count).c_str());
}

/// The gap between @p bars_container's bars: its own column padding, so the width the bars are
/// sized to is the width the container lays them out in.
static int32_t bars_gap(lv_obj_t* bars_container) {
    return lv_obj_get_style_pad_column(bars_container, LV_PART_MAIN);
}

/// Whether @p unit's bars stand in for a toolchanger's heads: a PARALLEL unit's tile with no
/// drawing. They fill the art's area. Any other unit's bars are a small strip.
static bool tall_bars(bool tile, bool has_art, const AmsUnit& unit) {
    return tile && !has_art && unit.topology == PathTopology::PARALLEL;
}

/// The bar height of a unit's lane bars: the art area's height when @p tall, less the status
/// line under each bar, else the card's fixed height.
static int32_t measured_bar_height(lv_obj_t* bars_container, bool tall) {
    if (!tall)
        return kMiniBarHeightPx;
    lv_obj_update_layout(bars_container);
    // The widget is the bar plus its status line underneath.
    return LV_MAX(kTallBarMinHeightPx, lv_obj_get_content_height(bars_container) -
                                           ams_draw::kStatusLineHeightPx -
                                           ams_draw::kStatusLineGapPx);
}

/// The measured width one mini bar gets for this container and lane count.
/// Both create_mini_bars() and the update-path rebuild check recompute it, so
/// the two can never disagree about when a rebuild is due.
static int32_t measured_bar_width(lv_obj_t* bars_container, int slot_count, bool tall) {
    lv_obj_update_layout(bars_container);
    int32_t container_width = lv_obj_get_content_width(bars_container);
    if (container_width <= 0) {
        container_width = 80; // Fallback if layout not yet calculated
    }
    int32_t gap = bars_gap(bars_container);
    // A tile's bars stand as tall as the art would, so they are as wide as a tall bar looks right.
    const int32_t max_width =
        tall
            ? LV_MAX(kMiniBarMaxWidthPx, measured_bar_height(bars_container, true) / kTileBarAspect)
            : kMiniBarMaxWidthPx;
    return ams_draw::calc_bar_width(container_width, slot_count, gap, kMiniBarMinWidthPx,
                                    max_width);
}

/// One bit per lane of @p unit, set when that lane's spool lives upstream of
/// the unit itself: a head an ACE feeds draws the chain's end, and its spool
/// box is the routed bay's, not a second one on the heads unit.
static uint32_t upstream_lane_mask(const AmsUnit& unit) {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return 0;
    }
    uint32_t mask = 0;
    const int lanes = static_cast<int>(unit.slots.size());
    for (int s = 0; s < lanes && s < 32; ++s) {
        if (helix::upstream_slot(*backend, unit.first_slot_global_index + s).has_value()) {
            mask |= (1u << s);
        }
    }
    return mask;
}

/// The bars a card draws for @p unit: its lanes less the ones @p skip_mask hands upstream.
static int drawn_lane_count(const AmsUnit& unit, uint32_t skip_mask) {
    const int lanes = static_cast<int>(unit.slots.size());
    int drawn = 0;
    for (int s = 0; s < lanes; ++s) {
        if (s >= 32 || !(skip_mask & (1u << s))) {
            ++drawn;
        }
    }
    return drawn;
}

/// How @p unit's card fits in @p bars_container's width, with the environment
/// line @p env_line_w wide (0 for none).
static helix::ui::UnitCardFit card_fit(lv_obj_t* bars_container, const AmsUnit& unit,
                                       int32_t env_line_w) {
    return helix::ui::decide_unit_card_fit(
        lv_obj_get_content_width(bars_container), drawn_lane_count(unit, upstream_lane_mask(unit)),
        kMiniBarMinWidthPx, bars_gap(bars_container), env_line_w);
}

/// @p unit's skip mask with every drawn lane past the first @p bars_shown added,
/// so a unit with more lanes than fit draws the ones that do.
static uint32_t bars_mask(const AmsUnit& unit, int bars_shown) {
    uint32_t mask = upstream_lane_mask(unit);
    const int lanes = static_cast<int>(unit.slots.size());
    int drawn = 0;
    for (int s = 0; s < lanes && s < 32; ++s) {
        if (mask & (1u << s)) {
            continue;
        }
        if (drawn >= bars_shown) {
            mask |= (1u << s);
        }
        ++drawn;
    }
    return mask;
}

/// How many of @p unit's lanes to hand ams_lane_bar_create_range() with @p mask:
/// up to the last lane drawn, since the mask holds no more than 32 lanes.
static int bars_end(const AmsUnit& unit, uint32_t mask) {
    const int lanes = static_cast<int>(unit.slots.size());
    int end = 0;
    for (int s = 0; s < lanes && s < 32; ++s) {
        if (!(mask & (1u << s))) {
            end = s + 1;
        }
    }
    return end;
}

// Unit Card Management

void AmsOverviewPanel::refresh_units() {
    if (!cards_row_) {
        return;
    }
    ++units_refreshes_;

    // Overview shows units from the active backend. Multi-unit support handles
    // backends with multiple physical units (e.g., 2x Box Turtle on one AFC system).
    auto* backend = AmsState::instance().get_backend();
    if (!backend) {
        spdlog::debug("[{}] No backend available", get_name());
        return;
    }

    const auto snapshot = AmsState::instance().system_info();
    const AmsSystemInfo& info = *snapshot;
    int current_slot = lv_subject_get_int(AmsState::instance().get_current_slot_subject());

    int new_unit_count = static_cast<int>(info.units.size());
    int old_unit_count = static_cast<int>(unit_cards_.size());

    // A tile and a card are different components, so a unit that gains or loses its art
    // rebuilds the row just as a change in the unit count does.
    bool art_changed = false;
    for (const auto& uc : unit_cards_) {
        art_changed |= uc.has_art != unit_has_art(info, uc.unit_index);
    }

    if (new_unit_count != old_unit_count || art_changed) {
        // Unit count changed - rebuild all cards
        spdlog::debug("[{}] Unit count changed {} -> {}, rebuilding cards", get_name(),
                      old_unit_count, new_unit_count);
        create_unit_cards(info, *backend);
    } else {
        // Same number of units - update existing cards in place. unit_cards_ is in
        // DISPLAY order (see create_unit_cards), so each card names its own unit.
        for (auto& uc : unit_cards_) {
            if (uc.unit_index >= 0 && uc.unit_index < new_unit_count)
                update_unit_card(uc, info.units[uc.unit_index], *backend);
        }
    }

    // Art flattens at its widget's size, so the row is sized first, then given
    // back the height the path's tubes need, and only then drawn.
    layout_unit_row();
    refresh_system_path(info, current_slot);
    fit_path_room();
    for (auto& uc : unit_cards_) {
        if (uc.unit_index >= 0 && uc.unit_index < new_unit_count)
            apply_card_art(uc, info.units[uc.unit_index], info);
    }
}

bool AmsOverviewPanel::unit_has_art(const AmsSystemInfo& info, int unit_index) {
    return helix::ui::unit_art_available(info, unit_index,
                                         helix::ui::unit_reports_climate(unit_index));
}

void AmsOverviewPanel::apply_card_art(UnitCard& card, const AmsUnit& unit,
                                      const AmsSystemInfo& info) {
    if (card.has_art) {
        helix::ui::unit_art_set_unit(card.art, info, card.unit_index,
                                     helix::ui::unit_reports_climate(card.unit_index));
    } else if (card.logo_image) {
        ams_draw::apply_logo(card.logo_image, unit, info);
    }
}

// DECLARATIVE_OK: every width and height here comes from the measured row; the tokens that
// bound them are the styles this reads back.
void AmsOverviewPanel::layout_unit_row() {
    if (!cards_row_ || unit_cards_.empty())
        return;
    lv_obj_update_layout(cards_row_);
    const int32_t row_width = lv_obj_get_content_width(cards_row_);
    if (row_width <= 0)
        return;
    laid_out_row_width_ = row_width;

    const bool tiles = std::any_of(unit_cards_.begin(), unit_cards_.end(),
                                   [](const UnitCard& uc) { return uc.tile; });
    const int32_t gap = lv_obj_get_style_pad_column(cards_row_, LV_PART_MAIN);
    if (tiles) {
        layout_tiles(row_width, gap);
    } else {
        std::vector<int32_t> min_widths;
        for (const auto& uc : unit_cards_) {
            if (uc.card)
                min_widths.push_back(lv_obj_get_style_min_width(uc.card, LV_PART_MAIN));
        }
        const int32_t peek_width = helix::ui::overview_peek_card_width(row_width, gap, min_widths);
        for (const auto& uc : unit_cards_) {
            if (!uc.card)
                continue;
            if (peek_width > 0) {
                lv_obj_set_flex_grow(uc.card, 0);
                lv_obj_set_width(uc.card, peek_width);
            } else {
                lv_obj_remove_local_style_prop(uc.card, LV_STYLE_WIDTH, LV_PART_MAIN);
                lv_obj_set_flex_grow(uc.card, 1);
            }
        }
        lv_obj_update_layout(cards_row_);
    }

    for (const auto& uc : unit_cards_) {
        if (uc.readout_room)
            lv_obj_set_hidden(uc.readout_room, false); // DECLARATIVE_OK: measured below
    }
    lv_obj_update_layout(cards_row_);

    for (const auto& uc : unit_cards_) {
        if (!uc.readout_room)
            continue;
        const bool holds = helix::ui::overview_tile_holds_readout(
            lv_obj_get_width(uc.card), lv_obj_get_width(uc.readout_room));
        lv_obj_set_hidden(uc.readout_room, !holds); // DECLARATIVE_OK: measured layout
    }
}

int32_t AmsOverviewPanel::tile_art_room() const {
    // The tiles take the height the path does not need: in landscape the column's height less
    // the path's share and the name line; in portrait, where the panel scrolls, a tile is at
    // most half the row wide.
    lv_obj_t* column = lv_obj_get_parent(cards_row_);
    const int32_t name_h = theme_manager_get_spacing("ams_unit_name_h");
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    if (!column || (portrait && lv_subject_get_int(portrait) == 1))
        return lv_obj_get_content_width(cards_row_) * kTileArtHeightPct / 200;
    lv_obj_update_layout(column);
    const int32_t column_h = lv_obj_get_content_height(column);
    const int32_t path_h = column_h * kOverviewPathSharePct / 100;
    const int32_t row_pad = lv_obj_get_style_pad_bottom(cards_row_, LV_PART_MAIN) +
                            lv_obj_get_style_pad_row(column, LV_PART_MAIN);
    return LV_MAX(0, column_h - path_h - name_h - row_pad - path_extra_);
}

bool AmsOverviewPanel::fit_path_room() {
    const bool tiles = std::any_of(unit_cards_.begin(), unit_cards_.end(),
                                   [](const UnitCard& uc) { return uc.tile; });
    const helix::ui::syspath::SystemPathData* data =
        system_path_ ? helix::ui::syspath::system_path_data(system_path_) : nullptr;
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    const auto relayout = [this](int32_t extra) {
        path_extra_ = extra;
        layout_unit_row();
        push_unit_anchors(/*relayout=*/true);
    };
    const auto shortfall = [this, data]() {
        lv_area_t coords;
        lv_obj_get_coords(system_path_, &coords);
        return helix::ui::syspath::overview_lean_shortfall(*data, coords);
    };
    if (!tiles || !data || !cards_row_ || (portrait && lv_subject_get_int(portrait) == 1)) {
        if (path_extra_ == 0)
            return false;
        relayout(0);
        return true;
    }
    // A shortfall this small is slack worth keeping, not height to hand back.
    constexpr int32_t kSlackPx = 8;
    const int32_t start = path_extra_;
    int32_t need = shortfall();
    if ((need <= 0 && need > -kSlackPx) || need == settled_need_)
        return false;
    const int32_t floor_art =
        theme_manager_get_spacing("ams_tile_min_width") * kTileArtHeightPct / 100;
    const int32_t cap = LV_MAX(0, tile_art_room() + path_extra_ - floor_art);
    if (need > 0) {
        // Take height from the tiles until the tubes lean; tiles that still leave
        // them level would cost the tiles for nothing, so they keep their size.
        for (int pass = 0; pass < kMaxRelayoutPasses && need > 0 && path_extra_ < cap; ++pass) {
            relayout(LV_MIN(cap, path_extra_ + need));
            need = shortfall();
        }
        if (need > 0 && path_extra_ != 0)
            relayout(0);
    } else if (path_extra_ > 0) {
        // Hand back what the tubes no longer need, unless that leaves them level.
        const int32_t before = path_extra_;
        relayout(LV_MAX(0, path_extra_ + need));
        if (shortfall() > 0)
            relayout(before);
    }
    // The layout this settles on, by the shortfall it leaves: the next refresh
    // with the same shortfall has nothing new to try.
    settled_need_ = shortfall();
    if (path_extra_ != start)
        spdlog::debug("[{}] Path room: {} px taken from the tiles", get_name(), path_extra_);
    return path_extra_ != start;
}

void AmsOverviewPanel::layout_tiles(int32_t row_width, int32_t gap) {
    const int count = static_cast<int>(unit_cards_.size());
    const helix::ui::OverviewTileFit fit = helix::ui::overview_tile_fit(
        count, row_width, gap, tile_art_room(), theme_manager_get_spacing("ams_tile_min_width"));
    const bool overflow = fit.across < count;
    // DECLARATIVE_OK: measured layout; a row that fits stands centered, one that scrolls
    // starts at its left edge and snaps a tile at a time, so no tile rests cut off.
    lv_obj_set_style_flex_main_place(
        cards_row_, overflow ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_scroll_snap_x(cards_row_, overflow ? LV_SCROLL_SNAP_START : LV_SCROLL_SNAP_NONE);
    for (const auto& uc : unit_cards_) {
        if (!uc.card)
            continue;
        lv_obj_set_flex_grow(uc.card, 0);
        lv_obj_set_width(uc.card, fit.width);
        if (uc.art_stage)
            lv_obj_set_height(uc.art_stage, fit.width * kTileArtHeightPct / 100);
    }
    lv_obj_update_layout(cards_row_);
    spdlog::debug("[{}] Tiles: {} at {}x{} px, {} across in a {} px row", get_name(), count,
                  fit.width, fit.width * kTileArtHeightPct / 100, fit.across, row_width);
}

void AmsOverviewPanel::hide_clipped_card_names() {
    if (!cards_row_)
        return;
    lv_area_t row;
    lv_obj_get_coords(cards_row_, &row);
    for (const auto& uc : unit_cards_) {
        if (!uc.card || !uc.name_label)
            continue;
        lv_area_t card;
        lv_obj_get_coords(uc.card, &card);
        const bool whole = card.x1 >= row.x1 && card.x2 <= row.x2;
        // DECLARATIVE_OK: measured against the row's scroll position
        lv_obj_set_style_opa(uc.name_label, whole ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_MAIN);
    }
}

void AmsOverviewPanel::on_cards_row_resized(lv_event_t* e) {
    // DECLARATIVE_OK: LV_EVENT_SIZE_CHANGED has no declarative equivalent. The row sizes its
    // cards from its own width, and that cannot run inside the layout pass that reports it.
    auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e));
    if (!self || !self->cards_row_ || self->unit_view_active_)
        return;
    const int32_t width = lv_obj_get_content_width(self->cards_row_);
    if (width > 0 && width != self->laid_out_row_width_)
        self->on_state_changed("[AmsOverviewPanel] cards row resized");
}

void AmsOverviewPanel::create_unit_cards(const AmsSystemInfo& info, const AmsBackend& backend) {
    if (!cards_row_) {
        return;
    }

    // Flush pending layout so LVGL doesn't reference children we're about to
    // destroy (use-after-free in layout_update_core, issue #711). Called from
    // refresh_units under the slots_version observer — safe_clean_children
    // escapes UpdateQueue::process_pending() so sync deletion can't corrupt
    // LVGL's event linked list (#776).
    lv_obj_update_layout(cards_row_);
    helix::ui::safe_clean_children(cards_row_);
    unit_cards_.clear();
    // New tiles start at their full height: fit_path_room() decides their path room afresh.
    forget_path_room();

    const int unit_count = static_cast<int>(info.units.size());
    if (unit_count > AmsState::kMaxUnits) {
        // One line naming the cap, instead of seven XML parser warnings per
        // excess card. Those cards still render their slots; only the
        // temperature/humidity badge is unavailable.
        spdlog::warn("[{}] Backend reports {} units but only {} have environment subjects - "
                     "unit {} onward render without the temp/humidity badge",
                     get_name(), unit_count, AmsState::kMaxUnits, AmsState::kMaxUnits + 1);
    }

    // Cards run in nozzle order (SystemToolLayout::display_order).
    const std::vector<int> order =
        ams_draw::compute_system_tool_layout(info, AmsState::instance().get_backend())
            .display_order;

    // Beside drawn units, a unit with no drawing is a compact tile of its lane bars.
    const bool any_art = std::any_of(order.begin(), order.begin() + unit_count,
                                     [&](int u) { return unit_has_art(info, u); });

    for (int slot = 0; slot < unit_count; ++slot) {
        const int i = order[slot];
        const AmsUnit& unit = info.units[i];
        UnitCard uc;
        uc.unit_index = i;

        // Create card from XML component — all static styling is declarative.
        // Fully-expanded per-unit subject names (kept alive across lv_xml_create) so
        // each card binds to its own unit's environment-indicator subjects. Units
        // past kMaxUnits get the always-off placeholders — AmsState owns which is
        // which, since it owns the cap and the registrations.
        const AmsState::EnvIndicatorSubjectNames s = AmsState::env_indicator_subject_names(i);
        const std::string absent = AmsState::unit_absent_subject_name(i);
        const std::string disconnected = AmsState::unit_disconnected_subject_name(i);
        const std::string logo_color = AmsState::unit_logo_color_subject_name(i);
        uc.has_art = unit_has_art(info, i);
        const bool as_tile = uc.has_art || any_art;
        // A tile takes the card's name: the tour and ctl recipes find a unit by it.
        const std::string index = std::to_string(i);
        const char* attrs[] = {"index",
                               index.c_str(),
                               "absent",
                               absent.c_str(),
                               as_tile ? "name" : "logo_color",
                               as_tile ? "ams_unit_card" : logo_color.c_str(),
                               "disconnected",
                               disconnected.c_str(),
                               "temp_text",
                               s.temp_text.c_str(),
                               "humidity_text",
                               s.humidity_text.c_str(),
                               "humidity",
                               s.humidity.c_str(),
                               "humidity_status",
                               s.humidity_status.c_str(),
                               "humidity_visible",
                               s.humidity_visible.c_str(),
                               "visible",
                               s.visible.c_str(),
                               "drying_active",
                               s.drying_active.c_str(),
                               "drying_text",
                               s.drying_text.c_str(),
                               nullptr,
                               nullptr};
        uc.card = static_cast<lv_obj_t*>(
            lv_xml_create(cards_row_, as_tile ? "ams_unit_tile" : "ams_unit_card", attrs));
        if (!uc.card) {
            spdlog::error("[{}] Failed to create ams_unit_card XML for unit {}", get_name(), i);
            continue;
        }

        // Cards share the row's width; tiles are sized by layout_tiles().
        uc.tile = as_tile;
        lv_obj_set_flex_grow(uc.card, as_tile ? 0 : 1);

        // Find child widgets declared in XML
        // required-names: ams_unit_tile ams_unit_card
        uc.name_label = helix::ui::find_required(uc.card, "unit_name", get_name());
        if (as_tile) {
            // required-names: ams_unit_tile
            lv_obj_t* stage = helix::ui::find_required(uc.card, "tile_stage", get_name());
            uc.art_stage = stage;
            // required-names: ams_unit_tile
            uc.readout_room = helix::ui::find_required(uc.card, "tile_readout_room", get_name());
            for (lv_obj_t* clip : {uc.card, stage}) {
                // DECLARATIVE_OK: extended draw size has no XML form
                lv_obj_add_event_cb(clip, tile_readout_ext_draw_cb, LV_EVENT_REFR_EXT_DRAW_SIZE,
                                    nullptr);
                lv_obj_refresh_ext_draw_size(clip);
            }
            if (uc.has_art) {
                // required-names: ams_unit_tile
                uc.art = helix::ui::find_required(uc.card, "unit_art", get_name());
            } else {
                // required-names: ams_unit_tile
                uc.bars_container = helix::ui::find_required(uc.card, "bars_container", get_name());
            }
        } else {
            // required-names: ams_unit_card
            uc.logo_image = helix::ui::find_required(uc.card, "unit_logo", get_name());
            // required-names: ams_unit_card
            uc.bars_container = helix::ui::find_required(uc.card, "bars_container", get_name());
            // required-names: ams_unit_card
            uc.slot_count_label = helix::ui::find_required(uc.card, "slot_count", get_name());
        }

        // Stamp the unit index on the environment indicator so its click handler
        // knows which unit's overlay to open.
        // required-names: ams_unit_tile ams_unit_card
        if (lv_obj_t* ind = helix::ui::find_required(uc.card, "env_indicator", get_name())) {
            lv_obj_set_user_data(ind, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
            if (!as_tile) {
                // A card's readout shares the line under its bars; a tile keeps its own.
                uc.env_line = ind;
                // DECLARATIVE_OK: LV_EVENT_SIZE_CHANGED has no declarative equivalent; a
                // reading or a dryer that changes the line's width re-decides whether it fits.
                lv_obj_add_event_cb(ind, &AmsOverviewPanel::on_env_line_size_changed,
                                    LV_EVENT_SIZE_CHANGED, this);
            }
        }

        // Set dynamic content only — unit name and slot count vary per unit
        uc.display_name = helix::ui::unit_display_name(unit, i);
        helix::ui::set_row_label_text(uc.card, "unit_name", uc.display_name.c_str());

        set_slot_count_label(uc.slot_count_label,
                             helix::lane_noun_for(backend, unit.first_slot_global_index),
                             unit.slot_count);

        // Create the mini bars for this unit (dynamic — slot count varies)
        create_mini_bars(uc, unit);

        // Create error badge (top-right of card, initially hidden)
        uc.error_badge = ams_draw::create_error_badge(uc.card, 12);
        lv_obj_set_align(uc.error_badge, LV_ALIGN_TOP_RIGHT);
        lv_obj_set_style_translate_x(uc.error_badge, -4, LV_PART_MAIN);
        lv_obj_set_style_translate_y(uc.error_badge, 4, LV_PART_MAIN);

        {
            bool animate = DisplaySettingsManager::instance().get_animations_enabled();
            auto worst = ams_draw::worst_unit_severity(unit);
            ams_draw::update_error_badge(uc.error_badge, unit.has_any_error(), worst, animate);
        }

        unit_cards_.push_back(uc);
    }

    spdlog::debug("[{}] Created {} unit cards from XML (bypass={})", get_name(),
                  static_cast<int>(unit_cards_.size()), info.supports_bypass);
}

void AmsOverviewPanel::update_unit_card(UnitCard& card, const AmsUnit& unit,
                                        const AmsBackend& backend) {
    if (!card.card) {
        return;
    }

    // Update name label. Keep display_name in step - it is the only untruncated
    // copy, and publish_cards_compact() measures it.
    card.display_name = helix::ui::unit_display_name(unit, card.unit_index);
    helix::ui::set_row_label_text(card.card, "unit_name", card.display_name.c_str());

    // Rebuild the mini bars only when a geometry input changed (lane count or
    // the measured width). Color, fill, active and error repaint in place
    // through the per-slot subjects each ams_lane_bar observes.
    // Flush pending layout first — deferred callbacks can run between layout
    // passes, and cleaning children while LVGL still references them causes
    // use-after-free in layout_update_core (issue #711). Called from refresh_units
    // under the slots_version observer — safe_clean_children escapes
    // UpdateQueue::process_pending() so sync deletion can't corrupt LVGL's
    // event linked list (#776).
    if (card.bars_container) {
        lv_obj_update_layout(card.bars_container);
        int slot_count = static_cast<int>(unit.slots.size());
        const int bars_shown = card_fit(card.bars_container, unit, 0).bars_shown;
        if (helix::ui::lane_bars_stale(
                card.bars_built, {unit.first_slot_global_index, slot_count,
                                  measured_bar_width(card.bars_container, slot_count,
                                                     tall_bars(card.tile, card.has_art, unit)),
                                  bars_mask(unit, bars_shown),
                                  measured_bar_height(card.bars_container,
                                                      tall_bars(card.tile, card.has_art, unit))})) {
            helix::ui::safe_clean_children(card.bars_container);
            create_mini_bars(card, unit);
        }
    }

    set_slot_count_label(card.slot_count_label,
                         helix::lane_noun_for(backend, unit.first_slot_global_index),
                         unit.slot_count);

    if (card.error_badge) {
        bool animate = DisplaySettingsManager::instance().get_animations_enabled();
        auto worst = ams_draw::worst_unit_severity(unit);
        ams_draw::update_error_badge(card.error_badge, unit.has_any_error(), worst, animate);
    }
}

void AmsOverviewPanel::create_mini_bars(UnitCard& card, const AmsUnit& unit) {
    if (!card.bars_container) {
        return;
    }

    int slot_count = static_cast<int>(unit.slots.size());
    if (slot_count <= 0) {
        card.bars_built = {unit.first_slot_global_index, 0, 0, 0};
        return;
    }

    // Bar width is measured to fit the container (rule 8's measured-layout
    // exception keeps it in C++); everything else - state, fill, color, the
    // active and error decorations - flows from AmsState's per-slot subjects
    // inside ams_lane_bar, so the bars repaint in place instead of being
    // rebuilt on every refresh.
    // The bars take the card's full width; a unit with more lanes than fit at
    // the floor width draws the ones that do, and its lane count says how many.
    const bool tall = tall_bars(card.tile, card.has_art, unit);
    int32_t bar_width = measured_bar_width(card.bars_container, slot_count, tall);
    const int32_t bar_height = measured_bar_height(card.bars_container, tall);
    const uint32_t mask = bars_mask(unit, card_fit(card.bars_container, unit, 0).bars_shown);
    card.bars_built = {unit.first_slot_global_index, slot_count, bar_width, mask, bar_height};

    helix::ui::ams_lane_bar_create_range(card.bars_container, unit.first_slot_global_index,
                                         bars_end(unit, mask), bar_width, bar_height, mask);
}

// System Path

void AmsOverviewPanel::push_unit_anchors(bool relayout) {
    if (!system_path_ || !cards_row_)
        return;

    // Only the refresh path needs a layout flush (the cards were just created).
    // During LV_EVENT_SCROLL the coordinates already carry the new scroll offset,
    // and forcing a relayout mid-scroll would re-enter LVGL's layout pass on every
    // scroll step.
    if (relayout)
        lv_obj_update_layout(cards_row_);

    lv_area_t path_coords;
    lv_obj_get_coords(system_path_, &path_coords);

    int32_t narrowest = LV_COORD_MAX;
    for (const auto& uc : unit_cards_) {
        if (!uc.card || uc.unit_index < 0)
            continue;
        lv_area_t card_coords;
        lv_obj_get_coords(uc.card, &card_coords);
        int32_t center_x = (card_coords.x1 + card_coords.x2) / 2 - path_coords.x1;
        ui_system_path_canvas_set_unit_x(system_path_, uc.unit_index, center_x);
        if (!uc.has_art) // a tile has no logo to shed
            narrowest = LV_MIN(narrowest, lv_area_get_width(&card_coords));
    }

    if (narrowest != LV_COORD_MAX) {
        publish_cards_compact(narrowest);
    }
    publish_cards_env_line();
    hide_clipped_card_names();
}

// Decide whether every unit card has room for its environment line under a full
// row of bars, and publish it for ams_unit_card.xml. One answer for the row keeps
// the cards alike: a unit whose line does not fit, or whose lanes overflow the
// bars, leaves every card's readout to its unit's page.
// DECLARATIVE_OK: the widths are measured; the show/hide itself is bound in XML.
void AmsOverviewPanel::publish_cards_env_line() {
    auto* backend = AmsState::instance().get_backend();
    if (!backend || unit_cards_.empty()) {
        return;
    }
    const auto snapshot = AmsState::instance().system_info();
    const AmsSystemInfo& info = *snapshot;
    const int unit_count = static_cast<int>(info.units.size());

    bool line = true;
    for (const auto& uc : unit_cards_) {
        if (!uc.bars_container || !uc.env_line || uc.unit_index < 0 ||
            uc.unit_index >= unit_count || uc.unit_index >= AmsState::kMaxUnits) {
            continue;
        }
        lv_subject_t* visible = AmsState::instance().get_env_ind_visible_subject(uc.unit_index);
        if (!visible || lv_subject_get_int(visible) == 0) {
            continue;
        }
        // The line's own width stands whether it is shown or not: LVGL lays out a
        // hidden widget's children too, so this never feeds back on the answer.
        const int32_t line_w = LV_MAX(lv_obj_get_width(uc.env_line), 1);
        const auto fit = card_fit(uc.bars_container, info.units[uc.unit_index], line_w);
        if (fit.environment != helix::ui::CardEnvironment::Line) {
            line = false;
            spdlog::debug("[{}] Unit {} environment line {}px dropped: card content {}px, {} of "
                          "its lanes fit",
                          get_name(), uc.unit_index, line_w,
                          lv_obj_get_content_width(uc.bars_container), fit.bars_shown);
        }
    }

    lv_subject_t* subj = AmsState::instance().get_cards_env_line_subject();
    if (subj && lv_subject_get_int(subj) != (line ? 1 : 0)) {
        lv_subject_set_int(subj, line ? 1 : 0);
        spdlog::debug("[{}] Unit cards environment: {}", get_name(),
                      line ? "one line under the bars" : "left to each unit's page");
    }
}

void AmsOverviewPanel::on_env_line_size_changed(lv_event_t* e) {
    // DECLARATIVE_OK: LV_EVENT_SIZE_CHANGED has no declarative equivalent.
    if (auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e)))
        self->publish_cards_env_line();
}

// Decide whether the unit cards have to shed decoration to stay readable, and
// publish it for ams_unit_card.xml to bind against.
//
// This is measured rather than derived from a token or a breakpoint on purpose:
// card width is (row width / unit count), so a 5-unit rig on a large screen is
// tighter than a 2-unit rig on a small one, and neither input alone predicts it.
// DECLARATIVE_OK: computing the DATA in C++ is the rule - the appearance change
// itself stays in XML, bound to this subject.
void AmsOverviewPanel::publish_cards_compact(int32_t narrowest_card_w) {
    // Content width the card has left after its own padding.
    // ams_unit_card.xml pads the card's left and right with space_xs.
    const int32_t content_w = narrowest_card_w - 2 * theme_manager_get_spacing("space_xs");

    // Widest unit name that has to fit, and the logo's declared size.
    //
    // NONE of these inputs depend on whether the logo is currently shown - that
    // is deliberate. Measuring the logo widget would make the rule feed back on
    // its own output (hide it, the row gets roomier, unhide it, repeat), so the
    // logo contributes its STYLE width, which LVGL keeps while hidden, and the
    // card width comes from row-width/unit-count, which the logo does not affect.
    int32_t widest_name = 0;
    int32_t logo_w = 0;
    for (const auto& uc : unit_cards_) {
        if (uc.has_art)
            continue;
        if (uc.name_label && !uc.display_name.empty()) {
            const lv_font_t* font = lv_obj_get_style_text_font(uc.name_label, LV_PART_MAIN);
            if (font) {
                lv_point_t size;
                // Measure the STORED name, never lv_label_get_text(): long_mode=dots
                // rewrites the label's buffer with the ellipsized string, so reading
                // it back measures the truncation and always reports a fit.
                lv_text_get_size(&size, uc.display_name.c_str(), font, 0, 0, LV_COORD_MAX,
                                 LV_TEXT_FLAG_NONE);
                widest_name = LV_MAX(widest_name, size.x);
            }
        }
        if (uc.logo_image && logo_w == 0) {
            logo_w = lv_obj_get_style_width(uc.logo_image, LV_PART_MAIN);
        }
    }

    // Hide the logo exactly when the name cannot be read beside it. If the name
    // does not fit even without the logo, hiding still buys the title its widest
    // possible ellipsis.
    const int32_t needed = logo_w + theme_manager_get_spacing("space_xs") + widest_name;
    const bool compact = (widest_name > 0) && (content_w < needed);

    lv_subject_t* subj = AmsState::instance().get_cards_compact_subject();
    if (subj && lv_subject_get_int(subj) != (compact ? 1 : 0)) {
        lv_subject_set_int(subj, compact ? 1 : 0);
        spdlog::debug("[{}] Unit cards {}: content {}px, logo {} + name {} = {}px needed",
                      get_name(), compact ? "COMPACT (logo hidden)" : "full", content_w, logo_w,
                      widest_name, needed);
    }
}

// The card row scrolls independently of the path canvas below it, so the stem
// anchors have to be re-sampled on every scroll - without this they keep
// pointing at where each card used to be (visible as connector lines that stay
// put while the cards slide under them).
void AmsOverviewPanel::on_cards_row_scrolled(lv_event_t* e) {
    // DECLARATIVE_OK: LV_EVENT_SCROLL has no declarative equivalent, and the
    // value being recomputed is measured pixel geometry.
    auto* self = static_cast<AmsOverviewPanel*>(lv_event_get_user_data(e));
    if (self)
        self->push_unit_anchors(/*relayout=*/false);
}

void AmsOverviewPanel::refresh_system_path(const AmsSystemInfo& info, int current_slot) {
    if (!system_path_)
        return;

    int unit_count = static_cast<int>(info.units.size());
    ui_system_path_canvas_set_unit_count(system_path_, unit_count);

    push_unit_anchors(/*relayout=*/true);

    int active_unit = info.get_active_unit_index();
    ui_system_path_canvas_set_active_unit(system_path_, active_unit);

    if (current_slot >= 0) {
        const SlotInfo* slot = info.get_slot_global(current_slot);
        if (slot) {
            ui_system_path_canvas_set_active_color(system_path_, slot->color_rgb);
        }
    }

    ui_system_path_canvas_set_filament_loaded(system_path_, info.filament_loaded);

    // Set bypass path state (canvas draws the connecting lines only)
    const bool bypass_active = helix::ui::bypass_filament_at_toolhead(info);
    uint32_t bypass_color = 0x888888; // Default gray when no external spool assigned
    auto ext_spool = AmsState::instance().get_external_spool_info();
    if (ext_spool) {
        bypass_color = ext_spool->color_rgb;
    }
    ui_system_path_canvas_set_bypass(
        system_path_, helix::ui::bypass_node_visible_for(AmsState::instance().get_backend()),
        bypass_active, bypass_color);

    // Drive the shared BypassSpoolWidgets overlay from current state. On AFC the
    // whole node disappears while bypass is disengaged — AFC reports a virtual
    // bypass whether or not one exists, so leaving it on the path advertised a
    // bypass the machine does not have (#1229).
    const bool show_bypass = helix::ui::bypass_node_visible_for(AmsState::instance().get_backend());
    if (bypass_widgets_.valid()) {
        helix::ui::bypass_spool_set_visible(bypass_widgets_, show_bypass);
        if (show_bypass) {
            bypass_spool_set_has_spool(bypass_widgets_, ext_spool.has_value());
            if (ext_spool)
                bypass_spool_set_filament(bypass_widgets_, *ext_spool);
            else
                bypass_spool_set_color(bypass_widgets_, bypass_color);
            bypass_spool_set_material(bypass_widgets_, (ext_spool && !ext_spool->material.empty())
                                                           ? ext_spool->material.c_str()
                                                           : "");
            update_bypass_widgets_position();
        }
    }

    // Compute physical tool layout (handles HUB units with unique per-lane mapped_tools)
    auto* backend = AmsState::instance().get_backend();
    auto tool_layout = ams_draw::compute_system_tool_layout(info, backend);

    // Set per-unit hub sensor states, topology, and tool routing
    for (int i = 0; i < unit_count && i < static_cast<int>(info.units.size()); ++i) {
        const auto& unit = info.units[i];
        ui_system_path_canvas_set_unit_hub_sensor(system_path_, i, unit.has_hub_sensor,
                                                  unit.hub_sensor_triggered);

        // The unit's furthest-loaded lane colors its route when it is not the
        // active unit.
        const helix::ui::UnitLane lane =
            backend ? helix::ui::unit_furthest_lane(*backend, unit) : helix::ui::UnitLane{};
        ui_system_path_canvas_set_unit_lane(system_path_, i, static_cast<int>(lane.segment),
                                            lane.color);

        PathTopology topo = unit.topology;
        if (backend) {
            topo = backend->get_unit_topology(i);
        }
        ui_system_path_canvas_set_unit_topology(system_path_, i, static_cast<int>(topo));
        helix::ui::ui_system_path_canvas_set_unit_absent(system_path_, i, unit.absent);

        if (i < static_cast<int>(tool_layout.units.size())) {
            const auto& utl = tool_layout.units[i];
            ui_system_path_canvas_set_unit_tools(system_path_, i, utl.tool_count,
                                                 utl.first_physical_tool);

            // The unit's hub and the buffer under it: the box the unit view shows
            // for the hub's first unit. Units on one hub get one group number.
            const int buffer_unit = helix::ui::overview_buffer_unit(tool_layout, i);
            helix::ui::BufferBoxState buffer;
            if (buffer_unit >= 0) {
                buffer = helix::ui::ams_detail_buffer_box(info, buffer_unit);
            }
            helix::ui::ui_system_path_canvas_set_unit_hub(
                system_path_, i, helix::ui::overview_hub_group(tool_layout, i), buffer.present,
                buffer.fault, helix::ui::buffer_meter_position(buffer.bias, buffer.state));
        }
    }

    // Translate active slot's virtual tool number to physical nozzle index
    int active_tool = -1;
    if (current_slot >= 0) {
        const SlotInfo* active_slot = info.get_slot_global(current_slot);
        if (active_slot && active_slot->mapped_tool >= 0) {
            auto it = tool_layout.virtual_to_physical.find(active_slot->mapped_tool);
            if (it != tool_layout.virtual_to_physical.end()) {
                active_tool = it->second;
            }
        }
    }

    ui_system_path_canvas_set_total_tools(system_path_, tool_layout.total_physical_tools);
    ui_system_path_canvas_set_active_tool(system_path_, active_tool);

    // Each tool's own lane as the backend reads it at that tool, so a parked, loaded tool shows
    // its filament: the furthest of the lanes mapped to it.
    {
        std::vector<std::pair<PathSegment, uint32_t>> held(
            static_cast<size_t>(std::max(tool_layout.total_physical_tools, 0)),
            {PathSegment::NONE, 0});
        for (int s = 0; backend && s < info.total_slots; ++s) {
            const SlotInfo* slot = info.get_slot_global(s);
            if (!slot || slot->mapped_tool < 0)
                continue;
            const auto it = tool_layout.virtual_to_physical.find(slot->mapped_tool);
            if (it == tool_layout.virtual_to_physical.end() || it->second < 0 ||
                it->second >= static_cast<int>(held.size()))
                continue;
            const PathSegment seg = backend->get_slot_filament_segment(s);
            if (seg > held[static_cast<size_t>(it->second)].first)
                held[static_cast<size_t>(it->second)] = {seg, slot->color_rgb};
        }
        for (size_t t = 0; t < held.size(); ++t)
            helix::ui::ui_system_path_canvas_set_tool_lane(
                system_path_, static_cast<int>(t), static_cast<int>(held[t].first), held[t].second);
    }
    ui_system_path_canvas_set_current_tool(system_path_, info.current_tool);

    // Toolhead badges, as the head-label family names each head:
    // compute_tool_badge_labels() owns that decision.
    {
        const auto badges =
            ams_draw::compute_tool_badge_labels(tool_layout, info, current_slot, active_tool);
        std::vector<const char*> badge_text;
        badge_text.reserve(badges.labels.size());
        for (const std::string& badge : badges.labels) {
            badge_text.push_back(badge.c_str());
        }
        ui_system_path_canvas_set_tool_badges(system_path_, badge_text.data(),
                                              static_cast<int>(badge_text.size()));
    }
    // Each nozzle's head is drawn in the colors saved for its own extruder.
    ui_system_path_canvas_set_tool_extruders(system_path_,
                                             ams_draw::compute_tool_extruders(tool_layout));

    // The buffer on the output line (single toolhead): the unit view's box for the
    // system reading.
    {
        const helix::ui::BufferBoxState box = helix::ui::ams_detail_buffer_box(info, -1);
        helix::ui::ui_system_path_canvas_set_buffer(
            system_path_, box.present, box.fault,
            helix::ui::buffer_meter_position(box.bias, box.state));
    }

    // Filament reach, error and the toolhead sensor
    {
        ui_system_path_canvas_set_filament_segment(
            system_path_,
            lv_subject_get_int(AmsState::instance().get_path_filament_segment_subject()));
        ui_system_path_canvas_set_error_segment(
            system_path_, backend ? static_cast<int>(backend->infer_error_segment()) : 0);

        bool has_toolhead = std::any_of(info.units.begin(), info.units.end(),
                                        [](const AmsUnit& u) { return u.has_toolhead_sensor; });
        const bool toolhead_reads =
            std::any_of(info.units.begin(), info.units.end(),
                        [](const AmsUnit& u) { return u.toolhead_sensor_triggered; });
        ui_system_path_canvas_set_toolhead_sensor(system_path_, has_toolhead, toolhead_reads);
    }

    // Status text lives in the shared sidebar component (ams_sidebar.xml), not on the canvas.

    ui_system_path_canvas_refresh(system_path_);
}
