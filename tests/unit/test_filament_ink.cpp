// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "filament_ink.h"
#include "filament_tube_stroker.h"
#include "src/ui/filament/ui_filament_path_plan.h"

#include <cstring>
#include <set>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::ui::fpath::PathPlan;
using helix::ui::fpath::Route;
using helix::ui::fpath::SpanStyle;
using helix::ui::fpath::TubePalette;
using helix::ui::fpath::TubeWall;

namespace {

constexpr int kGauge = 6; // a 4 px strand: the reference the 60 px turn is stated at
constexpr int kBore = 4;
constexpr int kX0 = 28;  // the strand's first column when the path runs down x = 30
constexpr int kTop = 10; // the path's first row
constexpr int kLen = 200;
constexpr uint32_t kGreen = 0x129153, kPurple = 0x6C2DA2, kRed = 0xC83D30;

uint32_t rgb_at(const lv_draw_buf_t* buf, int x, int y) {
    const auto* px = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x, y));
    return ((uint32_t)px[2] << 16) | ((uint32_t)px[1] << 8) | px[0];
}

int channel_gap(uint32_t a, uint32_t b) {
    int worst = 0;
    for (int shift = 0; shift <= 16; shift += 8)
        worst = std::max(worst, std::abs((int)((a >> shift) & 0xFF) - (int)((b >> shift) & 0xFF)));
    return worst;
}

/// The ink color a pixel is closest to.
uint32_t nearest_ink(uint32_t px) {
    uint32_t best = kGreen;
    for (uint32_t c : {kGreen, kPurple, kRed}) {
        auto d = [&](uint32_t k) {
            int t = 0;
            for (int shift = 0; shift <= 16; shift += 8) {
                const int g = (int)((px >> shift) & 0xFF) - (int)((k >> shift) & 0xFF);
                t += g * g;
            }
            return t;
        };
        if (d(c) < d(best))
            best = c;
    }
    return best;
}

/// A vertical tube down x = 30 painted through paint_tubes on a black canvas.
struct InkCanvas {
    lv_draw_buf_t* buf;
    lv_obj_t* canvas;
    InkCanvas() {
        buf = lv_draw_buf_create(60, 240, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
        canvas = lv_canvas_create(lv_screen_active());
        lv_canvas_set_draw_buf(canvas, buf);
    }
    ~InkCanvas() {
        lv_obj_delete(canvas);
        lv_draw_buf_destroy(buf);
    }
    void paint(const FilamentInk* ink) {
        static PathPlan plan;
        plan = PathPlan{};
        Route& r = plan.routes[0];
        r.path.add_line(30.0f, (float)kTop, 30.0f, (float)(kTop + kLen));
        r.style[0] = SpanStyle{TubeWall::Plain, lv_color_hex(kGreen), true, true};
        r.ink = ink;
        plan.route_count = 1;
        const TubePalette pal{lv_color_hex(0x444444), lv_color_hex(0x2196F3),
                              lv_color_hex(0xFF0000), lv_color_black(), kGauge};
        lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_COVER);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas, &layer);
        fpath::paint_tubes(&layer, plan, pal, /*simple=*/true);
        lv_canvas_finish_layer(canvas, &layer);
    }
    uint32_t at(int col, int s) const {
        return rgb_at(buf, kX0 + col, kTop + s);
    }
};

const FilamentInk kCoaxial = make_ink("#129153,#6C2DA2,#C83D30", "coaxial");
const FilamentInk kGradient = make_ink("#129153,#6C2DA2,#C83D30", "gradient");

} // namespace

