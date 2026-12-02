// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_preset_rebind.cpp
 * @brief The Filament panel's preset and spool preset buttons sit in <if>s that a
 *        rotation or a screen size change rebuilds; the panel acts on the buttons
 *        left standing, never on the freed ones.
 */

#include "ui_panel_filament.h"
#include "ui_update_queue.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/scoped_int_subject.h"
#include "ams_state.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "tool_state.h"

#include <lvgl.h>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct PresetHarness {
    explicit PresetHarness(LVGLUITestFixture& f) : fx(f) {
        ToolState::instance().init_subjects(true);
        AmsState::instance().init_subjects(true);

        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();

        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        settle();
    }

    /// Runs deferred work and the async deletes of condemned branches.
    void settle() {
        helix::ui::UpdateQueue::instance().drain();
        fx.process_lvgl(30);
        helix::ui::UpdateQueue::instance().drain();
        fx.process_lvgl(30);
    }

    /// The button of that name in the live tree.
    lv_obj_t* shown(const char* name) const {
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    LVGLUITestFixture& fx;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;
};

} // namespace

// A rotation builds the presets twice over: the panel's layout <if>, then the
// Material card's own <if>s, new in that same notification. The selection shows
// on the buttons left standing, and an external spool change afterwards reaches
// the spool preset in the live tree.
TEST_CASE_METHOD(LVGLUITestFixture, "A rotation leaves the Filament panel on the rebuilt presets",
                 "[filament][filament_preset_rebind]") {
    helix::test::ScopedIntSubject landscape("ui_is_portrait", 0);
    PresetHarness m(*this);
    m.panel->set_material(2);
    m.settle();
    REQUIRE(lv_obj_has_state(m.shown("preset_abs"), LV_STATE_CHECKED));

    helix::test::ScopedIntSubject portrait("ui_is_portrait", 1);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_abs"), LV_STATE_CHECKED));

    m.panel->set_material(1);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_petg"), LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(m.shown("preset_abs"), LV_STATE_CHECKED));

    // The external spool poll re-notifies this subject; the panel then hides or
    // fills the spool preset, which under ASan reads freed memory if it kept the
    // button from before the rotation.
    lv_subject_t* spool_color = AmsState::instance().get_external_spool_color_subject();
    lv_subject_set_int(spool_color, lv_subject_get_int(spool_color) ^ 1);
    m.settle();
    CHECK(lv_obj_get_parent(m.shown("preset_spool")) != nullptr);
}

// Crossing into the one-row layout rebuilds the presets in place, freeing the
// grid's buttons, with no rotation; the panel goes on with the new ones.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A screen size that rebuilds the presets leaves the panel on the new buttons",
                 "[filament][filament_preset_rebind]") {
    helix::test::ScopedGeometry wide(800, 480);
    PresetHarness m(*this);
    REQUIRE(lv_obj_find_by_name(m.root, "preset_grid") != nullptr);
    m.panel->set_material(0);
    m.settle();

    helix::test::ScopedGeometry micro(480, 272);
    m.settle();
    REQUIRE(lv_obj_find_by_name(m.root, "preset_grid") == nullptr);
    CHECK(lv_obj_has_state(m.shown("preset_pla"), LV_STATE_CHECKED));

    m.panel->set_material(2);
    m.settle();
    CHECK(lv_obj_has_state(m.shown("preset_abs"), LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(m.shown("preset_pla"), LV_STATE_CHECKED));
}
