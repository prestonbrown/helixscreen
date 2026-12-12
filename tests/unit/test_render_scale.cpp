// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl.h"
#include "render_scale.h"
#include "touch_calibration.h"

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

TEST_CASE("Android layout scale picks the scale for each panel class", "[render_scale]") {
    struct Row {
        const char* name;
        int native_w;
        float ddpi;
        float scale;
    };
    const Row rows[] = {
        {"Fire HD 10 (hdpi)", 1920, 240.0f, 1.5f},
        {"Echo Show 5", 960, 195.0f, 1.0f},
        {"280 dpi phone", 2400, 280.0f, 2.0f},
        {"420 dpi phone", 2400, 420.0f, 2.0f},
        {"480 dpi phone, 3200 wide", 3200, 480.0f, 2.0f},
        {"2560-wide hdpi tablet", 2560, 240.0f, 1.5f},
        {"3000-wide hdpi tablet", 3000, 240.0f, 2.0f},
        {"unknown dpi", 1920, 0.0f, 2.0f},
        {"unknown dpi, wide", 4000, 0.0f, 3.0f},
        {"4K TV at 320 dpi lays out at exactly 1920", 3840, 320.0f, 2.0f},
        {"just past 4K at 320 dpi", 3842, 320.0f, 3.0f},
        {"225 dpi boundary", 1600, 225.0f, 1.0f},
        {"just over 225 dpi", 1600, 226.0f, 1.5f},
        {"260 dpi boundary", 1920, 260.0f, 1.5f},
        {"just over 260 dpi", 1920, 261.0f, 2.0f},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(helix_render_scale_for_density(r.native_w, r.ddpi) == r.scale);
    }
}

TEST_CASE("Android layout scale does not change when the device turns", "[render_scale]") {
    // A 4000x2160 surface at 320 dpi reads 3 on its long side; judged on the
    // short side, turned upright, it would read 2.
    CHECK(helix::android_layout_scale(4000, 2160, 320.0f) == 3.0f);
    CHECK(helix::android_layout_scale(2160, 4000, 320.0f) == 3.0f);
}

TEST_CASE("Android layout scale is 1 while the surface size is unknown", "[render_scale]") {
    CHECK(helix::android_layout_scale(0, 1080, 320.0f) == 1.0f);
    CHECK(helix::android_layout_scale(1920, 0, 320.0f) == 1.0f);
    CHECK(helix::android_layout_scale(1920, 1080, 320.0f) == 2.0f);
}

TEST_CASE("Render logical size rounds to the nearest pixel", "[render_scale]") {
    CHECK(helix_render_logical_size(1920, 1.5f) == 1280);
    CHECK(helix_render_logical_size(1200, 1.5f) == 800);
    CHECK(helix_render_logical_size(2560, 1.5f) == 1707);
    CHECK(helix_render_logical_size(2400, 2.0f) == 1200);
    CHECK(helix_render_logical_size(1001, 2.0f) == 501);
}

namespace {
/// True when the placement's native rectangle lies inside the safe area.
bool inside_safe_area(const helix_render_placement_t& p, int native_w, int native_h,
                      helix_render_insets_t in) {
    return p.x >= in.left && p.y >= in.top && p.x + p.w <= native_w - in.right &&
           p.y + p.h <= native_h - in.bottom;
}

/// True when the placement's native rectangle is centred in the safe area, to a pixel.
bool centred_in_safe_area(const helix_render_placement_t& p, int native_w, int native_h,
                          helix_render_insets_t in) {
    const int left = p.x - in.left;
    const int right = (native_w - in.right) - (p.x + p.w);
    const int top = p.y - in.top;
    const int bottom = (native_h - in.bottom) - (p.y + p.h);
    return std::abs(left - right) <= 1 && std::abs(top - bottom) <= 1;
}
} // namespace

