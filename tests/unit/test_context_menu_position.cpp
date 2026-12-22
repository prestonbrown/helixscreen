// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_context_menu_position.cpp
 * @brief Placement rules for context-menu cards
 *
 * The clamp order is load-bearing: the low edge is clamped last, so an oversized
 * card overflows off the bottom instead of losing its header off the top.
 */

#include "ui_context_menu.h"

#include "../catch_amalgamated.hpp"

using helix::ui::ContextMenu;
using AnchorMode = ContextMenu::AnchorMode;
using AnchorAlign = ContextMenu::AnchorAlign;

namespace {

constexpr int32_t kMargin = 10;
constexpr int32_t kGap = 4;

} // namespace

TEST_CASE("compute_card_pos: below-anchor and click-point placement", "[context-menu][position]") {
    constexpr auto kBelow = AnchorMode::BelowAnchor;
    constexpr auto kClick = AnchorMode::ClickPoint;
    constexpr auto kCenter = AnchorAlign::Center;
    struct Row {
        const char* name;
        AnchorMode mode;
        AnchorAlign align;
        lv_point_t card;
        lv_area_t anchor;
        int32_t x;
        int32_t y;
    };
    const Row rows[] = {
        {"centred under the anchor", kBelow, kCenter, {80, 60}, {100, 100, 200, 140}, 110, 144},
        {"left-aligned", kBelow, AnchorAlign::Left, {80, 60}, {100, 100, 200, 140}, 100, 144},
        {"flips above near the bottom", kBelow, kCenter, {80, 60}, {100, 400, 200, 440}, 110, 336},
        {"flush with the bottom edge stays",
         kBelow,
         kCenter,
         {80, 60},
         {100, 100, 200, 406},
         110,
         410},
        {"clamps at the left edge", kBelow, kCenter, {80, 60}, {0, 100, 20, 140}, kMargin, 144},
        {"clamps at the right edge", kBelow, kCenter, {80, 60}, {760, 100, 800, 140}, 710, 144},
        {"hangs off the pointer", kClick, kCenter, {80, 60}, {100, 100, 100, 100}, 90, 90},
        {"mirrors at a right-edge click", kClick, kCenter, {80, 60}, {780, 100, 780, 100}, 710, 90},
        {"slides up, never flips", kClick, kCenter, {80, 60}, {100, 460, 100, 460}, 90, 410},
        {"too tall keeps its top", kBelow, kCenter, {80, 500}, {100, 100, 200, 140}, 110, kMargin},
        {"too wide keeps its left", kBelow, kCenter, {900, 60}, {100, 100, 200, 140}, kMargin, 144},
        {"oversized at a click",
         kClick,
         kCenter,
         {900, 500},
         {400, 240, 400, 240},
         kMargin,
         kMargin},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const lv_point_t pos = ContextMenu::compute_card_pos(row.card, row.anchor, {800, 480},
                                                             kMargin, kGap, row.mode, row.align);
        CHECK(pos.x == row.x);
        CHECK(pos.y == row.y);
    }
}

// AroundAnchor

namespace {

using AnchorSide = ContextMenu::AnchorSide;

struct Placed {
    lv_point_t pos;
    AnchorSide side;
};

Placed around(lv_point_t card, lv_area_t anchor, lv_point_t bounds, int32_t margin, int32_t gap) {
    AnchorSide side = AnchorSide::Over;
    const lv_point_t pos = ContextMenu::compute_card_pos(
        card, anchor, bounds, margin, gap, AnchorMode::AroundAnchor, AnchorAlign::Center, &side);
    return {pos, side};
}

/// A tile at (x, y), w by h, as inclusive LVGL coordinates.
lv_area_t tile(int32_t x, int32_t y, int32_t w, int32_t h) {
    return {x, y, x + w - 1, y + h - 1};
}

// The home grid's breakpoints: Medium 800x480 (card 180x138, margin 10, gap
// 5) and Micro 480x272 (card 120x84, margin 6, gap 2).
constexpr lv_point_t kMedium{800, 480};
constexpr lv_point_t kMediumCard{180, 138};
constexpr lv_point_t kMicro{480, 272};
constexpr lv_point_t kMicroCard{120, 84};

} // namespace

