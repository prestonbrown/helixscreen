// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_humidity_drop.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/sample_checks.h"
#include "core/subject.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "humidity_drop_geometry.h"
#include "humidity_sensor_manager.h"
#include "settings_manager.h"
#include "theme_manager.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::humidity_drop;

namespace {

struct Pixel {
    uint8_t b, g, r, a;
};

struct Canvas {
    int w, h;
    std::vector<uint8_t> px;
    Canvas(int w_, int h_) : w(w_), h(h_), px(static_cast<size_t>(w_ * h_ * 4), 0xAB) {}
    Pixel at(int x, int y) const {
        const uint8_t* p = &px[static_cast<size_t>((y * w + x) * 4)];
        return {p[0], p[1], p[2], p[3]};
    }
};

// Distinct, saturated colours so a pixel's source is readable from its value.
const DropColors kColors{{255, 0, 0}, {0, 0, 255}, {0, 255, 0}, {255, 255, 255}};

Canvas render(int w, int h, int humidity_x10, float phase = 0.0f) {
    Canvas c(w, h);
    rasterize(c.px.data(), w, h, w * 4, kColors, humidity_x10, phase);
    return c;
}

// A pixel whose dominant channel is green or blue: painted by a wave, not the outline.
bool is_fill(const Pixel& p) {
    return p.a > 128 && (p.g > p.r + 40 || p.b > p.r + 40);
}

int count_fill(const Canvas& c) {
    int n = 0;
    for (int y = 0; y < c.h; ++y)
        for (int x = 0; x < c.w; ++x)
            n += is_fill(c.at(x, y)) ? 1 : 0;
    return n;
}

} // namespace

// Shape

TEST_CASE("humidity_drop: the drop fits its box, centred", "[humidity_drop]") {
    for (int size : {16, 24, 48, 128}) {
        const DropShape s = fit_drop(size, size);
        CAPTURE(size);
        CHECK(s.cx == Catch::Approx(size / 2.0f));
        CHECK(s.tip_y > 0.0f);
        CHECK(s.bottom() < size);
        CHECK(s.cx - s.r > 0.0f);
        CHECK(s.cx + s.r < size);
        // Centred vertically: the air above the tip matches the air below the bottom.
        CHECK(s.tip_y == Catch::Approx(size - s.bottom()).margin(0.01));
        // Taller than wide, as the glyph is.
        CHECK(s.bottom() - s.tip_y > 2.0f * s.r);
    }
}

// Level

TEST_CASE("humidity_drop: fill fraction clamps and flags unknown", "[humidity_drop]") {
    CHECK(fill_fraction(0) == 0.0f);
    CHECK(fill_fraction(500) == Catch::Approx(0.5f));
    CHECK(fill_fraction(150) == Catch::Approx(0.15f));
    CHECK(fill_fraction(1000) == 1.0f);
    CHECK(fill_fraction(1500) == 1.0f);
    CHECK(fill_fraction(kUnknown) < 0.0f);
    CHECK(fill_fraction(-250) < 0.0f);
}

namespace {
int brightness(Rgb c) {
    return c.r * 299 + c.g * 587 + c.b * 114;
}
float hue_of(Rgb c) {
    const float r = c.r, g = c.g, b = c.b;
    return std::atan2(std::sqrt(3.0f) * (g - b), 2.0f * r - g - b);
}
} // namespace

TEST_CASE("humidity_drop: every colour derives from the theme's water colour",
          "[humidity_drop][theme]") {
    const Rgb dark_bg{0x1e, 0x1e, 0x22};
    const Rgb light_bg{0xf0, 0xf0, 0xf0};
    for (Rgb water : {Rgb{0x3A, 0x7C, 0xC8}, Rgb{0x1B, 0x3A, 0x5C}, Rgb{0x31, 0x74, 0x8F},
                      Rgb{0x83, 0xA5, 0x98}, Rgb{0x8B, 0xE9, 0xFD}}) {
        for (Rgb bg : {dark_bg, light_bg}) {
            CAPTURE(int(water.r), int(water.g), int(water.b), int(bg.r));
            const DropColors c = water_colors(water, bg);
            // The theme's hue survives.
            CHECK(std::fabs(hue_of(c.front) - hue_of(water)) < 0.2f);
            CHECK(std::fabs(hue_of(c.back) - hue_of(water)) < 0.2f);
            // Lighter wave in front, darker behind, highlight lighter still.
            CHECK(brightness(c.front) > brightness(c.back));
            CHECK(brightness(c.highlight) > brightness(c.front));
            // The outline stands off its background.
            CHECK(std::abs(brightness(c.outline) - brightness(bg)) > 255 * 1000 / 4);
        }
    }
    // A slate theme colour is lifted toward water, not left grey-blue.
    const DropColors slate = water_colors({0x1B, 0x3A, 0x5C}, light_bg);
    const int spread = std::max({slate.front.r, slate.front.g, slate.front.b}) -
                       std::min({slate.front.r, slate.front.g, slate.front.b});
    CHECK(spread > 110);
    // A theme that chose no hue keeps a grey drop.
    const DropColors grey = water_colors({0x80, 0x80, 0x80}, dark_bg);
    CHECK(grey.front.r == grey.front.g);
    CHECK(grey.front.g == grey.front.b);
    // Background decides which tone outlines: light on dark, dark on light.
    CHECK(brightness(water_colors({0x3A, 0x7C, 0xC8}, dark_bg).outline) >
          brightness(water_colors({0x3A, 0x7C, 0xC8}, light_bg).outline));
}

