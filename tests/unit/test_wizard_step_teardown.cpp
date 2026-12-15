// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_update_queue.h"
#include "ui_wizard.h"
#include "ui_wizard_printer_identify.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "static_panel_registry.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a printer switch frees the printer identify step's cached rows",
                 "[wizard][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    // A step an earlier case left alive already holds its cache containers;
    // the teardown hands them over, so this visit builds the step afresh.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain();
    ui_wizard_init_subjects();

    lv_obj_t* sys_layer = lv_layer_sys();
    const uint32_t sys_children_before = lv_obj_get_child_count(sys_layer);

    // A visit builds the rows; leaving the step parks them off-screen for the next visit.
    WizardPrinterIdentifyStep* step = get_wizard_printer_identify_step();
    step->init_subjects();
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);
    step->cleanup();
    lv_obj_delete(root);
    REQUIRE(lv_obj_get_child_count(sys_layer) > sys_children_before);

    // The app's teardown, as a printer switch runs it.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_obj_get_child_count(sys_layer) == sys_children_before);
}
