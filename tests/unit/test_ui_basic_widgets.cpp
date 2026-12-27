// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_buffer_slider.h"
#include "ui_fonts.h"

#include "../../include/ui_icon.h"
#include "../../include/ui_icon_codepoints.h"
#include "../../include/ui_jog_pad.h"
#include "../../include/ui_panel_motion.h" // helix::JogMode
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/buffer_infos.h"
#include "../test_helpers/lvgl_assert_count.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/ui_buffer_slider_test_access.h"
#include "ams_state.h"
#include "buffer_reading.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "platform_capabilities.h"
#include "theme_manager.h"

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::PlatformTier;
using helix::ui::ClogMeterStatus;
using helix::ui::UiBufferSlider;
using helix::ui::UiBufferSliderTestAccess;

namespace {

lv_obj_t* box(lv_obj_t* parent, int w, int h) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_set_size(obj, w, h);
    // The theme's default padding would leave a 24px-wide box no content area to draw into.
    lv_obj_set_style_pad_all(obj, 0, 0);
    return obj;
}

/// Paint the screen so the slider's draw hook runs.
void paint(lv_obj_t* screen) {
    lv_obj_update_layout(screen);
    lv_obj_invalidate(screen);
    lv_refr_now(nullptr);
}

BufferReading pressure(float value, bool loaded = true) {
    return buffer_reading(test::fps_units({value}, 0.5f, -1, true, loaded), -1);
}

BufferReading bias(float value, ui::ClogMeterStatus status) {
    BufferReading r;
    r.source = BufferSource::Sync;
    r.gauge = BufferGauge::Bias;
    r.has_slider = true;
    r.bias = value;
    r.status = status;
    return r;
}

struct PressedProps {
    int32_t scale;
    int32_t outline_width;
    int32_t outline_pad;
};

// Configures the theme's Pressed role for `t`, as theme init would on that
// tier, and reads what a pressed ui_card gets from it.
PressedProps card_pressed_props(lv_obj_t* screen, PlatformTier t) {
    auto& tm = ThemeManager::instance();
    lv_style_t* pressed = tm.get_style(StyleRole::CardPressed);
    lv_style_reset(pressed);
    helix::configure_pressed_for_tier(pressed, t, &tm.current_palette());
    lv_obj_report_style_change(pressed);

    auto* card = static_cast<lv_obj_t*>(lv_xml_create(screen, "ui_card", nullptr));
    REQUIRE(card != nullptr);
    CHECK(lv_obj_get_style_outline_width(card, LV_PART_MAIN) == 0);
    lv_obj_add_state(card, LV_STATE_PRESSED);
    const PressedProps props{lv_obj_get_style_transform_scale_x(card, LV_PART_MAIN),
                             lv_obj_get_style_outline_width(card, LV_PART_MAIN),
                             lv_obj_get_style_outline_pad(card, LV_PART_MAIN)};
    lv_obj_delete(card);
    return props;
}

lv_obj_t* make_button(lv_obj_t* parent) {
    const char* attrs[] = {"text", "Go", nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ui_button", attrs));
}

int32_t pad_top(lv_obj_t* obj) {
    return lv_obj_get_style_pad_top(obj, LV_PART_MAIN);
}

int32_t pad_bottom(lv_obj_t* obj) {
    return lv_obj_get_style_pad_bottom(obj, LV_PART_MAIN);
}

struct LabelTaskInfo {
    std::string text;
    uint32_t text_local;
    lv_color_t color;
};

/// Records every label draw task the pad enqueues during a refresh. The text
/// is copied here rather than after the refresh: a task that owns its string
/// frees it when the task is destroyed.
void capture_label_tasks(lv_event_t* e) {
    lv_draw_task_t* task = lv_event_get_draw_task(e);
    if (!task || lv_draw_task_get_type(task) != LV_DRAW_TASK_TYPE_LABEL) {
        return;
    }
    auto* out = static_cast<std::vector<LabelTaskInfo>*>(lv_event_get_user_data(e));
    const lv_draw_label_dsc_t* dsc = lv_draw_task_get_label_dsc(task);
    out->push_back({dsc->text ? dsc->text : "", dsc->text_local, dsc->color});
}

/// The label tasks of one full redraw of @p pad.
std::vector<LabelTaskInfo> draw_label_tasks(lv_obj_t* pad) {
    std::vector<LabelTaskInfo> tasks;
    // LV_EVENT_DRAW_TASK_ADDED is sent only for objects carrying this flag
    // (lv_draw.c gates on it), and no widget sets it by default.
    lv_obj_set_send_draw_task_events(pad, true);
    lv_obj_add_event_cb(pad, capture_label_tasks, LV_EVENT_DRAW_TASK_ADDED, &tasks);
    // Some displays in this suite are created without a flush callback, so a
    // refresh of one never completes. Give this one a callback that reports the
    // flush done, matching test_label_text_layout.cpp's helper.
    lv_display_t* display = lv_obj_get_display(pad);
    lv_display_set_flush_cb(
        display, [](lv_display_t* d, const lv_area_t*, uint8_t*) { lv_display_flush_ready(d); });
    lv_obj_invalidate(pad);
    lv_refr_now(display);
    lv_obj_remove_event_cb_with_user_data(pad, capture_label_tasks, &tasks);
    return tasks;
}

} // namespace

