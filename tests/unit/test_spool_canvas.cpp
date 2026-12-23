// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_spool_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "board_identity.h"
#include "filament_tube_stroker.h"
#include "lvgl/src/core/lv_obj_draw_private.h"
#include "spool_spin.h"
#include "spool_vents.h"
#include "src/ui/filament/ui_spool_canvas_internal.h"

#include <cstdlib>
#include <cstring>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using namespace helix::ui;

// The current-spool highlight: an accent glow grown from the spool's own
// silhouette. Pixels are read straight from the canvas draw buffer; a "glow
// pixel" is one the highlighted render paints where the plain render is
// transparent.

namespace {

constexpr int32_t kSmallSpool = 60;

struct Pixels {
    int32_t w = 0;
    int32_t h = 0;
    std::vector<lv_color32_t> px;
    const lv_color32_t& at(int32_t x, int32_t y) const {
        return px[y * w + x];
    }
};

/// A canvas's draw buffer, or the draw buffer an image (the glow layer) shows.
const lv_draw_buf_t* buf_of(lv_obj_t* obj) {
    if (lv_obj_check_type(obj, &lv_canvas_class))
        return lv_canvas_get_draw_buf(obj);
    return static_cast<const lv_draw_buf_t*>(lv_image_get_src(obj));
}

Pixels snapshot(lv_obj_t* canvas) {
    const lv_draw_buf_t* buf = buf_of(canvas);
    REQUIRE(buf != nullptr);
    Pixels p;
    p.w = buf->header.w;
    p.h = buf->header.h;
    p.px.resize(static_cast<size_t>(p.w * p.h));
    for (int32_t y = 0; y < p.h; y++) {
        const auto* row = reinterpret_cast<const lv_color32_t*>(buf->data + y * buf->header.stride);
        for (int32_t x = 0; x < p.w; x++)
            p.px[y * p.w + x] = row[x];
    }
    return p;
}

bool same(const Pixels& a, const Pixels& b) {
    if (a.w != b.w || a.h != b.h)
        return false;
    for (size_t i = 0; i < a.px.size(); i++) {
        const auto &p = a.px[i], &q = b.px[i];
        if (p.red != q.red || p.green != q.green || p.blue != q.blue || p.alpha != q.alpha)
            return false;
    }
    return true;
}

/// Chebyshev distance from every glow pixel to the plain silhouette, with the
/// plain render sitting @p m px in from the highlighted buffer's corner.
struct GlowReach {
    int count = 0;
    int max_dist = 0;
    lv_color32_t farthest{};
};

GlowReach glow_reach(const Pixels& plain, const Pixels& lit, int32_t m) {
    std::vector<std::pair<int32_t, int32_t>> solid;
    for (int32_t y = 0; y < plain.h; y++)
        for (int32_t x = 0; x < plain.w; x++)
            if (plain.at(x, y).alpha > 0)
                solid.emplace_back(x + m, y + m);
    REQUIRE_FALSE(solid.empty());

    GlowReach r;
    for (int32_t y = 0; y < lit.h; y++) {
        for (int32_t x = 0; x < lit.w; x++) {
            const int32_t px = x - m, py = y - m;
            const bool inside = px >= 0 && py >= 0 && px < plain.w && py < plain.h;
            if ((inside && plain.at(px, py).alpha > 0) || lit.at(x, y).alpha == 0)
                continue;
            int best = 1 << 30;
            for (auto [sx, sy] : solid)
                best = std::min(best, std::max(std::abs(sx - x), std::abs(sy - y)));
            r.count++;
            if (best > r.max_dist) {
                r.max_dist = best;
                r.farthest = lit.at(x, y);
            }
        }
    }
    return r;
}

lv_obj_t* make_canvas(lv_obj_t* parent) {
    ui_spool_canvas_invalidate_cache();
    lv_obj_t* c = ui_spool_canvas_create(parent, kSmallSpool);
    REQUIRE(c != nullptr);
    ui_spool_canvas_set_color(c, lv_color_hex(0xDE5923));
    ui_spool_canvas_set_fill_level(c, 0.8f);
    return c;
}

} // namespace

