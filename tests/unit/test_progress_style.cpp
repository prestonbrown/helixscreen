// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A theme's progress_style as a progress_bar draws it, and the sheen that moves
// only on a watched bar that is on screen and part-way done.

#include "ui_progress_bar.h"

#include "../lvgl_ui_test_fixture.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/src/core/lv_obj_draw_private.h" // lv_obj_get_ext_draw_size: the snapshot's margin
#include "theme_manager.h"

#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// Shows a dark palette with a bright accent under @p style for the life of the guard.
class ScopedProgressStyle {
  public:
    explicit ScopedProgressStyle(helix::ProgressStyle style) {
        ThemePalette p = ThemeManager::instance().current_palette();
        p.card_bg = lv_color_hex(0x202020);
        p.elevated_bg = lv_color_hex(0x303030);
        p.primary = lv_color_hex(0x40A0FF);
        p.dark = true;
        p.progress_style = style;
        ThemeManager::instance().preview_palette(p);
    }
    ~ScopedProgressStyle() {
        ThemeManager::instance().cancel_preview();
    }
    ScopedProgressStyle(const ScopedProgressStyle&) = delete;
    ScopedProgressStyle& operator=(const ScopedProgressStyle&) = delete;
};

/// Sets the Animations preference for the life of the guard. The fixture leaves it off.
class ScopedAnimations {
  public:
    explicit ScopedAnimations(bool on)
        : subject_(helix::DisplaySettingsManager::instance().subject_animations_enabled()),
          was_(lv_subject_get_int(subject_)) {
        lv_subject_set_int(subject_, on ? 1 : 0);
    }
    ~ScopedAnimations() {
        lv_subject_set_int(subject_, was_);
    }
    ScopedAnimations(const ScopedAnimations&) = delete;
    ScopedAnimations& operator=(const ScopedAnimations&) = delete;

  private:
    lv_subject_t* subject_;
    int32_t was_;
};

struct Rgb {
    int r, g, b;
};

int luminance(Rgb c) {
    return 2126 * c.r + 7152 * c.g + 722 * c.b;
}

bool near(Rgb a, uint32_t hex, int tolerance) {
    return std::abs(a.r - static_cast<int>((hex >> 16) & 0xFF)) <= tolerance &&
           std::abs(a.g - static_cast<int>((hex >> 8) & 0xFF)) <= tolerance &&
           std::abs(a.b - static_cast<int>(hex & 0xFF)) <= tolerance;
}

/// The bar's colour at @p x px from its left edge, halfway down, as drawn.
Rgb pixel_at(lv_obj_t* bar, int32_t x) {
    lv_draw_buf_t* snap = lv_snapshot_take(bar, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const int32_t ext = lv_obj_get_ext_draw_size(bar);
    const int32_t y = ext + lv_obj_get_height(bar) / 2;
    const uint8_t* px = snap->data + y * snap->header.stride + (ext + x) * 4;
    const Rgb c{px[2], px[1], px[0]};
    lv_draw_buf_destroy(snap);
    return c;
}

/// A 200 px bar half full: its fill covers x 0-99.
lv_obj_t* half_full_bar(lv_obj_t* parent, const char* sheen = "false") {
    const char* attrs[] = {"width", "200", "value", "50", "sheen", sheen, nullptr};
    auto* bar = static_cast<lv_obj_t*>(lv_xml_create(parent, "progress_bar", attrs));
    REQUIRE(bar != nullptr);
    lv_obj_update_layout(parent);
    REQUIRE(lv_obj_get_height(bar) > 2);
    return bar;
}

constexpr uint32_t kPrimary = 0x40A0FF;
constexpr uint32_t kCard = 0x202020;

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a sweep fill deepens from a muted start to the accent at its leading edge",
                 "[progress_bar][progress_style]") {
    ScopedProgressStyle sweep(helix::ProgressStyle::Sweep);
    lv_obj_t* bar = half_full_bar(test_screen());

    const Rgb start = pixel_at(bar, 8);
    const Rgb lead = pixel_at(bar, 94);
    CHECK(near(lead, kPrimary, 16));
    CHECK(luminance(start) < luminance(lead));
    // Muted toward the card, not merely a shade off the accent.
    CHECK_FALSE(near(start, kPrimary, 40));
    CHECK_FALSE(near(start, kCard, 20));
}

