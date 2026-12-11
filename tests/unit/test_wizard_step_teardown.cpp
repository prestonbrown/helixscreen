// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_wizard.h"
#include "ui_wizard_printer_identify.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "src/ui/wizard/wizard_step_registry.h"
#include "subject_debug_registry.h"
#include "wizard_step.h"

#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a wizard step torn down leaves no name pointing at the subjects it freed",
                 "[wizard][subjects][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    ui_wizard_init_subjects();
    for (wizard::Step* step : wizard::steps()) {
        step->init_subjects();
    }

    // Every subject a wizard step published, by the file that published it.
    auto& registry = SubjectDebugRegistry::instance();
    std::vector<std::pair<std::string, lv_subject_t*>> published;
    for (const auto& [name, info] : registry.list_all()) {
        const std::string file = info.file ? info.file : "";
        if (file.find("ui/wizard/ui_wizard_") != std::string::npos &&
            file.find("ui/wizard/ui_wizard.cpp") == std::string::npos) {
            published.emplace_back(name, registry.lookup_by_name(name));
        }
    }
    REQUIRE_FALSE(published.empty());

    // The app's teardown, as a printer switch or shutdown runs it.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

    for (const auto& [name, subject] : published) {
        CAPTURE(name);
        CHECK(registry.lookup(subject) == nullptr);
        CHECK(registry.lookup_by_name(name) != subject);
        CHECK(lv_xml_get_subject(nullptr, name.c_str()) != subject);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a printer switch frees the printer identify step's cached rows",
                 "[wizard][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    ui_wizard_init_subjects();

    // Start from a fresh step: an earlier case may have left one with its rows parked.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain_until_empty();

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
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(lv_obj_get_child_count(sys_layer) == sys_children_before);
}