TEST_CASE("make_ink: only 2+ colors with a multi-color mode make an ink", "[filament-ink]") {
    CHECK_FALSE(make_ink("#129153,#6C2DA2", "").multi());
    CHECK_FALSE(make_ink("#129153,#6C2DA2", "solid").multi());
    CHECK_FALSE(make_ink("#129153", "coaxial").multi());
    CHECK_FALSE(make_ink("", "gradient").multi());
    const FilamentInk c = make_ink("#129153,#6C2DA2,#C83D30", "coaxial");
    REQUIRE(c.multi());
    CHECK(c.mode == InkMode::Coaxial);
    CHECK(c.count == 3);
    CHECK(c.rgb[2] == kRed);
    CHECK(make_ink("#129153,#6C2DA2", "Longitudinal").mode == InkMode::Gradient);
    CHECK(make_ink("#129153,#6C2DA2", "gradient").mode == InkMode::Gradient);
}

TEST_CASE("ink period scales with the tube gauge", "[filament-ink]") {
    CHECK(ink_period(kInkRefGauge) == Catch::Approx(60.0f));
    CHECK(ink_period(2 * kInkRefGauge) == Catch::Approx(120.0f));
}

TEST_CASE("coaxial: a column inside one band is that color; one across two blends them",
          "[filament-ink]") {
    // Three colors over a 3 px strand: a column per band at the start of a turn.
    CHECK(ink_coaxial_rgb(kCoaxial, 0, 3, 0.0f, 60.0f) == kGreen);
    CHECK(ink_coaxial_rgb(kCoaxial, 1, 3, 0.0f, 60.0f) == kPurple);
    CHECK(ink_coaxial_rgb(kCoaxial, 2, 3, 0.0f, 60.0f) == kRed);
    // A third of a turn moves every band one column; a whole turn is back where it began.
    CHECK(ink_coaxial_rgb(kCoaxial, 0, 3, 20.0f, 60.0f) == kPurple);
    CHECK(ink_coaxial_rgb(kCoaxial, 0, 3, 60.0f, 60.0f) == kGreen);
    // A sixth of a turn puts each column half on two bands: the halfway color.
    CHECK(channel_gap(ink_coaxial_rgb(kCoaxial, 0, 3, 10.0f, 60.0f), 0x3F5F7A) <= 1);
    // The last column wraps around to the first color.
    CHECK(channel_gap(ink_coaxial_rgb(kCoaxial, 2, 3, 10.0f, 60.0f), 0x6D6742) <= 1);
}

TEST_CASE("gradient fades through the colors, one per period, and back to the first",
          "[filament-ink]") {
    CHECK(ink_gradient_rgb(kGradient, 0.0f, 60.0f) == kGreen);
    CHECK(ink_gradient_rgb(kGradient, 60.0f, 60.0f) == kPurple);
    CHECK(ink_gradient_rgb(kGradient, 120.0f, 60.0f) == kRed);
    CHECK(ink_gradient_rgb(kGradient, 180.0f, 60.0f) == kGreen);
    const uint32_t mid = ink_gradient_rgb(kGradient, 30.0f, 60.0f);
    CHECK(mid != kGreen);
    CHECK(mid != kPurple);
    CHECK(channel_gap(mid, 0x3F5F7A) <= 1); // the two colors' halfway point
}