TEST_CASE("humidity_drop: only a drawn, partial fill animates, and only with animations on",
          "[humidity_drop]") {
    CHECK(should_animate(true, true, 500));
    CHECK(should_animate(true, true, 10));
    CHECK_FALSE(should_animate(false, true, 500));
    CHECK_FALSE(should_animate(true, false, 500));
    CHECK_FALSE(should_animate(true, true, 0));
    CHECK_FALSE(should_animate(true, true, 1000));
    CHECK_FALSE(should_animate(true, true, 1200));
    CHECK_FALSE(should_animate(true, true, kUnknown));
}

// Rasterization

TEST_CASE("humidity_drop: every pixel is written", "[humidity_drop]") {
    // The buffer starts as 0xAB garbage; a corner the rasterizer skipped would keep it.
    const Canvas c = render(24, 24, 500);
    CHECK(c.at(0, 0).a == 0);
    CHECK(c.at(23, 23).a == 0);
    CHECK(c.at(0, 0).r == 0);
}

TEST_CASE("humidity_drop: 0% and unknown fill nothing; 100% fills the inside", "[humidity_drop]") {
    const int size = 48;
    const DropShape s = fit_drop(size, size);
    CHECK(count_fill(render(size, size, 0)) == 0);
    CHECK(count_fill(render(size, size, kUnknown)) == 0);

    const Canvas full = render(size, size, 1000);
    const Pixel centre = full.at(static_cast<int>(s.cx), static_cast<int>(s.cy));
    CHECK(is_fill(centre));
    const int near_tip_y = static_cast<int>(s.tip_y + stroke_width(s) * 3.0f);
    CHECK(is_fill(full.at(static_cast<int>(s.cx), near_tip_y)));
}

TEST_CASE("humidity_drop: the fill grows with humidity", "[humidity_drop]") {
    const int size = 64;
    const int f15 = count_fill(render(size, size, 150));
    const int f50 = count_fill(render(size, size, 500));
    const int f85 = count_fill(render(size, size, 850));
    const int f100 = count_fill(render(size, size, 1000));
    CHECK(f15 > 0);
    CHECK(f15 < f50);
    CHECK(f50 < f85);
    // Past 85% only the outline-thin tip is left to fill.
    CHECK(f85 <= f100);
    CHECK(count_fill(render(size, size, 750)) < f85);
}

TEST_CASE("humidity_drop: half full fills below the middle, not above it", "[humidity_drop]") {
    const int size = 64;
    const DropShape s = fit_drop(size, size);
    const Canvas c = render(size, size, 500);
    const float mid = (s.tip_y + s.bottom()) / 2.0f;
    const int cx = static_cast<int>(s.cx);
    CHECK(is_fill(c.at(cx, static_cast<int>(mid + 8))));
    CHECK_FALSE(is_fill(c.at(cx, static_cast<int>(mid - 14))));
}

// Widget