/// The glow layer for @p c, painted; its buffer sits @p m px outside the spool.
lv_obj_t* make_glow(lv_obj_t* c, bool simple, int32_t* m) {
    lv_obj_t* g = helix::ui::spool_glow_create(lv_obj_get_parent(c));
    REQUIRE(g != nullptr);
    helix::ui::spool_glow_paint(g, c, kSmallSpool, helix::ui::tube_accent(), simple);
    const Pixels px = snapshot(g);
    REQUIRE(px.w == px.h);
    REQUIRE(px.w >= kSmallSpool);
    REQUIRE((px.w - kSmallSpool) % 2 == 0);
    *m = (px.w - kSmallSpool) / 2;
    return g;
}

TEST_CASE_METHOD(LVGLUITestFixture, "spool_canvas: glow follows the shape, not the color",
                 "[spool_canvas][highlight]") {
    for (bool simple : {true, false}) {
        CAPTURE(simple);
        lv_obj_t* c = make_canvas(test_screen());
        int32_t m = 0;
        lv_obj_t* g = make_glow(c, simple, &m);
        // A full wind stands proud of the notch between the flanges, so its halo differs.
        ui_spool_canvas_set_fill_level(c, 1.0f);
        helix::ui::spool_glow_paint(g, c, kSmallSpool, helix::ui::tube_accent(), simple);
        const Pixels full = snapshot(g);

        // A new color is the same silhouette: same glow.
        ui_spool_canvas_set_color(c, lv_color_hex(0x2BD3D1));
        helix::ui::spool_glow_paint(g, c, kSmallSpool, helix::ui::tube_accent(), simple);
        CHECK(same(full, snapshot(g)));

        // A thinner wind is a different silhouette. The 2px outline closes
        // the notch between the flanges either way, so only the halo shows it.
        ui_spool_canvas_set_fill_level(c, 0.1f);
        helix::ui::spool_glow_paint(g, c, kSmallSpool, helix::ui::tube_accent(), simple);
        if (!simple)
            CHECK_FALSE(same(full, snapshot(g)));

        // Back to full: the cached glow, identical.
        ui_spool_canvas_set_fill_level(c, 1.0f);
        helix::ui::spool_glow_paint(g, c, kSmallSpool, helix::ui::tube_accent(), simple);
        CHECK(same(full, snapshot(g)));

        lv_obj_delete(g);
        lv_obj_delete(c);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "spool_canvas: layers with one shape share one glow image",
                 "[spool_canvas][highlight]") {
    lv_obj_t* c = make_canvas(test_screen());
    int32_t m = 0;
    lv_obj_t* a = make_glow(c, /*simple=*/false, &m);
    lv_obj_t* b = make_glow(c, /*simple=*/false, &m);
    CHECK(buf_of(a) == buf_of(b));

    helix::ui::spool_glow_clear(a);
    CHECK(lv_image_get_src(a) == nullptr);
    CHECK(lv_obj_get_ext_draw_size(a) == 0);
    CHECK(buf_of(b) != nullptr); // the other layer keeps its reference

    lv_obj_delete(a);
    lv_obj_delete(b);
    lv_obj_delete(c);
}

TEST_CASE_METHOD(LVGLUITestFixture, "spool_canvas: no glow before the spool has rendered",
                 "[spool_canvas][highlight]") {
    lv_obj_t* c = make_canvas(test_screen());
    const Pixels plain = snapshot(c);
    // Invalidation leaves the spool unrendered with its old pixels in place.
    ui_spool_canvas_invalidate_cache();

    lv_obj_t* g = helix::ui::spool_glow_create(test_screen());
    helix::ui::spool_glow_paint(g, c, kSmallSpool, helix::ui::tube_accent(), /*simple=*/false);
    CHECK(lv_image_get_src(g) == nullptr);

    // The first render paints the bound glow.
    ui_spool_canvas_redraw(c);
    REQUIRE(lv_image_get_src(g) != nullptr);
    const Pixels lit = snapshot(g);
    const int32_t m = (lit.w - kSmallSpool) / 2;
    const GlowReach r = glow_reach(plain, lit, m);
    CHECK(r.max_dist > 3);
    CHECK(r.max_dist <= m);

    lv_obj_delete(g);
    lv_obj_delete(c);
}

// The spool render cache is bounded by bytes, not entries: where spools never
// turn it keeps only a few still renders, and where they turn it keeps a full
// turn of a large tray spool.

namespace {

constexpr int32_t kTraySpool = 96; // the largest spool the 800x480 tray draws
constexpr size_t kTraySpoolBytes = kTraySpool * kTraySpool * 4;

struct BoardOverride {
    explicit BoardOverride(helix::board::Board b) {
        helix::board::set_current_override(b);
        ui_spool_canvas_invalidate_cache();
    }
    ~BoardOverride() {
        helix::board::set_current_override(std::nullopt);
        ui_spool_canvas_invalidate_cache();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "spool_canvas cache: where spools turn, a large tray spool's whole turn stays",
                 "[spool_canvas][spool_cache]") {
    BoardOverride generic(helix::board::Board::Generic);
    if (helix::ui::reduced_effects())
        SKIP("this host has the memory of a constrained board");

    const int phases = helix::ui::spool_vent_phase_count(helix::ui::spool_vent_detail(kTraySpool));
    REQUIRE(phases == 24);

    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), kTraySpool);
    REQUIRE(canvas != nullptr);
    ui_spool_canvas_set_color(canvas, lv_color_hex(0xD02020));
    auto* data = helix::ui::spool_canvas_data(canvas);
    REQUIRE(data != nullptr);
    ui_spool_canvas_invalidate_cache();

    for (int phase = 0; phase < phases; ++phase) {
        data->vent_phase = phase;
        REQUIRE(helix::ui::redraw_spool_pixels(data));
    }
    CHECK(helix::ui::spool_render_cache_bytes() == phases * kTraySpoolBytes);
}

// The spool illustration paints its filament the way every swatch does: the
// multi-colour split across the wound body and the finish's texture on it.
// Pixels are read straight from the canvas draw buffer.

namespace {

constexpr int32_t kFilamentSpool = 64;

lv_color32_t px(lv_obj_t* canvas, int32_t x, int32_t y) {
    const lv_draw_buf_t* buf = lv_canvas_get_draw_buf(canvas);
    if (buf == nullptr) {
        FAIL("canvas has no draw buffer");
    }
    return reinterpret_cast<const lv_color32_t*>(buf->data + y * buf->header.stride)[x];
}

int brightness(lv_color32_t c) {
    return c.red + c.green + c.blue;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "spool_canvas: a multi-colour filament splits across the body",
                 "[spool_canvas][swatch]") {
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), kFilamentSpool);
    REQUIRE(canvas != nullptr);

    // A plain render first, so the split render must not come back from the cache.
    helix::ui::spool_canvas_set_filament(canvas, 0xFF0000, "", helix::ui::SwatchFinish::Plain);
    const lv_color32_t upper = px(canvas, 24, 15);
    const lv_color32_t lower = px(canvas, 24, 50);
    CHECK(upper.red > upper.blue);
    CHECK(lower.red > lower.blue);

    helix::ui::spool_canvas_set_filament(canvas, 0xFF0000, "#FF0000,#0000FF",
                                         helix::ui::SwatchFinish::Plain);
    // A dual-colour strand winds as thin stripes that alternate along the axis.
    // 0 = neither, 1 = red, 2 = blue.
    auto strand_of = [&](int32_t x, int32_t y) {
        const lv_color32_t c = px(canvas, x, y);
        return c.red > c.blue + 40 ? 1 : (c.blue > c.red + 40 ? 2 : 0);
    };
    int switches = 0;
    int last = 0;
    for (int32_t x = 6; x < kFilamentSpool - 6; ++x) {
        const int strand = strand_of(x, 32);
        if (strand != 0 && last != 0 && strand != last)
            ++switches;
        if (strand != 0)
            last = strand;
    }
    CHECK(switches >= 6);

    // A plain colour clears the split again.
    ui_spool_canvas_set_color(canvas, lv_color_hex(0xFF0000));
    const lv_color32_t again = px(canvas, 24, 50);
    CHECK(again.red > again.blue);
}