TEST_CASE("compute_card_pos: an around-anchored card takes the first side with room",
          "[context-menu][position]") {
    struct Row {
        const char* name;
        bool micro;
        lv_area_t tile;
        AnchorSide side;
        int32_t x;
        int32_t y;
    };
    const Row rows[] = {
        {"below when it fits", false, tile(560, 7, 114, 113), AnchorSide::Below, 527, 125},
        {"above when below overflows", true, tile(46, 136, 286, 132), AnchorSide::Above, 129, 50},
        {"left, top-aligned, at the right edge", false, tile(560, 125, 233, 348), AnchorSide::Left,
         375, 125},
        {"right comes before left", false, tile(7, 125, 233, 348), AnchorSide::Right, 245, 125},
        {"over a tile that fills the screen", true, tile(0, 0, 480, 272), AnchorSide::Over, 180,
         94},
        {"clamped along its side at a corner", true, tile(406, 4, 70, 64), AnchorSide::Below, 354,
         70},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const Placed p = row.micro ? around(kMicroCard, row.tile, kMicro, 6, 2)
                                   : around(kMediumCard, row.tile, kMedium, 10, 5);
        CHECK(p.side == row.side);
        CHECK(p.pos.x == row.x);
        CHECK(p.pos.y == row.y);
    }
}

TEST_CASE("compute_card_pos: at 480x272 the tile callout stays on screen beside tiles at every "
          "edge and corner",
          "[context-menu][position][edit-callout]") {
    // The grid host at Micro spans x 42..479 beside the navbar. A 2x2 tile is
    // 142x132, the card 120x84 at worst, the gap space_xs plus the caret.
    constexpr int32_t kMargin = 6;
    constexpr int32_t kGap = 7;
    constexpr int32_t kLeft = 46;
    constexpr int32_t kTop = 4;
    constexpr int32_t kRight = 476;
    constexpr int32_t kBottom = 268;
    constexpr lv_point_t card{120, 84};
    constexpr lv_point_t size{142, 132};
    const int32_t xs[] = {kLeft, (kLeft + kRight) / 2 - size.x / 2, kRight - size.x};
    const int32_t ys[] = {kTop, (kTop + kBottom) / 2 - size.y / 2, kBottom - size.y};
    for (int32_t x : xs) {
        for (int32_t y : ys) {
            const lv_area_t anchor = tile(x, y, size.x, size.y);
            const Placed p = around(card, anchor, kMicro, kMargin, kGap);
            const lv_area_t placed{p.pos.x, p.pos.y, p.pos.x + card.x - 1, p.pos.y + card.y - 1};
            CAPTURE(card.x, card.y, x, y, size.x, size.y, p.pos.x, p.pos.y,
                    static_cast<int>(p.side));
            CHECK(placed.x1 >= kMargin);
            CHECK(placed.y1 >= kMargin);
            CHECK(placed.x2 < kMicro.x - kMargin);
            CHECK(placed.y2 < kMicro.y - kMargin);
            // Every tile up to 2x2 leaves a side for the card: it never covers it.
            CHECK(p.side != AnchorSide::Over);
            CHECK((placed.x2 < anchor.x1 || placed.x1 > anchor.x2 || placed.y2 < anchor.y1 ||
                   placed.y1 > anchor.y2));
        }
    }
}

// side_of_anchor + compute_caret

namespace {

using CaretPlacement = ContextMenu::CaretPlacement;

constexpr int32_t kRadius = 8;
constexpr int32_t kCaret = 8;
// Closest the caret's centre may come to either end of an edge.
constexpr int32_t kInset = kRadius + kCaret;

/// A card at (x, y), w by h, placed against @p anchor; side read off the geometry.
CaretPlacement caret_for(lv_area_t card, lv_area_t anchor) {
    return ContextMenu::compute_caret(card, anchor, ContextMenu::side_of_anchor(card, anchor),
                                      kRadius, kCaret);
}

} // namespace