TEST_CASE("iOS canvas stays inside the safe area in both orientations", "[render_scale]") {
    // iPhone 16, 1179x2556 native at 460 dpi: Dynamic Island 59 pt and home indicator 34 pt
    // upright, 59 pt each side and 21 pt below turned, at 3 native pixels per point.
    const helix_render_insets_t upright{0, 177, 0, 102};
    const auto portrait = helix_render_safe_placement(1179, 2556, upright, 460.0f);
    CHECK(portrait.scale == 2.0f);
    CHECK(portrait.logical_w == 589);
    CHECK(portrait.logical_h == 1138);
    CHECK(inside_safe_area(portrait, 1179, 2556, upright));
    CHECK(centred_in_safe_area(portrait, 1179, 2556, upright));
    // The top inset is the larger, so the canvas sits lower than a centred one would.
    CHECK(portrait.y >= 177);

    const helix_render_insets_t turned{177, 0, 177, 63};
    const auto landscape = helix_render_safe_placement(2556, 1179, turned, 460.0f);
    CHECK(landscape.scale == 2.0f);
    CHECK(landscape.logical_w == 1101);
    CHECK(landscape.logical_h == 558);
    CHECK(inside_safe_area(landscape, 2556, 1179, turned));
    CHECK(centred_in_safe_area(landscape, 2556, 1179, turned));
}

TEST_CASE("iOS canvas fills the safe area at the render scale", "[render_scale]") {
    // 1.5x: an odd safe width leaves at most one native pixel unused.
    const helix_render_insets_t in{10, 20, 11, 30};
    const auto p = helix_render_safe_placement(1640, 2360, in, 240.0f);
    REQUIRE(p.scale == 1.5f);
    CHECK(inside_safe_area(p, 1640, 2360, in));
    CHECK(centred_in_safe_area(p, 1640, 2360, in));
    CHECK(1640 - 21 - p.w <= 1);
    CHECK(2360 - 50 - p.h <= 1);
}

TEST_CASE("iOS canvas is centred in the safe area's slack", "[render_scale]") {
    // At 4x a 6999x3999 safe area holds a 1749x999 canvas, 3 native pixels short each way.
    const helix_render_insets_t in{0, 1, 1, 0};
    const auto p = helix_render_safe_placement(7000, 4000, in, 0.0f);
    REQUIRE(p.scale == 4.0f);
    CHECK(inside_safe_area(p, 7000, 4000, in));
    CHECK(centred_in_safe_area(p, 7000, 4000, in));
}

TEST_CASE("iOS canvas keeps its scale when the device turns", "[render_scale]") {
    // 3000x1800 at 240 dpi reads 2 on its long side; its short side alone would read 1.5.
    const helix_render_insets_t none{0, 0, 0, 0};
    CHECK(helix_render_safe_placement(3000, 1800, none, 240.0f).scale == 2.0f);
    CHECK(helix_render_safe_placement(1800, 3000, none, 240.0f).scale == 2.0f);
}

TEST_CASE("iOS canvas ignores insets that leave no safe area", "[render_scale]") {
    const helix_render_insets_t all{600, 0, 600, 0};
    const auto p = helix_render_safe_placement(1179, 2556, all, 460.0f);
    CHECK(p.x == 0);
    CHECK(p.logical_w == 589);
}

TEST_CASE("Linux render scale: the environment, then the setting, then 1", "[render_scale]") {
    struct Row {
        const char* name;
        const char* env;
        int setting;
        float want;
    };
    const Row rows[] = {
        {"automatic", nullptr, 0, 1.0f},
        {"setting 150", nullptr, 150, 1.5f},
        {"setting 200", nullptr, 200, 2.0f},
        {"setting below 100", nullptr, 50, 1.0f},
        {"setting above 400", nullptr, 500, 1.0f},
        {"env percent wins", "150", 200, 1.5f},
        {"env factor wins", "1.5", 100, 1.5f},
        {"env factor 2", "2", 0, 2.0f},
        {"env garbage falls to the setting", "big", 150, 1.5f},
        {"env below 1 falls to the setting", "0.5", 150, 1.5f},
        {"env above 4 falls to automatic", "900", 0, 1.0f},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(helix::resolve_linux_render_scale(r.env, r.setting) == r.want);
    }
}