TEST_CASE_METHOD(LVGLUITestFixture, "a flat fill is the accent from end to end",
                 "[progress_bar][progress_style]") {
    ScopedProgressStyle flat(helix::ProgressStyle::Flat);
    lv_obj_t* bar = half_full_bar(test_screen());

    CHECK(near(pixel_at(bar, 8), kPrimary, 2));
    CHECK(near(pixel_at(bar, 50), kPrimary, 2));
    CHECK(near(pixel_at(bar, 94), kPrimary, 2));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a sheen moves only on a watched bar that is on screen and part-way done",
                 "[progress_bar][progress_style]") {
    using helix::ui::progress_bar_motion_running;
    ScopedAnimations animations(true);
    ScopedProgressStyle sweep(helix::ProgressStyle::Sweep);
    lv_obj_t* watched = half_full_bar(test_screen(), "true");
    lv_obj_t* plain = half_full_bar(test_screen());

    lv_refr_now(nullptr);
    CHECK(progress_bar_motion_running(watched));
    CHECK_FALSE(progress_bar_motion_running(plain));

    lv_obj_set_hidden(watched, true);
    process_lvgl(100);
    CHECK_FALSE(progress_bar_motion_running(watched));

    lv_obj_set_hidden(watched, false);
    lv_refr_now(nullptr);
    REQUIRE(progress_bar_motion_running(watched));

    lv_bar_set_value(watched, 100, LV_ANIM_OFF);
    process_lvgl(100);
    CHECK_FALSE(progress_bar_motion_running(watched));
    lv_refr_now(nullptr);
    CHECK_FALSE(progress_bar_motion_running(watched));

    lv_bar_set_value(watched, 0, LV_ANIM_OFF);
    lv_refr_now(nullptr);
    CHECK_FALSE(progress_bar_motion_running(watched));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a sheen waits for a fill wide enough to carry it; a pulse does not",
                 "[progress_bar][progress_style]") {
    using helix::ui::progress_bar_motion_running;
    ScopedAnimations animations(true);
    {
        ScopedProgressStyle sweep(helix::ProgressStyle::Sweep);
        lv_obj_t* bar = half_full_bar(test_screen(), "true");
        // 2 of 100 on a 200 px bar: a 4 px fill, narrower than the band.
        lv_bar_set_value(bar, 2, LV_ANIM_OFF);
        lv_refr_now(nullptr);
        process_lvgl(100);
        lv_refr_now(nullptr);
        CHECK_FALSE(progress_bar_motion_running(bar));

        lv_bar_set_value(bar, 50, LV_ANIM_OFF);
        lv_refr_now(nullptr);
        CHECK(progress_bar_motion_running(bar));

        lv_bar_set_value(bar, 2, LV_ANIM_OFF);
        process_lvgl(100);
        CHECK_FALSE(progress_bar_motion_running(bar));
        lv_obj_delete(bar);
    }
    ScopedProgressStyle glow(helix::ProgressStyle::Glow);
    lv_obj_t* bar = half_full_bar(test_screen(), "true");
    lv_bar_set_value(bar, 2, LV_ANIM_OFF);
    lv_refr_now(nullptr);
    CHECK(progress_bar_motion_running(bar));
}

TEST_CASE_METHOD(LVGLUITestFixture, "a flat theme's watched bar stays still; a glow one pulses",
                 "[progress_bar][progress_style]") {
    using helix::ui::progress_bar_motion_running;
    ScopedAnimations animations(true);
    {
        ScopedProgressStyle flat(helix::ProgressStyle::Flat);
        lv_obj_t* bar = half_full_bar(test_screen(), "true");
        lv_refr_now(nullptr);
        CHECK_FALSE(progress_bar_motion_running(bar));
        lv_obj_delete(bar);
    }
    ScopedProgressStyle glow(helix::ProgressStyle::Glow);
    lv_obj_t* bar = half_full_bar(test_screen(), "true");
    lv_refr_now(nullptr);
    CHECK(progress_bar_motion_running(bar));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "with animations off a watched bar draws plain: no sheen, no pulse, no timer",
                 "[progress_bar][progress_style]") {
    using helix::ui::progress_bar_motion_running;
    for (const auto style : {helix::ProgressStyle::Sweep, helix::ProgressStyle::Glow}) {
        ScopedProgressStyle themed(style);
        ScopedAnimations animations(true);
        lv_obj_t* bar = half_full_bar(test_screen(), "true");
        lv_refr_now(nullptr);
        REQUIRE(progress_bar_motion_running(bar));

        // Turned off while running: the next tick stops itself.
        lv_subject_set_int(helix::DisplaySettingsManager::instance().subject_animations_enabled(),
                           0);
        process_lvgl(100);
        CHECK_FALSE(progress_bar_motion_running(bar));
        lv_refr_now(nullptr);
        CHECK_FALSE(progress_bar_motion_running(bar));
        lv_obj_delete(bar);

        // Created with animations off: never starts.
        ScopedAnimations off(false);
        lv_obj_t* fresh = half_full_bar(test_screen(), "true");
        lv_refr_now(nullptr);
        process_lvgl(100);
        CHECK_FALSE(progress_bar_motion_running(fresh));
        lv_obj_delete(fresh);
    }
}
