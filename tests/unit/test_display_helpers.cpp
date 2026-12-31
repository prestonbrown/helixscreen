// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_icon.h"
#include "ui_utils.h"

#include "../../src/ui/theme/theme_manager_internal.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix-xml/src/xml/lv_xml_style.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_obj_draw_private.h" // lv_obj_get_ext_draw_size
#include "theme_manager.h"

#include <SDL.h>
#include <cstdint>
#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using helix_test::ScopedPointerIndev;

// Android answers a resume whose GL context did not outlive the pause with
// SDL_RENDER_DEVICE_RESET. The window has to show LVGL's frame again without
// LVGL drawing anything: on a static panel nothing else is coming.
// TEST_MIRROR_OK: drives the patched LVGL SDL driver, which has no header of ours.

namespace {

constexpr int kW = 64;
constexpr int kH = 48;

/// An SDL window on the software renderer, the one the dummy driver has. The
/// driver installs SDL's clock as LVGL's, so teardown puts the test clock back.
class SdlWindow {
  public:
    SdlWindow() : previous_(lv_display_get_default()) {
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
        // The driver times its event timer before it installs SDL's clock. On the test clock
        // that start can fall just ahead of SDL's, and pump() would find the timer not due.
        lv_tick_set_cb(SDL_GetTicks);
        display = lv_sdl_window_create(kW, kH);
    }
    ~SdlWindow() {
        if (display != nullptr) {
            lv_display_delete(display);
        }
        lv_sdl_quit();
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, nullptr); // SDL_ResetHint needs SDL 2.24
        lv_tick_set_cb(nullptr);
        lv_delay_set_cb(nullptr);
        lv_display_set_default(previous_);
    }
    SdlWindow(const SdlWindow&) = delete;
    SdlWindow& operator=(const SdlWindow&) = delete;

    [[nodiscard]] SDL_Renderer* renderer() const {
        return static_cast<SDL_Renderer*>(lv_sdl_window_get_renderer(display));
    }
    /// The middle pixel of what the window holds, as 0xRRGGBB.
    [[nodiscard]] uint32_t pixel() const {
        uint32_t px = 0;
        const SDL_Rect at = {kW / 2, kH / 2, 1, 1};
        REQUIRE(SDL_RenderReadPixels(renderer(), &at, SDL_PIXELFORMAT_ARGB8888, &px, 4) == 0);
        return px & 0xFFFFFFu;
    }
    /// Runs the driver's event timer (5 ms on SDL's clock).
    static void pump() {
        SDL_Delay(10);
        lv_timer_handler();
    }

    lv_display_t* display = nullptr;

  private:
    lv_display_t* previous_;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "SDL window: a lost render device shows the frame again",
                 "[display][sdl]") {
    SdlWindow window;
    REQUIRE(window.display != nullptr);
    lv_obj_t* screen = lv_display_get_screen_active(window.display);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0xC02040), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_refr_now(window.display);
    REQUIRE(window.pixel() == 0xC02040);

    // What a new device holds: nothing.
    SDL_SetRenderDrawColor(window.renderer(), 0, 0, 0, 255);
    SDL_RenderClear(window.renderer());
    SDL_RenderPresent(window.renderer());
    window.pump();
    REQUIRE(window.pixel() == 0x000000);

    SDL_Event lost = {};
    lost.type = SDL_RENDER_DEVICE_RESET;
    REQUIRE(SDL_PushEvent(&lost) == 1);
    window.pump();
    CHECK(window.pixel() == 0xC02040);

    // And later frames keep arriving through the new renderer.
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x2040C0), 0);
    lv_refr_now(window.display);
    CHECK(window.pixel() == 0x2040C0);
}

TEST_CASE_METHOD(LVGLTestFixture, "SDL window: a renderer that could not be remade is retried",
                 "[display][sdl]") {
    SdlWindow window;
    REQUIRE(window.display != nullptr);
    lv_obj_t* screen = lv_display_get_screen_active(window.display);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_refr_now(window.display);

    // With no driver named, the dummy video driver has no accelerated renderer.
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "");
    SDL_Event lost = {};
    lost.type = SDL_RENDER_DEVICE_RESET;
    REQUIRE(SDL_PushEvent(&lost) == 1);
    window.pump();
    REQUIRE(window.renderer() == nullptr);

    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x2040C0), 0);
    lv_refr_now(window.display);
    REQUIRE(window.renderer() != nullptr);
    CHECK(window.pixel() == 0x2040C0);
}

// helix::ui::reset_input_within, the input reset a toast's teardown runs.
//
// ToastManager::detach_from_input resets through it before the toast's objects
// are retired. Each case builds a toast's shape (a root with an action button
// inside it) and calls the helper as the teardown does, with pointer input from
// real indev reads.

