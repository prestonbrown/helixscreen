// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"
#include "ui_spool_canvas.h"
#include "ui_system_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "ams_types.h"
#include "display_settings_manager.h"
#include "plate_glow.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_system_path_plan.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::kPathSegmentCount;
using helix::ui::fpath::FilamentPathData;
using helix::ui::fpath::get_data;
using namespace helix;

// A path widget setter given a value past its ceiling stores the ceiling.
//
// The widgets index fixed-size arrays and segment tables with these values, so
// an over-range one that is stored as given reads past them at draw time.

namespace {

constexpr int kLastSegment = kPathSegmentCount - 1;

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: setters past the ceiling store the ceiling",
                 "[filament_path][canvas_ceiling]") {
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    FilamentPathData* data = get_data(path);
    REQUIRE(data != nullptr);

    SECTION("filament segment") {
        ui_filament_path_canvas_set_filament_segment(path, kPathSegmentCount + 3);
        CHECK(data->filament_segment == kLastSegment);
    }
    SECTION("error segment") {
        ui_filament_path_canvas_set_error_segment(path, kPathSegmentCount + 3);
        CHECK(data->error_segment == kLastSegment);
    }
    SECTION("animation progress") {
        ui_filament_path_canvas_set_anim_progress(path, 250);
        CHECK(data->anim.progress == 100);
    }
    SECTION("an animated segment's target") {
        ui_filament_path_canvas_animate_segment(path, 0, kPathSegmentCount + 3);
        CHECK(data->filament_segment == kLastSegment);
    }
    SECTION("an animated segment's origin") {
        // With animations off the transition jumps to its end and keeps no origin.
        auto& display = helix::DisplaySettingsManager::instance();
        const bool animations = display.get_animations_enabled();
        display.set_animations_enabled(true);
        ui_filament_path_canvas_animate_segment(path, kPathSegmentCount + 3, 0);
        CHECK(data->anim.prev_segment == kLastSegment);
        display.set_animations_enabled(animations);
    }
    lv_obj_delete(path);
}

TEST_CASE("render_region_glow: a huge region renders coarser, not bigger", "[plate_glow]") {
    const GlowQuad q{{{0, 0}, {1600, 0}, {1600, 1200}, {0, 1200}}};
    const PlateGlowMask m = render_region_glow({q}, {800, 600}, 1000.f, 0.5f, 200.f);
    CHECK(m.step > 1);
    CHECK(m.alpha.size() <= kMaxGlowMaskBytes);
    CHECK(m.alpha.size() == size_t(m.w) * size_t(m.h));
    // The mask still spans the whole region once drawn at its step.
    CHECK(m.w * m.step >= 1600);
    CHECK(m.h * m.step >= 1200);
    CHECK(m.w * m.step < 1600 + m.step);
}