// The icon widget: glyph lookup and contrast.

// The Spoolman logo is not an MDI glyph: it comes from helix-custom-icons.ttf,
// merged into the icon faces by regen_mdi_fonts.sh. A face regenerated without
// that font still compiles, and the icon then draws nothing at all.
TEST_CASE("Spoolman icon resolves to a custom glyph present in every icon face",
          "[ui_icon][codepoint]") {
    const char* utf8 = helix::ui::icon::lookup_codepoint("spoolman");
    REQUIRE(utf8 != nullptr);
    REQUIRE(std::strlen(utf8) == 4);
    const auto* b = reinterpret_cast<const unsigned char*>(utf8);
    const uint32_t cp =
        ((b[0] & 0x07u) << 18) | ((b[1] & 0x3Fu) << 12) | ((b[2] & 0x3Fu) << 6) | (b[3] & 0x3Fu);
    REQUIRE(cp == 0xFE000);

    const lv_font_t* faces[] = {&mdi_icons_14, &mdi_icons_16, &mdi_icons_24,
                                &mdi_icons_32, &mdi_icons_48, &mdi_icons_64,
                                &mdi_icons_80, &mdi_icons_96, &mdi_icons_128};
    for (const lv_font_t* face : faces) {
        lv_font_glyph_dsc_t dsc{};
        INFO("face line height " << face->line_height);
        REQUIRE(lv_font_get_glyph_dsc(face, &dsc, cp, 0));
        CHECK(dsc.box_w > 0);
        CHECK(dsc.box_h > 0);
    }
}

// Legacy Prefix Stripping

TEST_CASE("strip_legacy_prefix drops the old mat_ spelling", "[ui_icon][legacy]") {
    const struct {
        const char* name;
        const char* glyph;
    } rows[] = {
        {"mat_home", "home"},     {"mat_wifi_img", "wifi"},
        {"home_img", "home_img"}, // _img alone is not stripped
        {"wifi", "wifi"},         {"", ""},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        CHECK(std::string(helix::ui::icon::strip_legacy_prefix(row.name)) == row.glyph);
    }
    CHECK(helix::ui::icon::strip_legacy_prefix(nullptr) == nullptr);
}

// Reactive icon tests: icon widgets update their color when the theme changes.
// The implementation uses shared styles from ThemeManager which update in-place
// when the theme mode changes.

// Reactive theme change: icons update when the theme changes