TEST_CASE("side_of_anchor: reads the side off the two rectangles", "[context-menu][caret]") {
    const lv_area_t anchor = tile(100, 100, 50, 50); // 100..149
    const lv_area_t small = tile(235, 140, 10, 10);
    // Right of the small anchor, then clamped down so it is below it too.
    const lv_area_t clamped = tile(250, 163, 350, 307);
    struct Row {
        lv_area_t card;
        lv_area_t anchor;
        AnchorSide preferred;
        AnchorSide expected;
    };
    const Row rows[] = {
        {tile(80, 150, 90, 40), anchor, AnchorSide::Over, AnchorSide::Below},
        {tile(80, 59, 90, 41), anchor, AnchorSide::Over, AnchorSide::Above},
        {tile(150, 90, 60, 80), anchor, AnchorSide::Over, AnchorSide::Right},
        {tile(40, 90, 60, 80), anchor, AnchorSide::Over, AnchorSide::Left},
        // A card sharing the anchor's last row covers it.
        {tile(80, 149, 90, 40), anchor, AnchorSide::Over, AnchorSide::Over},
        {tile(110, 110, 20, 20), anchor, AnchorSide::Over, AnchorSide::Over},
        // The side it was placed on wins; a preference it does not clear is ignored.
        {clamped, small, AnchorSide::Over, AnchorSide::Below},
        {clamped, small, AnchorSide::Right, AnchorSide::Right},
        {clamped, small, AnchorSide::Left, AnchorSide::Below},
    };
    for (const Row& row : rows) {
        CAPTURE(row.card.x1, row.card.y1, static_cast<int>(row.preferred));
        const AnchorSide side =
            row.preferred == AnchorSide::Over
                ? ContextMenu::side_of_anchor(row.card, row.anchor)
                : ContextMenu::side_of_anchor(row.card, row.anchor, row.preferred);
        CHECK(side == row.expected);
    }
}

TEST_CASE("compute_caret: follows the anchor's middle, clear of the card's corners",
          "[context-menu][caret]") {
    // A tall tile; cards beside it are top-aligned.
    const lv_area_t tall = tile(560, 125, 233, 348);
    struct Row {
        const char* name;
        lv_area_t card;
        lv_area_t anchor;
        AnchorSide side;
        int32_t offset;
    };
    const Row rows[] = {
        {"below", tile(250, 260, 200, 100), tile(300, 200, 60, 40), AnchorSide::Below, 79},
        {"above", tile(250, 80, 200, 100), tile(300, 200, 60, 40), AnchorSide::Above, 79},
        {"left end", tile(100, 100, 200, 80), tile(98, 60, 6, 20), AnchorSide::Below, kInset},
        {"right end", tile(100, 100, 200, 80), tile(296, 60, 6, 20), AnchorSide::Below,
         200 - 1 - kInset},
        // The anchor lies wholly beyond the card's span: the nearer end.
        {"anchor past the right", tile(400, 100, 200, 80), tile(700, 20, 60, 40), AnchorSide::Below,
         200 - 1 - kInset},
        {"anchor past the left", tile(400, 100, 200, 80), tile(10, 300, 60, 40), AnchorSide::Above,
         kInset},
        {"left edge, past the bottom", tile(375, 125, 180, 138), tall, AnchorSide::Left,
         138 - 1 - kInset},
        {"right edge", tile(10, 200, 180, 300), tile(0, 250, 5, 21), AnchorSide::Right, 60},
        {"an edge too short for the inset", tile(100, 100, 24, 80), tile(90, 60, 10, 10),
         AnchorSide::Below, 12},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const CaretPlacement p = caret_for(row.card, row.anchor);
        CHECK(p.side == row.side);
        CHECK(p.offset == row.offset);
    }

    // No caret over the anchor, or with no caret size.
    const CaretPlacement over = caret_for(tile(100, 100, 200, 100), tile(150, 120, 20, 20));
    CHECK(over.side == AnchorSide::Over);
    CHECK_FALSE(over.visible());
    CHECK_FALSE(ContextMenu::compute_caret(tile(0, 0, 10, 10), tile(0, 20, 10, 10),
                                           AnchorSide::Above, kRadius, 0)
                    .visible());
}
