// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_maintenance.cpp
 * @brief The maintenance tile's wiring of maintenance_tile_layout.h: rung and parts per box, the
 *        square ring and the total line.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/tile_boxes.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "panel_widget_manager.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/maintenance_model.h"
#include "src/ui/panel_widgets/maintenance_widget.h"
#include "theme_manager.h"
#include "xml_registration.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;
using test::Box;
using test::kCell;
using test::kFull;
using test::kStrip;
using test::kWide;

namespace {

struct MaintenanceTileFixture : public LVGLUITestFixture {
    MaintenanceTileFixture() {
        theme_manager_refresh_layout_constants(lv_display_get_default());
        helix::unregister_idle_xml_components();
        StaticSubjectRegistry::instance().deinit_one("MaintenanceModelSubjects");
        PanelWidgetManager::instance().init_widget_subjects();
        identify_printer();
    }
    ~MaintenanceTileFixture() override {
        StaticSubjectRegistry::instance().deinit_one("MaintenanceModelSubjects");
        drain();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// A running print's duration, seeded so the first reading only sets the baseline.
    void seed_print(int seconds) {
        lv_subject_t* d = state().print_state().get_print_duration_subject();
        const int base = lv_subject_get_int(d) + 7;
        lv_subject_set_int(d, base);
        drain();
        lv_subject_set_int(d, base + seconds);
        drain();
    }

    /// Discovery has run on an enclosed printer, so the meters take their defaults.
    void identify_printer() {
        PrinterDiscovery hw;
        hw.parse_objects(json::array({"extruder", "controller_fan board"}));
        state().set_hardware(hw);
        state().capabilities_state().set_has_chamber_filter_fan(true);
        drain();
    }
};

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o))
            return false;
    }
    return true;
}

bool shown(PanelWidgetHarness<MaintenanceWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return shown(obj);
}

} // namespace

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: each box lands on its rung and shows its own parts",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");

    struct Row {
        Box box;
        std::vector<const char*> drawn, absent;
    };
    const std::vector<Row> rows = {
        {kStrip, {"mt_strip"}, {"mt_ring", "mt_full"}},
        {kCell, {"mt_ring", "mt_ring_name"}, {"mt_list", "mt_strip"}},
        {kWide, {"mt_ring", "mt_list", "mt_list_row_2"}, {"mt_ring_name"}},
        {kFull, {"mt_full", "mt_row_0", "mt_total"}, {"mt_main"}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.box.w, row.box.h);
        h.resize(1, 1, row.box.w, row.box.h);
        CHECK(subject_int("maintenance_rung") == static_cast<int>(row.box.rung));
        for (const char* name : row.drawn) {
            INFO(name);
            CHECK(shown(h, name));
        }
        for (const char* name : row.absent) {
            INFO(name);
            CHECK_FALSE(shown(h, name));
        }
    }
}

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: a meter turned off leaves its rows, not the rung",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");
    h.resize(1, 1, kWide.w, kWide.h);
    for (int i = 2; i < maintenance::kMeterCount; ++i)
        maintenance_model::set_interval_choice(i, 0);
    drain();
    CHECK_FALSE(shown(h, "mt_list_row_2"));
    CHECK(shown(h, "mt_list_row_0"));
    CHECK(subject_int("maintenance_rung") == static_cast<int>(kWide.rung));
}

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: ranked rows show the most due, and the rung does not move",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");
    h.resize(1, 1, kFull.w, kFull.h);
    const int rung = subject_int("maintenance_rung");
    const int nozzle = static_cast<int>(maintenance::MeterId::Nozzle);
    maintenance_model::set_interval_choice(nozzle, maintenance::interval_choice_index(25));
    lv_subject_t* row = lv_xml_get_subject(nullptr, "maintenance_r0_name");
    REQUIRE(row != nullptr);
    seed_print(3600 * 20);
    CHECK(std::string(lv_subject_get_string(row)) == "Nozzle");
    CHECK(subject_int("maintenance_rung") == rung);
}

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: a box draws the same parts whatever it was before",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");
    for (int w : {test::kTileCellW, test::kTileWideW}) {
        INFO(w);
        CHECK(h.unsettled_boxes(box_sweep(w, w, 40, 240)) == std::vector<std::string>{});
    }
}