TEST_CASE_METHOD(LVGLTestFixture, "a coaxial lane shows every color across the strand at one point",
                 "[filament-ink][filament-path]") {
    InkCanvas c;
    c.paint(&kCoaxial);
    for (int s : {5, 23, 61, 100, 137}) {
        std::set<uint32_t> seen;
        for (int col = 0; col < kBore; ++col)
            seen.insert(nearest_ink(c.at(col, s)));
        INFO("row " << s);
        CHECK(seen == std::set<uint32_t>{kGreen, kPurple, kRed});
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "a coaxial lane turns once every 60 px of path",
                 "[filament-ink][filament-path]") {
    InkCanvas c;
    c.paint(&kCoaxial);
    // Every color shows in any one turn of one column, and the pattern repeats 60 px on.
    for (int col = 0; col < kBore; ++col) {
        for (int s0 : {0, 17, 80}) {
            std::set<uint32_t> seen;
            for (int s = s0; s < s0 + 60; ++s)
                seen.insert(nearest_ink(c.at(col, s)));
            INFO("column " << col << " from " << s0);
            CHECK(seen.size() == 3);
        }
        // The same color 60 px on, give or take the one row a piece's end may land on.
        for (int s = 0; s < 120; ++s) {
            INFO("column " << col << " row " << s);
            const uint32_t here = c.at(col, s);
            CHECK((channel_gap(here, c.at(col, s + 60)) <= 2 ||
                   channel_gap(here, c.at(col, s + 59)) <= 2 ||
                   channel_gap(here, c.at(col, s + 61)) <= 2));
        }
    }
    // Half a turn on, the strand's column holds another color.
    bool moved = false;
    for (int s = 0; s < 60; ++s)
        moved = moved || nearest_ink(c.at(0, s)) != nearest_ink(c.at(0, s + 30));
    CHECK(moved);
}

TEST_CASE_METHOD(LVGLTestFixture, "a coaxial band edge is antialiased, not stepped",
                 "[filament-ink][filament-path]") {
    InkCanvas c;
    c.paint(&kCoaxial);
    // Along one column the color passes through blends between two bands, and no row
    // jumps the whole way from one pure color to another.
    int blends = 0;
    for (int s = 0; s < 120; ++s) {
        const uint32_t here = c.at(1, s);
        if (channel_gap(here, nearest_ink(here)) > 8)
            ++blends;
        const uint32_t next = c.at(1, s + 1);
        INFO("row " << s);
        CHECK(!(here != next && channel_gap(here, nearest_ink(here)) == 0 &&
                channel_gap(next, nearest_ink(next)) == 0 &&
                nearest_ink(here) != nearest_ink(next)));
    }
    CHECK(blends >= 6);
}

TEST_CASE_METHOD(LVGLTestFixture, "a gradient lane runs through its colors in order along the path",
                 "[filament-ink][filament-path]") {
    InkCanvas c;
    c.paint(&kGradient);
    // A piece holds the color of its middle, an eighth of a fade from the exact one at most.
    constexpr int kWithinOnePiece = 12;
    CHECK(channel_gap(c.at(1, 1), kGreen) <= kWithinOnePiece);
    CHECK(channel_gap(c.at(1, 60), kPurple) <= kWithinOnePiece);
    CHECK(channel_gap(c.at(1, 120), kRed) <= kWithinOnePiece);
    CHECK(channel_gap(c.at(1, 180), kGreen) <= kWithinOnePiece);
    // No twist: the whole width of the strand is one color at a point.
    for (int s : {10, 70, 130})
        for (int col = 1; col < kBore; ++col)
            CHECK(channel_gap(c.at(col, s), c.at(0, s)) <= 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "a solid lane paints exactly as it does with no ink",
                 "[filament-ink][filament-path]") {
    InkCanvas plain, solid;
    plain.paint(nullptr);
    const FilamentInk one = make_ink("#129153", "coaxial");
    solid.paint(&one);
    CHECK(std::memcmp(plain.buf->data, solid.buf->data, plain.buf->data_size) == 0);
    for (int s : {0, 50, 150})
        CHECK(plain.at(1, s) == kGreen);
}

TEST_CASE_METHOD(LVGLTestFixture, "an empty span shows no ink", "[filament-ink][filament-path]") {
    InkCanvas c;
    static PathPlan plan;
    plan = PathPlan{};
    Route& r = plan.routes[0];
    r.path.add_line(30.0f, (float)kTop, 30.0f, (float)(kTop + kLen));
    r.style[0] = SpanStyle{TubeWall::Plain, lv_color_black(), false, true};
    r.ink = &kCoaxial;
    plan.route_count = 1;
    const TubePalette pal{lv_color_hex(0x444444), lv_color_hex(0x2196F3), lv_color_hex(0xFF0000),
                          lv_color_black(), kGauge};
    lv_canvas_fill_bg(c.canvas, lv_color_black(), LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(c.canvas, &layer);
    fpath::paint_tubes(&layer, plan, pal, true);
    lv_canvas_finish_layer(c.canvas, &layer);
    for (int col = 0; col < kBore; ++col)
        CHECK(c.at(col, 50) == 0);
}