TEST_CASE("Render scale axis maps tile the native axis with no gap or overlap", "[render_scale]") {
    // Literal maps: 2 logical over 3 native, and the 1.5x Fire HD 10 axis.
    CHECK(helix::render_native_to_logical(0, 3, 2) == 0);
    CHECK(helix::render_native_to_logical(1, 3, 2) == 1);
    CHECK(helix::render_native_to_logical(2, 3, 2) == 1);
    CHECK(helix::render_native_to_logical(0, 1200, 800) == 0);
    CHECK(helix::render_native_to_logical(1, 1200, 800) == 1);
    CHECK(helix::render_native_to_logical(2, 1200, 800) == 1);
    CHECK(helix::render_native_to_logical(1199, 1200, 800) == 799);
    CHECK(helix::render_native_start(1, 800, 1200) == 1);
    CHECK(helix::render_native_start(2, 800, 1200) == 3);
    CHECK(helix::render_native_start(799, 800, 1200) == 1198);

    struct Axis {
        int logical;
        int native;
    };
    const Axis axes[] = {{800, 1200}, {1280, 1920}, {801, 1201}, {3, 7}, {5, 5}, {7, 10}, {1, 4}};
    for (const Axis& a : axes) {
        INFO(a.logical << " logical over " << a.native << " native");
        CHECK(helix::render_native_start(0, a.logical, a.native) == 0);
        CHECK(helix::render_native_start(a.logical, a.logical, a.native) == a.native);
        std::string bad;
        for (int l = 0; l < a.logical; ++l) {
            const int lo = helix::render_native_start(l, a.logical, a.native);
            const int hi = helix::render_native_start(l + 1, a.logical, a.native);
            if (hi <= lo)
                bad += " empty@" + std::to_string(l);
            for (int n = lo; n < hi; ++n) {
                if (helix::render_native_to_logical(n, a.native, a.logical) != l)
                    bad += " n" + std::to_string(n);
            }
        }
        CHECK(bad.empty());
    }
}

TEST_CASE("Render scale area rotation matches LVGL's rotated area", "[render_scale]") {
    // Panel 4 wide, 6 tall, unrotated; the area as LVGL hands it to a flush.
    struct Row {
        int turns;
        helix_render_rect_t in;
        helix_render_rect_t want;
    };
    const Row rows[] = {
        {0, {1, 0, 3, 1}, {1, 0, 3, 1}},
        {1, {1, 0, 3, 1}, {0, 2, 1, 4}},
        {2, {1, 0, 3, 1}, {0, 4, 2, 5}},
        {3, {1, 0, 3, 1}, {2, 1, 3, 3}},
    };
    for (const Row& r : rows) {
        INFO(r.turns * 90 << " degrees");
        helix_render_rect_t a = r.in;
        helix::render_rotate_area(&a, r.turns, 4, 6);
        CHECK(a.x1 == r.want.x1);
        CHECK(a.y1 == r.want.y1);
        CHECK(a.x2 == r.want.x2);
        CHECK(a.y2 == r.want.y2);
    }
}