namespace {
lv_obj_t* make_drop(lv_obj_t* parent, const char* subject, const char* size = "md") {
    const char* attrs[] = {"bind_value", subject, "size", size, nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "humidity_drop", attrs));
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: a font change resizes it with the icon",
                 "[humidity_drop][widget]") {
    // bind_tile_rung re-faces an icon by its text font; the drop follows the same font.
    helix::ui::register_humidity_drop_widget();
    const char* attrs[] = {"size", "xs", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    lv_obj_update_layout(test_screen());
    const int32_t small_h = lv_obj_get_height(drop);
    lv_obj_set_style_text_font(drop, &mdi_icons_48, LV_PART_MAIN);
    lv_obj_update_layout(test_screen());
    CHECK(lv_obj_get_height(drop) > small_h);
    CHECK(lv_obj_get_height(drop) == static_cast<int32_t>(lv_font_get_line_height(&mdi_icons_48)));
    lv_obj_delete(drop);
}

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: explicit width and height win over the font",
                 "[humidity_drop][widget]") {
    helix::ui::register_humidity_drop_widget();
    const char* attrs[] = {"width", "90", "height", "120", "size", "xs", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    lv_obj_update_layout(test_screen());
    CHECK(lv_obj_get_width(drop) == 90);
    CHECK(lv_obj_get_height(drop) == 120);
    lv_obj_delete(drop);
}

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: the wave ticks only while animations are on",
                 "[humidity_drop][widget]") {
    helix::ui::register_humidity_drop_widget();
    SettingsManager::instance().init_subjects();
    auto& dsm = DisplaySettingsManager::instance();
    const bool was = dsm.get_animations_enabled();
    const char* attrs[] = {"size", "lg", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    helix::ui::humidity_drop_set_value(drop, 500);

    // The test display never runs periodic timers, so step the shared one by hand.
    dsm.set_animations_enabled(false);
    const float frozen = helix::ui::humidity_drop_phase();
    helix::ui::humidity_drop_tick();
    CHECK(helix::ui::humidity_drop_phase() == frozen);

    dsm.set_animations_enabled(true);
    helix::ui::humidity_drop_tick();
    CHECK(helix::ui::humidity_drop_phase() != frozen);

    dsm.set_animations_enabled(was);
    lv_obj_delete(drop);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "humidity_drop: the home humidity tile's drop follows the chamber",
                 "[humidity_drop][widget]") {
    auto& sensors = helix::sensors::HumiditySensorManager::instance();
    sensors.init_subjects();
    lv_subject_t* chamber = sensors.get_chamber_humidity_subject();
    REQUIRE(chamber != nullptr);
    lv_subject_set_int(chamber, 612);

    auto* tile =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "panel_widget_humidity", nullptr));
    REQUIRE(tile != nullptr);
    lv_obj_t* drop = lv_obj_find_by_name(tile, "humidity_icon");
    REQUIRE(drop != nullptr);
    REQUIRE(helix::ui::is_humidity_drop(drop));
    CHECK(helix::ui::humidity_drop_value(drop) == 612);

    lv_subject_set_int(chamber, -1);
    CHECK(helix::ui::humidity_drop_value(drop) == kUnknown);
    lv_obj_delete(tile);
}

TEST_CASE_METHOD(XMLTestFixture, "humidity_drop: a theme change re-tints the drop",
                 "[humidity_drop][widget][theme]") {
    helix::ui::register_humidity_drop_widget();
    auto& tm = ThemeManager::instance();
    const char* attrs[] = {"size", "lg", nullptr};
    auto* drop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "humidity_drop", attrs));
    REQUIRE(drop != nullptr);
    helix::ui::humidity_drop_set_value(drop, 1000);
    lv_obj_update_layout(test_screen());
    // The drop's centre pixel, as it draws: red minus blue.
    auto centre_warmth = [drop]() {
        lv_draw_buf_t* snap = lv_snapshot_take(drop, LV_COLOR_FORMAT_ARGB8888);
        REQUIRE(snap != nullptr);
        const uint32_t x = snap->header.w / 2;
        const uint32_t y = snap->header.h * 2 / 3;
        const uint8_t* p = snap->data + y * snap->header.stride + x * 4;
        const int warmth = int(p[2]) - int(p[0]);
        lv_draw_buf_destroy(snap);
        return warmth;
    };

    const DropColors before = helix::ui::humidity_drop_colors();
    const int cool = centre_warmth();
    ThemePalette warm = tm.current_palette();
    warm.info = lv_color_hex(0xC8503A);
    tm.preview_palette(warm);
    const DropColors during = helix::ui::humidity_drop_colors();
    CHECK(during.front.r > during.front.b);
    CHECK((during.front.r != before.front.r || during.front.b != before.front.b));
    // The same drop, redrawn with no restart, now in the warm water.
    CHECK(centre_warmth() > cool + 60);
    tm.cancel_preview();
    CHECK(centre_warmth() == cool);
    lv_obj_delete(drop);
    const DropColors after = helix::ui::humidity_drop_colors();
    CHECK(after.front.r == before.front.r);
    CHECK(after.front.b == before.front.b);
}