TEST_CASE_METHOD(LVGLUITestFixture, "a contrast icon reads against the nearest filled ancestor",
                 "[ui_icon]") {
    lv_obj_t* card = lv_obj_create(test_screen());
    lv_obj_t* clear = lv_obj_create(card);
    lv_obj_set_style_bg_opa(clear, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_t* glyph = lv_label_create(clear);
    const lv_color_t text = theme_manager_get_color("text");

    const lv_color_t dark = theme_manager_get_color("screen_bg");
    lv_obj_set_style_bg_color(card, dark, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    const lv_color_t on_dark = helix::ui::icon::contrast_color(glyph);
    CHECK(lv_color_eq(on_dark, theme_manager_get_contrast_adjusted_text(text, dark)));

    // The fill changes under the icon and the answer follows it.
    const lv_color_t light = theme_manager_get_color("text");
    lv_obj_set_style_bg_color(card, light, LV_PART_MAIN);
    const lv_color_t on_light = helix::ui::icon::contrast_color(glyph);
    CHECK(lv_color_eq(on_light, theme_manager_get_contrast_adjusted_text(text, light)));
    CHECK_FALSE(lv_color_eq(on_dark, on_light));
}

// Unit tests for ui_spinner.cpp - Reactive spinner widget
//
// A spinner's arc reads the shared StyleRole::Spinner style rather than an
// inline color, so a theme change recolors every spinner in place.

// Hidden spinners stop animating

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ui_spinner: a parked spinner restarts on its draw without moving mid-render",
                 "[ui_spinner]") {
    // The restart runs inside the draw, where changing an angle invalidates the arc
    // during rendering. The arc keeps the angles it parked on until the next tick.
    helix::test::LvglAssertCount asserts;

    lv_obj_t* box = lv_obj_create(test_screen());
    lv_obj_set_size(box, 200, 200);
    const char* attrs[] = {"size", "md", nullptr};
    lv_obj_t* spinner = static_cast<lv_obj_t*>(lv_xml_create(box, "spinner", attrs));
    REQUIRE(spinner != nullptr);

    lv_refr_now(nullptr);
    process_lvgl(600); // mid-cycle: both edges have left their first-frame angles
    lv_obj_set_hidden(box, true);
    process_lvgl(50);
    REQUIRE(lv_anim_get(spinner, nullptr) == nullptr);

    const lv_value_precise_t parked_start = lv_arc_get_angle_start(spinner);
    const lv_value_precise_t parked_end = lv_arc_get_angle_end(spinner);
    // The first frame starts the trailing edge at 0 and the leading edge at 45.
    REQUIRE(parked_start != 0);
    REQUIRE(parked_end != 45);

    lv_obj_set_hidden(box, false);
    lv_refr_now(nullptr);
    REQUIRE(lv_anim_get(spinner, nullptr) != nullptr);
    CHECK(lv_arc_get_angle_start(spinner) == parked_start);
    CHECK(lv_arc_get_angle_end(spinner) == parked_end);
    CHECK(asserts.count() == 0);

    lv_obj_delete(box);
}

// UiBufferSlider's lifecycle: the trace timer, and outliving its objects.

TEST_CASE_METHOD(LVGLTestFixture, "UiBufferSlider outlives the objects it draws into",
                 "[buffer][slider]") {
    AmsState::instance().init_subjects(true);
    lv_obj_t* slider_obj = box(test_screen(), 24, 120);
    lv_obj_t* trace_obj = box(test_screen(), 160, 120);
    auto slider = std::make_unique<UiBufferSlider>(slider_obj, trace_obj, -1);
    REQUIRE(slider->has_trace_timer());

    lv_obj_delete(trace_obj);
    process_lvgl(1100);
    CHECK_FALSE(slider->has_trace_timer());
    CHECK(slider->trace_ticks() == 0);

    lv_obj_delete(slider_obj);
    slider.reset(); // removes no callback from a freed object
    process_lvgl(100);
}

TEST_CASE_METHOD(LVGLTestFixture, "UiBufferSlider paints a fill reading as the fill gauge",
                 "[buffer][slider][fill]") {
    UiBufferSlider slider(box(test_screen(), 24, 120));
    slider.set_reading(pressure(0.6f));
    CHECK(slider.gauge() == BufferGauge::Fill);
    CHECK(slider.value_pct() == 60);
    CHECK(slider.target_pct() == 50);
    paint(test_screen());
    REQUIRE(UiBufferSliderTestAccess::has_painted(slider));
    CHECK(UiBufferSliderTestAccess::painted_gauge(slider) == BufferGauge::Fill);

    SECTION("a bias reading paints the slider again") {
        slider.set_reading(bias(-0.4f, ClogMeterStatus::Warning));
        CHECK(slider.gauge() == BufferGauge::Bias);
        paint(test_screen());
        CHECK(UiBufferSliderTestAccess::painted_gauge(slider) == BufferGauge::Bias);
        CHECK(slider.bias() == Catch::Approx(-0.4f));
    }
}

// A scaled card renders through a TRANSFORM layer, so the limited tiers press
// with an outline ring instead; the capable tier keeps the scale-down.
TEST_CASE_METHOD(LVGLUITestFixture, "ui_card: pressed state follows the theme's tier rule",
                 "[ui_card][platform_tier]") {
    const PressedProps standard = card_pressed_props(test_screen(), PlatformTier::STANDARD);
    CHECK(standard.scale < LV_SCALE_NONE);
    CHECK(standard.outline_width == 0);

    for (PlatformTier t : {PlatformTier::BASIC, PlatformTier::EMBEDDED}) {
        const PressedProps limited = card_pressed_props(test_screen(), t);
        CHECK(limited.scale == LV_SCALE_NONE);
        CHECK(limited.outline_width > 0);
        CHECK(limited.outline_pad >= 0); // children paint over an inset ring
    }

    auto& tm = ThemeManager::instance();
    lv_style_t* pressed = tm.get_style(StyleRole::CardPressed);
    lv_style_reset(pressed);
    helix::configure_pressed_for_tier(pressed, helix::PlatformCapabilities::detect().tier,
                                      &tm.current_palette());
    lv_obj_report_style_change(pressed);
}

// A ui_button's vertical padding: the theme's everywhere but the micro breakpoint, where a
// 24px button must leave its 18px icon room, and whatever the button's own XML styles say.

TEST_CASE_METHOD(XMLTestFixture, "A ui_button's vertical padding is trimmed only at micro",
                 "[ui_button][button_padding]") {
    // A bare lv_button carries the theme's button padding and nothing else.
    lv_obj_t* reference = lv_button_create(test_screen());
    const int32_t theme_pad = pad_top(reference);
    REQUIRE(theme_pad > 0);
    // styles.action_cell is the AMS sidebar's action button: it sets its own pad_ver.
    const std::string xml = "<component><view extends=\"ui_button\" text=\"Go\">"
                            "<style name=\"styles.action_cell\"/></view></component>";
    lv_xml_component_unregister("test_padded_button");
    REQUIRE(lv_xml_register_component_from_data("test_padded_button", xml.c_str()) == LV_RESULT_OK);
    const int32_t own_pad = theme_manager_get_spacing("space_xxs");

    enum class Expect { Theme, Trimmed, Own };
    const struct {
        UiBreakpoint bp;
        Expect expect;
    } rows[] = {
        {UiBreakpoint::Tiny, Expect::Theme},   {UiBreakpoint::Small, Expect::Theme},
        {UiBreakpoint::Medium, Expect::Theme}, {UiBreakpoint::Micro, Expect::Trimmed},
        {UiBreakpoint::Micro, Expect::Own},    {UiBreakpoint::Small, Expect::Own},
    };
    for (const auto& row : rows) {
        CAPTURE(to_int(row.bp), static_cast<int>(row.expect));
        helix::test::ScopedBreakpoint scoped(row.bp);
        lv_obj_t* btn = row.expect == Expect::Own ? create_component("test_padded_button")
                                                  : make_button(test_screen());
        REQUIRE(btn != nullptr);
        if (row.expect == Expect::Trimmed) {
            CHECK(pad_top(btn) < theme_pad);
            CHECK(pad_bottom(btn) < theme_pad);
        } else {
            CHECK(pad_top(btn) == (row.expect == Expect::Own ? own_pad : theme_pad));
            CHECK(pad_bottom(btn) == (row.expect == Expect::Own ? own_pad : theme_pad));
        }
    }
}

// Tests for ui_jog_pad_set_enabled().
//
// The jog pad is a custom-drawn widget with no XML disabled binding. When the
// printer is not ready, ui_jog_pad_set_enabled(pad, false) adds LV_STATE_DISABLED
// so LVGL's input handling stops routing presses/clicks to the pad (verified in
// lv_indev.c, which gates delivery on !lv_obj_has_state(obj, LV_STATE_DISABLED))
// and the draw callback overlays a dimming scrim. This exercises that toggle.

TEST_CASE_METHOD(LVGLTestFixture, "ui_jog_pad_set_enabled toggles LV_STATE_DISABLED",
                 "[jog_pad][ui]") {
    lv_obj_t* pad = ui_jog_pad_create(lv_screen_active());
    REQUIRE(pad != nullptr);

    // Created enabled: input flows to the pad normally.
    CHECK_FALSE(lv_obj_has_state(pad, LV_STATE_DISABLED));

    // Disable: LV_STATE_DISABLED set -> indev skips press/click, scrim drawn.
    ui_jog_pad_set_enabled(pad, false);
    CHECK(lv_obj_has_state(pad, LV_STATE_DISABLED));

    // Re-enable: state cleared.
    ui_jog_pad_set_enabled(pad, true);
    CHECK_FALSE(lv_obj_has_state(pad, LV_STATE_DISABLED));

    // Idempotent: re-enabling an already-enabled pad is a no-op, not a crash.
    ui_jog_pad_set_enabled(pad, true);
    CHECK_FALSE(lv_obj_has_state(pad, LV_STATE_DISABLED));

    // Null-safe.
    ui_jog_pad_set_enabled(nullptr, false);

    lv_obj_delete(pad);
}

TEST_CASE_METHOD(LVGLTestFixture, "Jog pad label draw tasks own their text", "[jog_pad][ui]") {
    lv_obj_t* pad = ui_jog_pad_create(lv_screen_active());
    REQUIRE(pad != nullptr);
    lv_obj_set_size(pad, 200, 200);
    ui_jog_pad_set_mode(pad, helix::JogMode::Coarse);

    const std::vector<LabelTaskInfo> tasks = draw_label_tasks(pad);

    // The draw callback must actually have run. Without this the rest of the
    // assertions pass vacuously on an empty vector.
    REQUIRE_FALSE(tasks.empty());

    // The pad's ring labels are formatted into a by-value struct that dies with
    // the draw callback's frame, while on threaded builds the render thread reads
    // the text later, so each of those tasks must own its own copy. The axis
    // labels are string literals with static storage and need no copy.
    const helix::JogModeDistances dist = helix::get_jog_mode_distances(helix::JogMode::Coarse);
    int ring_labels = 0;
    int axis_labels = 0;
    for (const auto& t : tasks) {
        if (t.text == dist.inner_label || t.text == dist.outer_label) {
            ++ring_labels;
            CHECK(t.text_local == 1);
        } else if (t.text == "Y+" || t.text == "X+" || t.text == "Y-" || t.text == "X-") {
            ++axis_labels;
            CHECK(t.text_local == 0);
        }
    }
    // Both kinds must actually have been drawn, or the loop above says nothing.
    CHECK(ring_labels > 0);
    CHECK(axis_labels > 0);

    lv_obj_delete(pad);
}

// Each distance label reads on the fill it sits on: the inner one on the
// primary circle, the outer one on the secondary ring.
TEST_CASE_METHOD(LVGLUITestFixture, "Jog pad distance labels read on their own ring",
                 "[jog_pad][ui]") {
    theme_manager_toggle_dark_mode(); // dark, where the two fills want different letters
    lv_obj_t* pad = ui_jog_pad_create(lv_screen_active());
    REQUIRE(pad != nullptr);
    lv_obj_set_size(pad, 200, 200);
    ui_jog_pad_set_mode(pad, helix::JogMode::Coarse);

    const std::vector<LabelTaskInfo> tasks = draw_label_tasks(pad);

    // The two distance labels can carry the same text, so tell them apart by
    // draw order: each pass draws the inner one, then the outer one.
    const helix::JogModeDistances dist = helix::get_jog_mode_distances(helix::JogMode::Coarse);
    const lv_color_t inner_fill = theme_manager_get_color("primary");
    const lv_color_t outer_fill = theme_manager_get_color("secondary");
    const lv_color_t text = theme_manager_get_color("text");
    const uint32_t want_inner =
        lv_color_to_u32(theme_manager_get_contrast_adjusted_text(text, inner_fill));
    const uint32_t want_outer =
        lv_color_to_u32(theme_manager_get_contrast_adjusted_text(text, outer_fill));
    // Or a label painted for the wrong ring would not show up below.
    REQUIRE(want_inner != want_outer);
    int inner = 0;
    int outer = 0;
    bool next_is_inner = true;
    for (const auto& t : tasks) {
        if (t.text != dist.inner_label && t.text != dist.outer_label) {
            continue;
        }
        if (next_is_inner) {
            ++inner;
            CHECK(lv_color_to_u32(t.color) == want_inner);
        } else {
            ++outer;
            CHECK(lv_color_to_u32(t.color) == want_outer);
        }
        next_is_inner = !next_is_inner;
    }
    REQUIRE(inner > 0);
    REQUIRE(outer == inner);

    lv_obj_delete(pad);
}