namespace {

lv_point_t center_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    return {(area.x1 + area.x2) / 2, (area.y1 + area.y2) / 2};
}

/// A toast's shape in the bottom-right corner of its parent, clear of the top
/// left where a case holds a press elsewhere.
struct ToastShape {
    lv_obj_t* root = nullptr;
    lv_obj_t* action_btn = nullptr;
};

ToastShape make_toast(lv_obj_t* parent) {
    ToastShape toast;
    toast.root = lv_obj_create(parent);
    lv_obj_set_size(toast.root, 240, 100);
    lv_obj_align(toast.root, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_scrollable(toast.root, false);
    toast.action_btn = lv_button_create(toast.root);
    lv_obj_set_size(toast.action_btn, 60, 40);
    lv_obj_align(toast.action_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_update_layout(parent);
    return toast;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a toast's input reset clears a scroll throw still running inside it",
                 "[toast][indev][ui_utils]") {
    ScopedPointerIndev indev;
    const ToastShape toast = make_toast(test_screen());
    lv_obj_t* detail = lv_obj_create(toast.root);
    lv_obj_set_size(detail, 80, 60);
    lv_obj_align(detail, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t* content = lv_obj_create(detail);
    lv_obj_set_size(content, 60, 240);
    lv_obj_update_layout(test_screen());
    REQUIRE(lv_obj_get_scroll_bottom(detail) > 0);

    // A flick up inside the detail. The lift ends the press, and the throw it
    // starts keeps the detail as the pointer's scroll target with no press
    // target left to name the toast.
    const int step = static_cast<int>(indev.indev()->scroll_limit) + 5;
    lv_point_t p = center_of(detail);
    indev.press(p.x, p.y);
    for (int i = 0; i < 3; ++i) {
        p.y -= step;
        indev.move(p.x, p.y);
    }
    indev.release(p.x, p.y);
    REQUIRE(indev.indev()->pointer.act_obj == nullptr);
    REQUIRE(lv_indev_get_scroll_obj(indev.indev()) == detail);

    helix::ui::reset_input_within(toast.root);
    CHECK(lv_indev_get_scroll_obj(indev.indev()) == nullptr);
}

// A widget carrying transform_scale must render at the scaled size.
//
// Only the vg_lite and nanovg draw units read the per-draw-task matrix that
// LV_DRAW_TRANSFORM_USE_MATRIX routes transforms through; lv_draw_sw never
// does. Enabling that macro on a software-rendered build therefore sends every
// transformed widget down a path where it draws at its original size and is
// clipped by an inverse-scaled clip area instead — scaling up crops the widget
// and scaling down changes nothing, with no warning on either side.
//
// The guard is behavioural rather than a check on the macro, so it also holds
// if a future draw unit reaches the same outcome by a different route.

namespace {

// Count pixels whose alpha is non-zero in an ARGB8888 snapshot of `obj`.
int count_rendered_pixels(lv_obj_t* obj) {
    lv_draw_buf_t* snap = lv_snapshot_take(obj, LV_COLOR_FORMAT_ARGB8888);
    if (!snap)
        return -1;
    int count = 0;
    const uint8_t* data = snap->data;
    const uint32_t w = snap->header.w;
    const uint32_t h = snap->header.h;
    const uint32_t stride = snap->header.stride ? snap->header.stride : w * 4;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = data + y * stride;
        for (uint32_t x = 0; x < w; ++x) {
            if (row[x * 4 + 3] != 0)
                count++;
        }
    }
    lv_draw_buf_destroy(snap);
    return count;
}

// An icon built the way the shipped widget builds one, so the test scales the
// same thing the nav bar scales.
lv_obj_t* nav_style_icon(lv_obj_t* parent) {
    lv_obj_t* icon = lv_label_create(parent);
    helix::ui::icon::set_size(icon, "md");
    helix::ui::icon::set_source(icon, "settings");
    helix::ui::icon::set_color(icon, lv_color_hex(0xFF0000), LV_OPA_COVER);
    lv_obj_center(icon);
    return icon;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "transform_scale changes what a widget renders",
                 "[lvgl][transform][render]") {
    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(parent);
    lv_obj_set_size(parent, 200, 200);
    lv_obj_center(parent);

    lv_obj_t* square = nav_style_icon(parent);
    lv_obj_update_layout(parent);
    lv_refr_now(nullptr);

    const int unscaled = count_rendered_pixels(parent);
    REQUIRE(unscaled > 0);

    lv_obj_set_style_transform_pivot_x(square, LV_PCT(50), LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(square, LV_PCT(50), LV_PART_MAIN);
    lv_obj_set_style_transform_scale_x(square, 512, LV_PART_MAIN);
    lv_obj_set_style_transform_scale_y(square, 512, LV_PART_MAIN);
    lv_refr_now(nullptr);

    // 2x on both axes is 4x the area. Allow slack for edge sampling, but require a clear
    // majority of the growth so a no-op cannot pass.
    REQUIRE(count_rendered_pixels(parent) > unscaled * 3);

    lv_obj_delete(parent);
}

// A property added to a style already on a widget reaches that widget.
//
// With LV_OBJ_STYLE_CACHE each widget keeps two masks of which properties its
// styles can hold (one for MAIN, one for every other part), and a lookup skips a
// property the mask lacks. Adding a property to a style that is already attached
// leaves the mask stale until lv_obj_report_style_change() rebuilds it, so the
// widget silently reads the default. Each mask case below adds a property in a
// mask group nothing else on the widget sets, so only a rebuilt mask can find it.
//
// A report also recomputes what a widget derives from its styles once (its extra
// draw area, its layout), which a plain property read never refreshes.

static_assert(LV_OBJ_STYLE_CACHE, "these cases exercise the style cache; lv_conf.h turns it off");

namespace {

/// A widget carrying no theme or local style, so only the styles a case adds set its masks.
lv_obj_t* bare_widget(lv_obj_t* parent) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    return obj;
}

bool style_has(const lv_style_t* style, lv_style_prop_t prop) {
    lv_style_value_t v;
    return lv_style_get_prop(style, prop, &v) == LV_STYLE_RES_FOUND;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "style cache: a theme rebuild that adds a property reaches widgets wearing it",
                 "[style_cache][theme-manager]") {
    auto& tm = ThemeManager::instance();
    tm.init();
    tm.set_glass(false);
    // shadow_width 0: the Card style holds no shadow until glass adds one.
    ThemePalette flat{};
    flat.shadow_width = 0;
    tm.set_palettes(flat, flat);

    lv_style_t* card = tm.get_style(StyleRole::Card);
    REQUIRE_FALSE(style_has(card, LV_STYLE_SHADOW_OFFSET_Y));

    lv_obj_t* obj = bare_widget(test_screen());
    lv_obj_add_style(obj, card, LV_PART_MAIN);
    REQUIRE(lv_obj_get_style_shadow_offset_y(obj, LV_PART_MAIN) == 0);

    tm.set_glass(true);
    REQUIRE(style_has(card, LV_STYLE_SHADOW_OFFSET_Y));

    CHECK(lv_obj_get_style_shadow_offset_y(obj, LV_PART_MAIN) == 4); // kGlassSurfaceShadow

    lv_obj_delete(obj);
    tm.set_glass(false);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "style cache: extending a registered XML style reaches widgets wearing it",
                 "[style_cache][xml]") {
    REQUIRE(lv_xml_register_component_from_data("globals", R"(<component><styles>
                    <style name="style_cache_probe" bg_opa="255"/>
                </styles></component>)") == LV_RESULT_OK);
    lv_xml_style_t* probe =
        lv_xml_get_style_by_name(lv_xml_component_get_scope("globals"), "style_cache_probe");
    REQUIRE(probe != nullptr);
    // A second run in one process finds the property left by the first.
    lv_style_remove_prop(&probe->style, LV_STYLE_MARGIN_RIGHT);

    lv_obj_t* obj = bare_widget(test_screen());
    lv_obj_add_style(obj, &probe->style, LV_PART_MAIN);
    REQUIRE(lv_obj_get_style_margin_right(obj, LV_PART_MAIN) == 0);

    // The same name again extends the style in place rather than creating a new one.
    REQUIRE(lv_xml_register_component_from_data("globals", R"(<component><styles>
                    <style name="style_cache_probe" margin_right="5"/>
                </styles></component>)") == LV_RESULT_OK);
    REQUIRE(lv_xml_get_style_by_name(lv_xml_component_get_scope("globals"), "style_cache_probe") ==
            probe);

    CHECK(lv_obj_get_style_margin_right(obj, LV_PART_MAIN) == 5);

    lv_obj_delete(obj);
}

namespace {

/// Sets the applied theme's knob shadow depth.
void set_shadow_intensity(int intensity) {
    helix::ThemeData theme = helix::active_theme();
    theme.properties.shadow_intensity = intensity;
    helix::set_active_theme(theme);
}

/// Puts the knob shadow depth back and reapplies it, so later cases see the fixture's theme.
struct RestoreShadowIntensity {
    int saved = helix::active_theme().properties.shadow_intensity;
    ~RestoreShadowIntensity() {
        set_shadow_intensity(saved);
        helix::theme::detail::theme_update_colors(helix::theme::detail::runtime().dark);
    }
};

} // namespace
