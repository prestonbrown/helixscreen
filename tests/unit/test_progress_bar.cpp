// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_progress_bar.h"

#include "../lvgl_ui_test_fixture.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

// A theme's progress_style as a progress_bar draws it, and the sheen that moves
// only on a watched bar that is on screen and part-way done.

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

/// A 200 px bar half full: its fill covers x 0-99.
lv_obj_t* half_full_bar(lv_obj_t* parent, const char* sheen = "false") {
    const char* attrs[] = {"width", "200", "value", "50", "sheen", sheen, nullptr};
    auto* bar = static_cast<lv_obj_t*>(lv_xml_create(parent, "progress_bar", attrs));
    REQUIRE(bar != nullptr);
    lv_obj_update_layout(parent);
    REQUIRE(lv_obj_get_height(bar) > 2);
    return bar;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "a watched bar moves by its theme, value and the preference",
                 "[progress_bar][progress_style]") {
    using helix::ProgressStyle;
    using helix::ui::progress_bar_motion_running;
    struct Row {
        const char* name;
        ProgressStyle style;
        bool watched;
        int value;
        bool animations;
        bool moves;
    };
    // 2 of 100 on a 200 px bar is a 4 px fill, narrower than the sheen's band.
    const Row rows[] = {
        {"sweep", ProgressStyle::Sweep, true, 50, true, true},
        {"glow", ProgressStyle::Glow, true, 50, true, true},
        {"flat", ProgressStyle::Flat, true, 50, true, false},
        {"not watched", ProgressStyle::Sweep, false, 50, true, false},
        {"sheen on a sliver", ProgressStyle::Sweep, true, 2, true, false},
        {"pulse on a sliver", ProgressStyle::Glow, true, 2, true, true},
        {"not started", ProgressStyle::Sweep, true, 0, true, false},
        {"complete", ProgressStyle::Sweep, true, 100, true, false},
        {"animations off, sweep", ProgressStyle::Sweep, true, 50, false, false},
        {"animations off, glow", ProgressStyle::Glow, true, 50, false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ScopedProgressStyle themed(row.style);
        ScopedAnimations animations(row.animations);
        lv_obj_t* bar = half_full_bar(test_screen(), row.watched ? "true" : "false");
        lv_bar_set_value(bar, row.value, LV_ANIM_OFF);
        lv_refr_now(nullptr);
        process_lvgl(100);
        lv_refr_now(nullptr);
        CHECK(progress_bar_motion_running(bar) == row.moves);
        lv_obj_delete(bar);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "a running sheen or pulse stops itself and starts again",
                 "[progress_bar][progress_style]") {
    using helix::ui::progress_bar_motion_running;
    ScopedAnimations animations(true);
    auto tick = [this] {
        process_lvgl(100);
        lv_refr_now(nullptr);
    };
    {
        ScopedProgressStyle sweep(helix::ProgressStyle::Sweep);
        lv_obj_t* bar = half_full_bar(test_screen(), "true");
        lv_refr_now(nullptr);
        REQUIRE(progress_bar_motion_running(bar));

        lv_obj_set_hidden(bar, true);
        process_lvgl(100);
        CHECK_FALSE(progress_bar_motion_running(bar));
        lv_obj_set_hidden(bar, false);
        lv_refr_now(nullptr);
        REQUIRE(progress_bar_motion_running(bar));

        for (int still : {100, 2}) {
            CAPTURE(still);
            lv_bar_set_value(bar, still, LV_ANIM_OFF);
            tick();
            CHECK_FALSE(progress_bar_motion_running(bar));
            lv_bar_set_value(bar, 50, LV_ANIM_OFF);
            lv_refr_now(nullptr);
            REQUIRE(progress_bar_motion_running(bar));
        }
        lv_obj_delete(bar);
    }
    for (const auto style : {helix::ProgressStyle::Sweep, helix::ProgressStyle::Glow}) {
        ScopedProgressStyle themed(style);
        ScopedAnimations on(true);
        lv_obj_t* bar = half_full_bar(test_screen(), "true");
        lv_refr_now(nullptr);
        REQUIRE(progress_bar_motion_running(bar));

        // Turned off while running: the next tick stops itself.
        lv_subject_set_int(helix::DisplaySettingsManager::instance().subject_animations_enabled(),
                           0);
        tick();
        CHECK_FALSE(progress_bar_motion_running(bar));
        lv_obj_delete(bar);
    }
}

// TEST_MIRROR_OK: draws the shipped ui_xml

TEST_CASE_METHOD(LVGLUITestFixture, "only a visible estimate bar keeps an animation running",
                 "[progress_bar]") {
    const char* attrs[] = {"width", "200", nullptr};
    auto* estimate =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "progress_bar_estimate", attrs));
    auto* plain = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "progress_bar", attrs));
    REQUIRE(estimate != nullptr);
    REQUIRE(plain != nullptr);

    lv_refr_now(nullptr);
    // The sweep is keyed on the bar, so only the estimate bar owns one.
    CHECK(lv_anim_get(estimate, nullptr) != nullptr);
    CHECK(lv_anim_get(plain, nullptr) == nullptr);

    // At a non-zero estimate it still sweeps: the value may sit still.
    lv_bar_set_value(estimate, 40, LV_ANIM_OFF);
    lv_refr_now(nullptr);
    CHECK(lv_anim_get(estimate, nullptr) != nullptr);

    lv_obj_set_hidden(estimate, true);
    process_lvgl(100);
    CHECK(lv_anim_get(estimate, nullptr) == nullptr);

    lv_obj_set_hidden(estimate, false);
    lv_refr_now(nullptr);
    CHECK(lv_anim_get(estimate, nullptr) != nullptr);

    // A full bar has no unfilled span left to sweep.
    lv_bar_set_value(estimate, 100, LV_ANIM_OFF);
    process_lvgl(100);
    CHECK(lv_anim_get(estimate, nullptr) == nullptr);
    lv_refr_now(nullptr);
    CHECK(lv_anim_get(estimate, nullptr) == nullptr);
}
