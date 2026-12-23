// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_swatch.h"

#include "../lvgl_test_fixture.h"
#include "glass_painter.h"
#include "glass_shading.h"
#include "lvgl/src/themes/lv_theme_private.h" // lv_theme_t fields: a test theme by value
#include "theme_manager.h"

#include <initializer_list>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::glass_family_of;
using helix::ui::glass_mark;
using helix::ui::GlassFamily;

namespace {

bool same(lv_color_t a, lv_color_t b) {
    return a.red == b.red && a.green == b.green && a.blue == b.blue;
}

lv_style_t* role(StyleRole r) {
    return ThemeManager::instance().get_style(r);
}

/// The object's pixels as LVGL renders them now.
std::vector<uint8_t> snapshot(lv_obj_t* obj) {
    lv_draw_buf_t* snap = lv_snapshot_take(obj, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    std::vector<uint8_t> px(snap->data, snap->data + snap->header.stride * snap->header.h);
    lv_draw_buf_destroy(snap);
    return px;
}

/// A named comparison, so a failure prints a bool rather than every pixel.
bool same_pixels(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    return a == b;
}

lv_obj_t* make_card(lv_obj_t* parent) {
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_add_style(card, role(StyleRole::Card), LV_PART_MAIN);
    lv_obj_set_size(card, 200, 120);
    lv_obj_update_layout(card);
    return card;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "glass: each widget part is raised, surface, recessed or flat",
                 "[glass][button_style]") {
    // The flat variants are flat through their configured bg_opa, which init() writes.
    ThemeManager::instance().init();
    auto styled = [](lv_obj_t* obj, std::initializer_list<StyleRole> roles) {
        for (StyleRole r : roles) {
            lv_obj_add_style(obj, role(r), LV_PART_MAIN);
        }
        return obj;
    };
    auto button = [&](std::initializer_list<StyleRole> roles) {
        return styled(lv_button_create(test_screen()), roles);
    };
    auto check = [](const char* name, lv_obj_t* obj, lv_part_t part, GlassFamily family) {
        INFO(name << " part " << static_cast<unsigned>(part));
        CHECK(glass_family_of(obj, part) == family);
    };
    constexpr auto kRaised = GlassFamily::Raised;
    constexpr auto kSurface = GlassFamily::Surface;
    constexpr auto kRecessed = GlassFamily::Recessed;
    constexpr auto kNone = GlassFamily::None;

    check("primary button", button({StyleRole::ButtonPrimary}), LV_PART_MAIN, kRaised);
    check("default button", button({StyleRole::Button}), LV_PART_MAIN, kRaised);
    check("ghost button", button({StyleRole::ButtonGhost}), LV_PART_MAIN, kNone);
    check("outline button", button({StyleRole::ButtonOutline}), LV_PART_MAIN, kNone);
    check("transparent button", button({StyleRole::ButtonTransparent}), LV_PART_MAIN, kNone);
    for (StyleRole flat : {StyleRole::ButtonGhost, StyleRole::ButtonOutline}) {
        lv_obj_t* filled = button({StyleRole::Button, flat});
        lv_obj_set_style_bg_opa(filled, LV_OPA_COVER, LV_PART_MAIN);
        check("flat variant given its own fill", filled, LV_PART_MAIN, kRaised);
    }
    // A transparent button's opaque fill is a pre-blend standing in for translucency.
    check("transparent over default", button({StyleRole::Button, StyleRole::ButtonTransparent}),
          LV_PART_MAIN, kNone);

    auto plain = [&] { return lv_obj_create(test_screen()); };
    check("card", styled(plain(), {StyleRole::Card}), LV_PART_MAIN, kSurface);
    check("dialog", styled(plain(), {StyleRole::Dialog}), LV_PART_MAIN, kSurface);
    check("plain object", plain(), LV_PART_MAIN, kNone);
    lv_obj_t* toggled = styled(plain(), {StyleRole::Card});
    lv_obj_style_set_disabled(toggled, role(StyleRole::Card), LV_PART_MAIN, true);
    check("card style toggled off", toggled, LV_PART_MAIN, kNone);

    // A marker wins over the styles.
    lv_obj_t* marked = button({StyleRole::ButtonPrimary});
    glass_mark(marked, kNone);
    check("marked flat", marked, LV_PART_MAIN, kNone);
    lv_obj_t* sunk = plain();
    glass_mark(sunk, kRecessed);
    check("marked recessed", sunk, LV_PART_MAIN, kRecessed);

    for (lv_obj_t* control : {lv_switch_create(test_screen()), lv_slider_create(test_screen()),
                              lv_arc_create(test_screen()), lv_bar_create(test_screen())}) {
        check("control track", control, LV_PART_MAIN, kRecessed);
        check("control indicator", control, LV_PART_INDICATOR, kRaised);
        check("control knob", control, LV_PART_KNOB, kRaised);
        check("control scrollbar", control, LV_PART_SCROLLBAR, kNone);
    }
    lv_obj_t* exempt = lv_slider_create(test_screen());
    glass_mark(exempt, kNone);
    check("exempt slider track", exempt, LV_PART_MAIN, kNone);
    check("exempt slider knob", exempt, LV_PART_KNOB, kNone);

    lv_obj_t* checkbox = lv_checkbox_create(test_screen());
    check("checkbox box", checkbox, LV_PART_INDICATOR, kRaised);
    check("checkbox", checkbox, LV_PART_MAIN, kNone);
    lv_obj_t* keyboard = lv_keyboard_create(test_screen());
    check("keyboard keys", keyboard, LV_PART_ITEMS, kRaised);
    check("keyboard", keyboard, LV_PART_MAIN, kNone);
    check("button matrix keys", lv_buttonmatrix_create(test_screen()), LV_PART_ITEMS, kRaised);
    check("text field", styled(lv_textarea_create(test_screen()), {StyleRole::InputBg}),
          LV_PART_MAIN, kRecessed);
    lv_obj_t* dropdown = lv_dropdown_create(test_screen());
    lv_dropdown_open(dropdown);
    REQUIRE(lv_dropdown_get_list(dropdown) != nullptr);
    check("dropdown list", lv_dropdown_get_list(dropdown), LV_PART_MAIN, kSurface);
    lv_dropdown_close(dropdown);

    for (lv_obj_t* content : {lv_image_create(test_screen()), lv_canvas_create(test_screen()),
                              lv_chart_create(test_screen()), lv_label_create(test_screen())}) {
        for (lv_part_t part : {LV_PART_MAIN, LV_PART_ITEMS, LV_PART_INDICATOR}) {
            check("content", content, part, kNone);
        }
    }

    // A swatch painted on a raised button still reads as its filament color.
    lv_obj_t* swatch = button({StyleRole::Button});
    helix::ui::apply_swatch_color(swatch, 0xD94848, "");
    check("painted swatch", swatch, LV_PART_MAIN, kNone);

    ThemePalette outline = ThemeManager::instance().current_palette();
    outline.button_style = helix::ButtonStyle::Outline;
    ThemeManager::instance().preview_palette(outline);
    lv_obj_t* unfilled = button({StyleRole::ButtonPrimary});
    REQUIRE(lv_obj_get_style_bg_opa(unfilled, LV_PART_MAIN) == LV_OPA_TRANSP);
    check("accent button under an outline theme", unfilled, LV_PART_MAIN, kNone);
    ThemeManager::instance().cancel_preview();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "glass painter renders a card differently, and detach restores it exactly",
                 "[glass]") {
    ThemeManager::instance().init();
    lv_obj_t* card = make_card(test_screen());

    const std::vector<uint8_t> flat = snapshot(card);
    helix::ui::glass_attach(card);
    REQUIRE(helix::ui::glass_attached(card));
    const std::vector<uint8_t> glass = snapshot(card);
    CHECK_FALSE(same_pixels(glass, flat));

    helix::ui::glass_detach(card);
    CHECK_FALSE(helix::ui::glass_attached(card));
    CHECK_FALSE(lv_obj_is_send_draw_task_events(card));
    CHECK(same_pixels(snapshot(card), flat));
}

TEST_CASE_METHOD(LVGLTestFixture, "glass attach is idempotent and keeps flags others need",
                 "[glass]") {
    lv_obj_t* obj = lv_obj_create(test_screen());
    lv_obj_set_send_draw_task_events(obj, true);
    const uint32_t events = lv_obj_get_event_count(obj);
    helix::ui::glass_attach(obj);
    const uint32_t attached_events = lv_obj_get_event_count(obj);
    REQUIRE(attached_events > events);
    helix::ui::glass_attach(obj);
    CHECK(lv_obj_get_event_count(obj) == attached_events);
    helix::ui::glass_detach(obj);
    CHECK(lv_obj_get_event_count(obj) == events);
    CHECK(lv_obj_is_send_draw_task_events(obj));

    // A handler added after glass still needs the flag glass set.
    lv_obj_t* later = lv_obj_create(test_screen());
    helix::ui::glass_attach(later);
    lv_obj_add_event_cb(later, [](lv_event_t*) {}, LV_EVENT_DRAW_TASK_ADDED, nullptr);
    helix::ui::glass_detach(later);
    CHECK(lv_obj_is_send_draw_task_events(later));

    lv_obj_t* label = lv_label_create(test_screen());
    helix::ui::glass_attach(label);
    CHECK_FALSE(helix::ui::glass_attached(label));
}

TEST_CASE_METHOD(LVGLTestFixture, "glass shades colored and faded cards, not marked or translucent",
                 "[glass]") {
    ThemeManager::instance().init();
    ThemeManager::instance().set_dark_mode(true);
    lv_obj_t* swatch = make_card(test_screen());
    lv_obj_set_style_bg_color(swatch, lv_color_hex(0xD94848), LV_PART_MAIN);
    lv_obj_t* marked = make_card(test_screen());
    lv_obj_set_style_bg_color(marked, lv_color_hex(0xD94848), LV_PART_MAIN);
    glass_mark(marked, GlassFamily::None);
    // The fade is the widget's, as a disabled button's is: a half-opaque wrapper around an
    // opaque card, snapshotted from the wrapper so the card draws inside it.
    lv_obj_t* wrapper = lv_obj_create(test_screen());
    lv_obj_remove_style_all(wrapper);
    lv_obj_set_size(wrapper, 200, 120);
    lv_obj_set_style_opa(wrapper, LV_OPA_50, LV_PART_MAIN);
    lv_obj_t* faded = make_card(wrapper);
    lv_obj_set_style_border_width(faded, 0, LV_PART_MAIN); // the fill alone shows the glass
    lv_obj_t* translucent = make_card(test_screen());
    lv_obj_set_style_bg_opa(translucent, LV_OPA_50, LV_PART_MAIN);

    const struct {
        const char* name;
        lv_obj_t* attach;
        lv_obj_t* shot;
        bool shaded;
    } rows[] = {
        {"locally colored", swatch, swatch, true},
        {"marked", marked, marked, false},
        {"faded", faded, wrapper, true},
        {"translucent fill", translucent, translucent, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const std::vector<uint8_t> flat = snapshot(row.shot);
        helix::ui::glass_attach(row.attach);
        CHECK(same_pixels(snapshot(row.shot), flat) != row.shaded);
    }
}

namespace {

/// Returns the theme to flat, dark mode on scope exit.
struct GlassThemeRestore {
    ~GlassThemeRestore() {
        ThemeManager::instance().set_glass(false);
        ThemeManager::instance().set_dark_mode(true);
    }
};

int32_t style_num(StyleRole r, lv_style_prop_t prop) {
    lv_style_value_t v{};
    if (lv_style_get_prop(role(r), prop, &v) != LV_STYLE_RES_FOUND) {
        return -1;
    }
    return v.num;
}

lv_color_t style_color(StyleRole r, lv_style_prop_t prop) {
    lv_style_value_t v{};
    lv_style_get_prop(role(r), prop, &v);
    return v.color;
}

/// Every property glass may touch, on every role it touches.
std::vector<int64_t> glass_touched_props() {
    std::vector<int64_t> out;
    for (StyleRole r :
         {StyleRole::Button, StyleRole::Card, StyleRole::Dialog, StyleRole::Pressed}) {
        for (lv_style_prop_t prop :
             {LV_STYLE_SHADOW_WIDTH, LV_STYLE_SHADOW_OFFSET_Y, LV_STYLE_SHADOW_OPA,
              LV_STYLE_BORDER_WIDTH, LV_STYLE_BORDER_OPA, LV_STYLE_RADIUS}) {
            out.push_back(style_num(r, prop));
        }
        for (lv_style_prop_t prop :
             {LV_STYLE_SHADOW_COLOR, LV_STYLE_BORDER_COLOR, LV_STYLE_BG_COLOR}) {
            out.push_back(static_cast<int64_t>(lv_color_to_u32(style_color(r, prop))));
        }
    }
    return out;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "glass styles the shared theme, survives light mode and restores flat",
                 "[glass][theme]") {
    auto& tm = ThemeManager::instance();
    tm.init();
    GlassThemeRestore restore;
    tm.set_glass(false);
    tm.set_dark_mode(false);
    const std::vector<int64_t> light_flat = glass_touched_props();
    tm.set_dark_mode(true);

    tm.set_glass(true);
    CHECK(tm.is_glass());
    CHECK(tm.current_palette().glass);
    CHECK(style_num(StyleRole::Card, LV_STYLE_BORDER_WIDTH) >= 1);
    CHECK(lv_color_to_u32(style_color(StyleRole::Card, LV_STYLE_SHADOW_COLOR)) ==
          lv_color_to_u32(lv_color_black()));

    tm.set_dark_mode(false);
    CHECK(tm.is_glass());
    CHECK(tm.current_palette().glass);
    CHECK_FALSE(tm.current_palette().dark);
    // Light mode's shadow is the palette's text color darkened: a tinted shade, not black.
    const lv_color_t text = tm.current_palette().text;
    const lv_color_t shadow = style_color(StyleRole::Card, LV_STYLE_SHADOW_COLOR);
    CHECK(lv_color_luminance(shadow) < lv_color_luminance(text));
    CHECK(lv_color_to_u32(shadow) != lv_color_to_u32(lv_color_black()));
    tm.set_palettes(tm.light_palette(), tm.dark_palette());
    CHECK(tm.is_glass());
    CHECK(glass_touched_props() != light_flat);

    tm.set_glass(false);
    CHECK_FALSE(tm.is_glass());
    CHECK(glass_touched_props() == light_flat);
}

TEST_CASE_METHOD(LVGLTestFixture, "glass: an outlined part keeps its own border", "[glass]") {
    ThemeManager::instance().init();
    ThemeManager::instance().set_dark_mode(true);
    lv_obj_t* outlined = make_card(test_screen());
    lv_obj_set_style_bg_opa(outlined, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(outlined, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(outlined, lv_color_hex(0x00FF00), LV_PART_MAIN);
    const std::vector<uint8_t> flat = snapshot(outlined);
    helix::ui::glass_attach(outlined);
    CHECK(same_pixels(snapshot(outlined), flat));
}

// Widgets created while glass is on

namespace {

/// A display theme whose apply callback attaches glass, as helix_theme_apply does: it runs
/// inside lv_obj_class_init_obj, before the class constructor.
struct GlassAttachingTheme {
    lv_theme_t theme{};
    lv_theme_t* previous = nullptr;
    lv_display_t* disp = nullptr;

    GlassAttachingTheme() {
        disp = lv_display_get_default();
        previous = lv_display_get_theme(disp);
        if (previous != nullptr) {
            theme = *previous;
        }
        lv_theme_set_parent(&theme, nullptr);
        lv_theme_set_apply_cb(&theme,
                              [](lv_theme_t*, lv_obj_t* obj) { helix::ui::glass_attach(obj); });
        lv_display_set_theme(disp, &theme);
    }
    ~GlassAttachingTheme() {
        lv_display_set_theme(disp, previous);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "glass: a widget attached as it is created still gets glass",
                 "[glass]") {
    ThemeManager::instance().init();
    ThemeManager::instance().set_dark_mode(true);
    lv_obj_t* flat_card = make_card(test_screen());
    const std::vector<uint8_t> flat = snapshot(flat_card);

    lv_obj_t* card = nullptr;
    {
        GlassAttachingTheme attaching;
        card = make_card(test_screen());
    }
    REQUIRE(helix::ui::glass_attached(card));
    CHECK_FALSE(same_pixels(snapshot(card), flat));

    helix::ui::glass_detach(card);
    CHECK_FALSE(lv_obj_is_send_draw_task_events(card));
    CHECK(same_pixels(snapshot(card), flat));
}

// Outlines

namespace {

lv_color_t pixel_at(const std::vector<uint8_t>& px, int32_t height, int32_t x, int32_t y) {
    const size_t stride = px.size() / static_cast<size_t>(height);
    const size_t at = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
    return lv_color_make(px[at + 2], px[at + 1], px[at]);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "glass: a focused button keeps its focus-colored outline",
                 "[glass]") {
    ThemeManager::instance().init();
    ThemeManager::instance().set_dark_mode(true);
    const lv_color_t focus = lv_color_hex(0x00FF00);
    const lv_color_t border = lv_color_hex(0x202020);
    // With border_like_outline the border has the outline's color and width, so only where the
    // task is drawn tells them apart.
    const bool border_like_outline = GENERATE(false, true);
    CAPTURE(border_like_outline);

    lv_obj_t* frame = lv_obj_create(test_screen());
    lv_obj_remove_style_all(frame);
    lv_obj_set_size(frame, 200, 100);
    lv_obj_t* button = lv_button_create(frame);
    lv_obj_remove_style_all(button);
    lv_obj_add_style(button, role(StyleRole::Button), LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x3A7CC8), LV_PART_MAIN);
    lv_obj_set_style_radius(button, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(button, 3, LV_PART_MAIN);
    lv_obj_set_style_border_color(button, border_like_outline ? focus : border, LV_PART_MAIN);
    lv_obj_set_style_border_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_outline_width(button, 3, LV_PART_MAIN);
    lv_obj_set_style_outline_pad(button, 0, LV_PART_MAIN);
    lv_obj_set_style_outline_color(button, focus, LV_PART_MAIN);
    lv_obj_set_style_outline_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(button, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_size(button, 120, 40);
    lv_obj_center(button);
    lv_obj_update_layout(frame);
    REQUIRE(glass_family_of(button, LV_PART_MAIN) == GlassFamily::Raised);

    helix::ui::glass_attach(button);
    const std::vector<uint8_t> px = snapshot(frame);
    lv_area_t c;
    lv_obj_get_coords(button, &c);
    lv_area_t f;
    lv_obj_get_coords(frame, &f);
    const int32_t mid_y = (c.y1 + c.y2) / 2 - f.y1;
    // In the 3px band just outside the button: the outline, still exactly the focus color.
    const lv_color_t ring = pixel_at(px, 100, c.x1 - f.x1 - 2, mid_y);
    CAPTURE(int(ring.red), int(ring.green), int(ring.blue));
    CHECK(same(ring, focus));
    // In the 3px band just inside: the border, drawn as the glass rim.
    const lv_color_t rim = pixel_at(px, 100, c.x1 - f.x1 + 1, mid_y);
    CAPTURE(int(rim.red), int(rim.green), int(rim.blue));
    CHECK(same(rim, helix::ui::glass_rim_color(GlassFamily::Raised, lv_color_hex(0x3A7CC8), true)));
}