TEST_CASE_METHOD(LVGLUITestFixture, "spool_canvas: silk lights the body, matte mutes it",
                 "[spool_canvas][swatch]") {
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), kFilamentSpool);
    REQUIRE(canvas != nullptr);

    helix::ui::spool_canvas_set_filament(canvas, 0x2060C0, "", helix::ui::SwatchFinish::Plain);
    const lv_color32_t plain = px(canvas, 26, 33);
    const lv_color32_t plain_top = px(canvas, 26, 17);

    helix::ui::spool_canvas_set_filament(canvas, 0x2060C0, "", helix::ui::SwatchFinish::Silk);
    CHECK(brightness(px(canvas, 26, 33)) > brightness(plain) + 30);
    // The sheen spans the whole body, not a band across its middle.
    CHECK(brightness(px(canvas, 26, 17)) > brightness(plain_top) + 12);

    helix::ui::spool_canvas_set_filament(canvas, 0x2060C0, "", helix::ui::SwatchFinish::Matte);
    const lv_color32_t matte = px(canvas, 26, 33);
    CHECK(matte.blue - matte.red < plain.blue - plain.red);
}

// Both flanges are vented: the front's slots show the filament wound behind them,
// or the dark inside of an empty spool, and a spool too small to read them keeps
// solid flanges. Pixels are read straight from the canvas buffer.