namespace {

constexpr uint32_t kSentinel = 0xDEADBEEFu;

/// A display-space (rotated) frame of distinct pixels for a panel lw x lh.
struct Frame {
    int w;
    int h;
    std::vector<uint32_t> px;
};

Frame make_frame(int panel_w, int panel_h, int turns) {
    Frame f;
    f.w = (turns & 1) ? panel_h : panel_w;
    f.h = (turns & 1) ? panel_w : panel_h;
    f.px.resize(static_cast<size_t>(f.w * f.h));
    for (size_t i = 0; i < f.px.size(); ++i)
        f.px[i] = 0x01000000u + static_cast<uint32_t>(i);
    return f;
}

/// Blits display area [x1..x2]x[y1..y2] of @p f into @p dst (native_w x native_h).
helix_render_rect_t blit_area(const Frame& f, int x1, int y1, int x2, int y2, int turns,
                              int panel_w, int panel_h, int native_w, int native_h,
                              std::vector<uint32_t>& dst, bool swap_rb = false) {
    std::vector<int32_t> cols(static_cast<size_t>(native_w));
    helix_render_blit_t b{};
    b.src = reinterpret_cast<const uint8_t*>(f.px.data() + y1 * f.w + x1);
    b.src_stride = f.w * 4;
    b.area = {x1, y1, x2, y2};
    b.quarter_turns = turns;
    b.logical_w = panel_w;
    b.logical_h = panel_h;
    b.native_w = native_w;
    b.native_h = native_h;
    b.dst = reinterpret_cast<uint8_t*>(dst.data());
    b.dst_stride = native_w * 4;
    b.px_size = 4;
    b.swap_rb = swap_rb;
    b.col_scratch = cols.data();
    return helix_render_blit(&b);
}

std::vector<uint32_t> blit_whole(const Frame& f, int turns, int panel_w, int panel_h, int native_w,
                                 int native_h) {
    std::vector<uint32_t> dst(static_cast<size_t>(native_w * native_h), kSentinel);
    blit_area(f, 0, 0, f.w - 1, f.h - 1, turns, panel_w, panel_h, native_w, native_h, dst);
    return dst;
}

/// LVGL's own rotation of @p f into panel orientation, the copy the stock driver makes.
Frame lvgl_rotated(const Frame& f, int turns) {
    Frame out;
    out.w = (turns & 1) ? f.h : f.w;
    out.h = (turns & 1) ? f.w : f.h;
    if (turns == 0) {
        out.px = f.px; // lv_draw_rotate copies nothing for 0 degrees
        return out;
    }
    out.px.assign(static_cast<size_t>(out.w * out.h), 0);
    lv_draw_rotate(f.px.data(), out.px.data(), f.w, f.h, f.w * 4, out.w * 4,
                   static_cast<lv_display_rotation_t>(turns), LV_COLOR_FORMAT_ARGB8888);
    return out;
}

} // namespace

TEST_CASE("Render scale blit at 1x rotates exactly as LVGL does", "[render_scale]") {
    for (int turns = 0; turns < 4; ++turns) {
        INFO(turns * 90 << " degrees");
        const Frame f = make_frame(5, 3, turns);
        CHECK(blit_whole(f, turns, 5, 3, 5, 3) == lvgl_rotated(f, turns).px);
    }
}

TEST_CASE("Render scale blit upscales by nearest pixel centre", "[render_scale]") {
    // [A B; C D] over 3x3: native columns and rows show logical 0, 1, 1.
    Frame f{2, 2, {0xA, 0xB, 0xC, 0xD}};
    const std::vector<uint32_t> want = {0xA, 0xB, 0xB, 0xC, 0xD, 0xD, 0xC, 0xD, 0xD};
    CHECK(blit_whole(f, 0, 2, 2, 3, 3) == want);
}

TEST_CASE("Render scale blit rotates and upscales in one pass", "[render_scale]") {
    // Rotating then upscaling unrotated must give the single combined copy.
    for (int turns = 1; turns < 4; ++turns) {
        INFO(turns * 90 << " degrees");
        const Frame f = make_frame(5, 3, turns);
        const Frame panel = lvgl_rotated(f, turns);
        CHECK(blit_whole(f, turns, 5, 3, 8, 5) == blit_whole(panel, 0, 5, 3, 8, 5));
    }
}

