// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "card_corners.h"

#include "display_metrics.h"
#include "theme_manager.h"

#include <cstdint>

namespace helix::ui {

namespace {

/// How far a line runs past the corner, and how far back along the edge it is brightened.
constexpr int32_t kOverrunPx = 4;
constexpr int32_t kBrightPx = 8;

int32_t scaled(int32_t px) {
    return DisplayMetrics::scaled_px(px, DisplayMetrics::active_scale());
}

/// The line width to cross with, or 0 where the card has no crossed corners: the theme
/// asks for none, or this card's own border was removed.
int32_t crossed_width(lv_obj_t* card) {
    if (ThemeManager::instance().current_palette().card_corners != CardCorners::Crossed) {
        return 0;
    }
    return lv_obj_get_style_border_width(card, LV_PART_MAIN);
}

void on_ext_draw_size(lv_event_t* e) {
    if (crossed_width(lv_event_get_current_target_obj(e)) > 0) {
        lv_event_set_ext_draw_size(e, scaled(kOverrunPx));
    }
}

/// A container that hugs its cards clips them to its own box plus its extended draw size,
/// even with overflow_visible, so it needs the same room as the cards.
void on_container_ext_draw_size(lv_event_t* e) {
    if (ThemeManager::instance().current_palette().card_corners == CardCorners::Crossed) {
        lv_event_set_ext_draw_size(e, scaled(kOverrunPx));
    }
}

void on_draw(lv_event_t* e) {
    lv_obj_t* card = lv_event_get_current_target_obj(e);
    const int32_t width = crossed_width(card);
    if (width <= 0) {
        return;
    }
    lv_area_t box;
    lv_obj_get_coords(card, &box);
    const int32_t bright = scaled(kBrightPx);
    if (lv_area_get_width(&box) < 3 * bright || lv_area_get_height(&box) < 3 * bright) {
        return;
    }

    lv_draw_fill_dsc_t line;
    lv_draw_fill_dsc_init(&line);
    line.base.layer = lv_event_get_layer(e);
    line.color = ThemeManager::instance().current_palette().border;
    line.opa = lv_obj_get_style_opa_recursive(card, LV_PART_MAIN);

    const int32_t over = scaled(kOverrunPx);
    for (const bool right : {false, true}) {
        const int32_t x1 = right ? box.x2 - bright + 1 : box.x1 - over;
        const lv_area_t across{x1, 0, x1 + bright + over - 1, 0};
        const int32_t edge_x = right ? box.x2 - width + 1 : box.x1;
        for (const bool bottom : {false, true}) {
            const int32_t edge_y = bottom ? box.y2 - width + 1 : box.y1;
            const lv_area_t horizontal{across.x1, edge_y, across.x2, edge_y + width - 1};
            lv_draw_fill(line.base.layer, &line, &horizontal);
            const int32_t y1 = bottom ? box.y2 - bright + 1 : box.y1 - over;
            const lv_area_t vertical{edge_x, y1, edge_x + width - 1, y1 + bright + over - 1};
            lv_draw_fill(line.base.layer, &line, &vertical);
        }
    }
}

} // namespace

void card_corners_attach(lv_obj_t* card) {
    if (card == nullptr) {
        return;
    }
    lv_obj_remove_event_cb(card, on_ext_draw_size);
    lv_obj_remove_event_cb(card, on_draw);
    lv_obj_add_event_cb(card, on_ext_draw_size, // DECLARATIVE_OK: draw hook
                        LV_EVENT_REFR_EXT_DRAW_SIZE, nullptr);
    lv_obj_add_event_cb(card, on_draw, LV_EVENT_DRAW_MAIN_END, // DECLARATIVE_OK: draw hook
                        nullptr);
    for (lv_obj_t* box = lv_obj_get_parent(card); box && lv_obj_is_overflow_visible(box);
         box = lv_obj_get_parent(box)) {
        lv_obj_remove_event_cb(box, on_container_ext_draw_size);
        lv_obj_add_event_cb(box, on_container_ext_draw_size, // DECLARATIVE_OK: draw hook
                            LV_EVENT_REFR_EXT_DRAW_SIZE, nullptr);
        lv_obj_refresh_ext_draw_size(box);
    }
}

} // namespace helix::ui