namespace {

bool reddish(lv_color32_t c) {
    return c.red > c.green + 40 && c.red > c.blue + 40;
}

bool grey(lv_color32_t c) {
    return std::abs(c.red - c.green) < 12 && std::abs(c.green - c.blue) < 12;
}

// An 80 px spool draws slots but no dots. Its front flange is centred at
// x = 51, y = 40 and its back flange at x = 29; the top slot's centre is
// 0.25 * 80 = 20 px above that, and 4 px right of it is solid flange.
constexpr int32_t kSpool = 80;

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "spool_canvas: a small spool keeps a solid flange",
                 "[spool_canvas][spool_vents]") {
    // 28 px: the front flange is centred at (18, 14), its top slot 7 px above.
    REQUIRE(helix::ui::spool_vent_detail(28) == helix::ui::SpoolVentDetail::None);
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), 28);
    REQUIRE(canvas != nullptr);
    ui_spool_canvas_set_fill_level(canvas, 1.0f);
    ui_spool_canvas_set_color(canvas, lv_color_hex(0xD02020));

    CHECK(grey(px(canvas, 18, 7)));
}

// The front view looks at the spool face-on, scaled so its flange fills the
// canvas: an 80 px spool's flange has radius 39 and the vent geometry's size
// is 39 / 0.42. The top slot's centre is near (40, 17), (67, 40) is flange
// between the 0 degree neighbours, (19, 28) the upper-left slot and (60, 51)
// the lower-right one.
namespace {
constexpr int32_t kFrontSlotX = 40;
constexpr int32_t kFrontSlotY = 17;
constexpr int32_t kFrontWebX = 67;
constexpr int32_t kFrontWebY = 40;

lv_obj_t* front_spool(lv_obj_t* parent, float fill) {
    lv_obj_t* canvas = ui_spool_canvas_create(parent, kSpool);
    REQUIRE(canvas != nullptr);
    helix::ui::spool_canvas_set_view(canvas, helix::ui::SpoolView::Front);
    REQUIRE(helix::ui::spool_canvas_get_view(canvas) == helix::ui::SpoolView::Front);
    ui_spool_canvas_set_fill_level(canvas, fill);
    return canvas;
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "spool_canvas: the front view smokes the flange over the filament",
                 "[spool_canvas][spool_vents]") {
    // A side render of the same size, color and fill is cached first and must not
    // be served to the front view.
    lv_obj_t* side = ui_spool_canvas_create(test_screen(), kSpool);
    REQUIRE(side != nullptr);
    ui_spool_canvas_set_fill_level(side, 1.0f);
    ui_spool_canvas_set_color(side, lv_color_hex(0xD02020));
    CHECK(grey(px(side, kFrontWebX, kFrontWebY))); // solid flange from the side

    lv_obj_t* canvas = front_spool(test_screen(), 1.0f);
    ui_spool_canvas_set_color(canvas, lv_color_hex(0xD02020));
    const lv_color32_t slot = px(canvas, kFrontSlotX, kFrontSlotY);
    const lv_color32_t smoke = px(canvas, kFrontWebX, kFrontWebY);
    CHECK(reddish(slot));
    CHECK(smoke.red > smoke.green + 15); // the filament reads through the smoke
    CHECK(slot.red > smoke.red);         // and reads clearest through a slot

    // The slots go dark past the filament.
    ui_spool_canvas_set_fill_level(canvas, 0.1f);
    CHECK(grey(px(canvas, kFrontSlotX, kFrontSlotY)));

    ui_spool_canvas_set_fill_level(canvas, 1.0f);
    helix::ui::spool_canvas_set_filament(canvas, 0xFF0000, "#FF0000,#0000FF",
                                         helix::ui::SwatchFinish::Plain);
    const lv_color32_t upper_left = px(canvas, 19, 28);
    const lv_color32_t lower_right = px(canvas, 60, 51);
    CHECK(upper_left.red > upper_left.blue + 40);
    CHECK(lower_right.blue > lower_right.red + 40);
}

// Which way a lane's spool turns and how fast is decided from plain inputs; a
// spool canvas shows that rotation by stepping its vents through phases.

namespace {

SpoolSpinInput printing_lane(int lane) {
    SpoolSpinInput in;
    in.lane = lane;
    in.current_slot = lane;
    in.printing = true;
    in.lane_active_loaded = true;
    in.animations_enabled = true;
    return in;
}

SpoolSpinInput moving(int lane, int current, int target, AmsAction action) {
    SpoolSpinInput in;
    in.lane = lane;
    in.current_slot = current;
    in.target_slot = target;
    in.action = action;
    in.animations_enabled = true;
    return in;
}

} // namespace

TEST_CASE("spool spin: which lane turns, which way", "[spool_spin][ace_motion]") {
    const SpoolSpin feed{1, 73};
    const SpoolSpin load{1, spool_spin_step_ms(kSpoolSpinLoadFeedMmS)};
    const SpoolSpin unload{-1, load.step_ms};
    const SpoolSpin still{};
    using Motion = helix::LaneMotion;
    const auto with_motion = [](SpoolSpinInput in, Motion motion) {
        in.motion_lane = 3;
        in.motion = motion;
        return in;
    };
    auto unloaded = printing_lane(2);
    unloaded.lane_active_loaded = false;
    auto paused = printing_lane(2);
    paused.printing = false;
    auto heating = printing_lane(2);
    heating.action = AmsAction::HEATING;
    auto load_in_print = moving(3, 1, 3, AmsAction::LOADING);
    load_in_print.printing = true;
    load_in_print.lane_active_loaded = true;
    const auto eject = [&](int lane) {
        auto in = with_motion(moving(lane, 0, -1, AmsAction::UNLOADING), Motion::TowardUnit);
        in.hidden_operation = true;
        return in;
    };
    auto anims_off = moving(0, 0, -1, AmsAction::LOADING);
    anims_off.animations_enabled = false;
    auto slow_board = printing_lane(0);
    slow_board.reduced_effects = true;

    struct Row {
        const char* what;
        SpoolSpinInput in;
        SpoolSpin want;
    };
    const Row rows[] = {
        {"the printing lane", printing_lane(2), feed},
        {"a lane not loaded", unloaded, still},
        {"not printing", paused, still},
        // Mid-print toolchange work stops the extruder for the print's own lane.
        {"heating mid-print", heating, still},
        {"loading the target", moving(3, 1, 3, AmsAction::LOADING), load},
        {"loading another lane", moving(1, 1, 3, AmsAction::LOADING), still},
        {"a load with no target is the current lane's", moving(1, 1, -1, AmsAction::LOADING), load},
        {"and no other's", moving(2, 1, -1, AmsAction::LOADING), still},
        {"unloading the current lane", moving(1, 1, 3, AmsAction::UNLOADING), unload},
        {"unloading, the target lane", moving(3, 1, 3, AmsAction::UNLOADING), still},
        {"a load wins over the print's slow turn", load_in_print, load},
        {"staged while idle", with_motion(moving(3, 0, -1, AmsAction::IDLE), Motion::TowardHub),
         load},
        {"not the staged lane", with_motion(moving(0, 0, -1, AmsAction::IDLE), Motion::TowardHub),
         still},
        // An eject reads as an unload, but the ejected lane winds back, not the loaded one.
        {"the ejected lane", eject(3), unload},
        {"the loaded lane during an eject", eject(0), still},
        {"lane 1 loading as 3 stages",
         with_motion(moving(1, 0, 1, AmsAction::LOADING), Motion::TowardHub), load},
        {"lane 3 staging as 1 loads",
         with_motion(moving(3, 0, 1, AmsAction::LOADING), Motion::TowardHub), load},
        {"a printing lane while another stages", with_motion(printing_lane(1), Motion::TowardHub),
         feed},
        {"idle", moving(1, 1, 1, AmsAction::IDLE), still},
        {"selecting", moving(1, 1, 1, AmsAction::SELECTING), still},
        {"heating", moving(1, 1, 1, AmsAction::HEATING), still},
        {"cutting", moving(1, 1, 1, AmsAction::CUTTING), still},
        {"purging", moving(1, 1, 1, AmsAction::PURGING), still},
        {"error", moving(1, 1, 1, AmsAction::ERROR), still},
        {"animations off", anims_off, still},
        {"a slow board", slow_board, still},
    };
    for (const Row& r : rows) {
        INFO(r.what);
        CHECK(decide_spool_spin(r.in) == r.want);
    }
}

namespace {

std::vector<uint8_t> buffer_of(lv_obj_t* canvas) {
    const lv_draw_buf_t* buf = lv_canvas_get_draw_buf(canvas);
    REQUIRE(buf != nullptr);
    return {buf->data, buf->data + buf->data_size};
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "spool canvas: a spin moves the vents, stopping holds them",
                 "[spool_spin][ui]") {
    lv_obj_t* canvas = ui_spool_canvas_create(test_screen(), 64);
    REQUIRE(canvas != nullptr);
    ui_spool_canvas_set_color(canvas, lv_color_hex(0xCC2020));
    lv_obj_update_layout(canvas);
    process_lvgl(10);
    const auto rest = buffer_of(canvas);

    spool_canvas_set_spin(canvas, SpoolSpin{1, 40});
    process_lvgl(200);
    const auto moved = buffer_of(canvas);
    const bool same = moved == rest;
    CHECK_FALSE(same);

    spool_canvas_set_spin(canvas, SpoolSpin{});
    const auto stopped = buffer_of(canvas);
    process_lvgl(200);
    const bool held = buffer_of(canvas) == stopped;
    CHECK(held);

    // A running spin dies with its widget; the next ticks must find nothing to run.
    spool_canvas_set_spin(canvas, SpoolSpin{-1, 40});
    lv_obj_delete(canvas);
    process_lvgl(200);
}