TEST_CASE("Render scale partial flushes tile the panel with no seam", "[render_scale]") {
    const int panel_w = 7, panel_h = 5, native_w = 11, native_h = 8;
    for (int turns = 0; turns < 4; ++turns) {
        INFO(turns * 90 << " degrees");
        const Frame f = make_frame(panel_w, panel_h, turns);
        const int sx = 3, sy = 2; // odd split, display coordinates
        std::vector<uint32_t> dst(static_cast<size_t>(native_w * native_h), kSentinel);
        blit_area(f, 0, 0, sx - 1, sy - 1, turns, panel_w, panel_h, native_w, native_h, dst);
        blit_area(f, sx, 0, f.w - 1, sy - 1, turns, panel_w, panel_h, native_w, native_h, dst);
        blit_area(f, 0, sy, sx - 1, f.h - 1, turns, panel_w, panel_h, native_w, native_h, dst);
        blit_area(f, sx, sy, f.w - 1, f.h - 1, turns, panel_w, panel_h, native_w, native_h, dst);
        CHECK(dst == blit_whole(f, turns, panel_w, panel_h, native_w, native_h));
    }
}

TEST_CASE("Render scale blit writes only the native rectangle an area covers", "[render_scale]") {
    // One logical pixel (1, 0) of a 2x2 panel on 3x3 covers native columns 1-2, row 0.
    Frame f{2, 2, {0xA, 0xB, 0xC, 0xD}};
    std::vector<uint32_t> dst(9, kSentinel);
    const helix_render_rect_t r = blit_area(f, 1, 0, 1, 0, 0, 2, 2, 3, 3, dst);
    CHECK(r.x1 == 1);
    CHECK(r.x2 == 2);
    CHECK(r.y1 == 0);
    CHECK(r.y2 == 0);
    const std::vector<uint32_t> want = {kSentinel, 0xB,       0xB,       kSentinel, kSentinel,
                                        kSentinel, kSentinel, kSentinel, kSentinel};
    CHECK(dst == want);
}

TEST_CASE("Render scale blit swaps red and blue for a BGR framebuffer", "[render_scale]") {
    Frame f{1, 1, {0xFF112233u}};
    std::vector<uint32_t> dst(4, kSentinel);
    blit_area(f, 0, 0, 0, 0, 0, 1, 1, 2, 2, dst, true);
    CHECK(dst == std::vector<uint32_t>(4, 0xFF332211u));
}

TEST_CASE("A touch calibration moves between render scales by its offsets", "[render_scale]") {
    helix::TouchCalibration ad5m; // the AD5M factory fit, solved native
    ad5m.valid = true;
    ad5m.a = 1.174004f;
    ad5m.c = -79.064400f;
    ad5m.e = -1.455497f;
    ad5m.f = 570.492126f;

    const helix::TouchCalibration at150 = helix::calibration_at_scale(ad5m, 1.5f);
    CHECK(at150.a == ad5m.a);
    CHECK(at150.e == ad5m.e);
    CHECK(at150.c == Catch::Approx(-52.7096f));
    CHECK(at150.f == Catch::Approx(380.3281f));
    CHECK(at150.capture_scale == 1.5f);

    const helix::TouchCalibration back = helix::calibration_at_scale(at150, 1.0f);
    CHECK(back.c == Catch::Approx(ad5m.c));
    CHECK(back.f == Catch::Approx(ad5m.f));

    helix::TouchCalibration invalid = ad5m;
    invalid.valid = false;
    CHECK(helix::calibration_at_scale(invalid, 1.5f).f == ad5m.f);
}

TEST_CASE("Touch panel extent follows the display only when scaled", "[render_scale]") {
    // Unscaled, the wrapper keeps the size create_display() was asked for.
    CHECK(helix::touch_panel_extent(false, 1200, 1280) == 1280);
    CHECK(helix::touch_panel_extent(true, 800, 1200) == 800);
}
