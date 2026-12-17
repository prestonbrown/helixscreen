// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_update_queue.h"
#include "ui_wizard.h"
#include "ui_wizard_connection.h"
#include "ui_wizard_printer_identify.h"
#include "ui_wizard_telemetry.h"

#include "../lvgl_ui_test_fixture.h"
#include "../mocks/mock_mdns_discovery.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "static_panel_registry.h"

#include <memory>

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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "widgets a torn-down connection step leaves behind outlive its subjects safely",
                 "[wizard][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    ui_wizard_init_subjects();

    WizardConnectionStep* step = get_wizard_connection_step();
    step->init_subjects();
    step->set_mdns_discovery(std::make_unique<MockMdnsDiscovery>());
    lv_obj_t* root = step->create(test_screen());
    REQUIRE(root != nullptr);
    REQUIRE(lv_obj_find_by_name(root, "discovery_section") != nullptr);
    const lv_subject_t* discovery_active =
        lv_xml_get_subject(nullptr, "connection_discovery_active");
    REQUIRE(discovery_active != nullptr);

    // Process exit frees the step while its screen is still up; lv_deinit() deletes
    // the screen afterwards.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_xml_get_subject(nullptr, "connection_discovery_active") != discovery_active);
    lv_obj_delete(root);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a telemetry text re-seed and teardown leave no widget on the freed subject",
                 "[wizard][teardown]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;

    WizardTelemetryStep* step = get_wizard_telemetry_step();
    step->init_subjects();
    lv_obj_t* label = lv_label_create(test_screen());
    lv_label_bind_text(label, step->info_text_subject(), nullptr);
    const lv_subject_t* info_text = lv_xml_get_subject(nullptr, "telemetry_info_text");
    REQUIRE(info_text == step->info_text_subject());

    // The summary step seeds the same text again while the label is still bound.
    step->init_info_text_subject();

    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_xml_get_subject(nullptr, "telemetry_info_text") != info_text);
    lv_obj_delete(label);
}
