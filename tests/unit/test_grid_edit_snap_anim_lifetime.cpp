// SPDX-License-Identifier: GPL-3.0-or-later

// The lifetime of GridEditMode's resize snap animation: commit_resize_with_snap() animates
// the resize preview into its grid slot over 150ms and rebuilds the panel on completion.
// Nothing that ends it early may leave it running against memory that is gone. These assert
// on the animation's presence in LVGL's own list rather than on any internal flag.

#include "ui_breakpoint.h"

#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "../test_helpers/grid_edit_scene.h"
#include "../test_helpers/scoped_animations_enabled.h"
#include "config.h"
#include "display_settings_manager.h"
#include "grid_edit_mode.h"
#include "grid_layout.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "theme_manager.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Put `em` into the exact state commit_resize_with_snap() runs from and
/// return the preview widget the snap animation will drive. Stops short of the
/// commit so a test can take its animation-count baseline with everything else
/// (notably select_widget()'s infinite selection pulse) already running.
lv_obj_t* arm_resize(GridEditMode& em, GridEditScene& scene) {
    em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex));
    em.select_widget(scene.widget);
    REQUIRE(em.selected_widget() == scene.widget);

    GridEditModeTestAccess::make_resize_preview(em, 0, 0, 40, 40);
    lv_obj_t* preview = GridEditModeTestAccess::resize_preview(em);
    REQUIRE(preview != nullptr);
    return preview;
}

/// Run the commit that starts the snap animation. It hands the preview over to
/// the animation and nulls resize_outline_, which is asserted here so that a
/// refactor which stops doing so cannot quietly make these tests vacuous.
void commit_snap_resize(GridEditMode& em) {
    // Grow the widget by one whole cell — any changed span reaches the animated
    // branch; the specific geometry is not what these tests are about. Whole
    // cells rather than one track because "temperature" does not declare
    // supports_half_col, so an odd track count is not a size it can hold.
    GridEditMode::ResizeResult result{0, 0, GridEditScene::kColspan + GridLayout::TRACKS_PER_CELL,
                                      GridEditScene::kRowspan};
    GridEditModeTestAccess::commit_resize(em, result);
    REQUIRE(GridEditModeTestAccess::resize_preview(em) == nullptr);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: the snap animation is cancelled when its target goes away",
                 "[grid_edit][grid_edit_snap_anim]") {
    helix::ui::ScopedAnimationsEnabled animations_on;
    REQUIRE(DisplaySettingsManager::instance().get_animations_enabled());

    GridEditScene scene(test_screen(), "test_grid_edit_snap_anim");
    std::optional<GridEditMode> em;
    em.emplace();
    bool rebuilt = false;
    em->set_rebuild_callback([&rebuilt]() { rebuilt = true; });

    lv_obj_t* preview = arm_resize(*em, scene);
    lv_obj_t* other_bar = GridEditModeTestAccess::resize_outline(*em)[2];
    REQUIRE(other_bar != nullptr);
    REQUIRE(other_bar != preview);
    // Deltas, not absolutes: select_widget()'s selection pulse repeats forever and other tests
    // in this binary leave their own animations behind.
    const uint16_t anims_before = lv_anim_count_running();
    commit_snap_resize(*em);
    REQUIRE(lv_anim_count_running() == static_cast<uint16_t>(anims_before + 1));
    // The animation is keyed on the widget it mutates: lv_obj_destructor sweeps by
    // `var == obj`, so any other key survives its target and writes into freed memory.
    REQUIRE(lv_anim_get(preview, nullptr) != nullptr);

    bool preview_died = false;
    SECTION("the preview widget dies") {
        preview_died = true;
        lv_obj_delete(preview);
    }
    SECTION("a bar that is not the animation's var dies first") {
        // The exec callback writes every bar.
        lv_obj_delete(other_bar);
    }
    SECTION("exit() nulls config_, which the completion callback dereferences") {
        em->exit();
    }
    SECTION("destruction: the completion callback holds a raw GridEditMode*") {
        // Application::shutdown() reaches lv_anim_delete_all() only after m_panels.reset().
        em.reset();
    }

    CHECK(lv_anim_get(preview, nullptr) == nullptr);
    CHECK(lv_anim_count_running() == anims_before);
    // Past the 150ms duration, where a survivor would complete and rebuild.
    process_lvgl(300);
    // exit() rebuilds on its own, so only the dead preview shows a suppressed completion.
    if (preview_died)
        CHECK_FALSE(rebuilt);

    if (em) {
        em->exit();
        process_lvgl(50);
    }
    lv_obj_delete(scene.container);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: a page switch that stops the snap leaves the rebuild to exit",
                 "[grid_edit][grid_edit_snap_anim]") {
    helix::ui::ScopedAnimationsEnabled animations_on;
    GridEditScene scene(test_screen(), "test_grid_edit_snap_anim_switch");
    lv_obj_t* other_page = lv_obj_create(test_screen());

    GridEditMode em;
    int rebuilds = 0;
    em.set_rebuild_callback([&rebuilds]() { ++rebuilds; });
    arm_resize(em, scene);
    commit_snap_resize(em);
    REQUIRE(GridEditModeTestAccess::snap_animating(em));

    // The switch lays the widget out at its new cell but cannot rebuild its
    // content for the new span; leaving edit mode does.
    em.switch_page(other_page, 0);
    REQUIRE_FALSE(GridEditModeTestAccess::snap_animating(em));
    process_lvgl(50);
    REQUIRE(rebuilds == 0);
    em.exit();
    process_lvgl(50);
    CHECK(rebuilds == 1);

    lv_obj_delete(other_page);
    lv_obj_delete(scene.container);
}
