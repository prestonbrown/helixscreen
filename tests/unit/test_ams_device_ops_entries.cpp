// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_device_ops_entries.cpp
 * @brief The Device Operations rows that open Tool Map, Statistics and Path
 *        Sensors, and the Statistics row's maintenance-counter flag.
 */

#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_path_sensors_overlay.h"
#include "ui_ams_statistics_overlay.h"
#include "ui_ams_tool_map_overlay.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::get_ams_device_operations_overlay;

namespace {

nlohmann::json counters_frame(int blade_count) {
    return {{"save_variables",
             {{"variables",
               {{"mmu__revision", 1},
                {"mmu_statistics_swaps", {{"total_swaps", 40}}},
                {"mmu_statistics_counters",
                 {{"cutter_blade",
                   {{"count", blade_count},
                    {"limit", 4000},
                    {"warning", "Inspect/replace filament cutting blade"},
                    {"pause", false}}}}}}}}}};
}

class DeviceOpsEntriesFixture : public LVGLUITestFixture {
  public:
    DeviceOpsEntriesFixture() {
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().deinit_subjects();
        auto owned = std::make_unique<AmsBackendHappyHareTestHelper>();
        hh = owned.get();
        hh->initialize_test_gates(4);
        auto& ams = AmsState::instance();
        ams.set_backend(std::move(owned));
        ams.init_subjects(true);
        ams.sync_from_backend();
        auto& overlay = get_ams_device_operations_overlay();
        overlay.init_subjects();
        overlay.show(test_screen());
        settle();
    }

    ~DeviceOpsEntriesFixture() override {
        NavigationManager::instance().go_back();
        settle();
        helix::ui::destroy_static_panels();
        settle();
        AmsState::instance().set_backend(nullptr);
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(10);
    }

    static int subject_int(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    /// Runs the XML callback @p name as a tap on its row would.
    void tap(const char* name) {
        lv_event_cb_t cb = lv_xml_get_event_cb(nullptr, name);
        REQUIRE(cb != nullptr);
        cb(nullptr);
        settle();
    }

    AmsBackendHappyHareTestHelper* hh = nullptr;
};

} // namespace

TEST_CASE_METHOD(DeviceOpsEntriesFixture,
                 "device ops rows open Tool Map, Statistics and Path Sensors",
                 "[ams][device-ops][entries]") {
    auto& nav = NavigationManager::instance();

    tap("on_ams_tool_map_clicked");
    REQUIRE(ui::get_ams_tool_map_overlay().get_root() != nullptr);
    CHECK(nav.top_overlay() == ui::get_ams_tool_map_overlay().get_root());
    nav.go_back();
    settle();

    tap("on_ams_statistics_clicked");
    REQUIRE(ui::get_ams_statistics_overlay().get_root() != nullptr);
    CHECK(nav.top_overlay() == ui::get_ams_statistics_overlay().get_root());
    nav.go_back();
    settle();

    tap("on_ams_device_ops_path_sensors");
    REQUIRE(ui::get_ams_path_sensors_overlay().get_root() != nullptr);
    CHECK(nav.top_overlay() == ui::get_ams_path_sensors_overlay().get_root());
}

TEST_CASE_METHOD(DeviceOpsEntriesFixture,
                 "device ops Statistics row follows the backend's counters",
                 "[ams][device-ops][entries][statistics_row]") {
    // The row's subjects are named for XML, whatever the backend reports.
    for (const char* name : {"ams_device_ops_can_edit_tool_map", "ams_device_ops_has_statistics",
                             "ams_device_ops_counters_over", "ams_device_ops_counters_over_text",
                             "ams_path_sensors_summary"}) {
        CAPTURE(name);
        CHECK(lv_xml_get_subject(nullptr, name) != nullptr);
    }
    CHECK(subject_int("ams_device_ops_has_statistics") == 0);

    // Statistics arrive with a blade past its limit; the next data revision shows it.
    helix::test::feed_params(*hh, counters_frame(4001));
    AmsState::instance().bump_data_revision();
    settle();
    CHECK(subject_int("ams_device_ops_has_statistics") == 1);
    CHECK(subject_int("ams_device_ops_counters_over") == 1);
    CHECK_FALSE(std::string(lv_subject_get_string(
                                lv_xml_get_subject(nullptr, "ams_device_ops_counters_over_text")))
                    .empty());

    // The blade is replaced.
    helix::test::feed_params(*hh, counters_frame(0));
    AmsState::instance().bump_data_revision();
    settle();
    CHECK(subject_int("ams_device_ops_counters_over") == 0);

    // The backend goes away: the row and the flag go with it.
    helix::test::feed_params(*hh, counters_frame(4001));
    AmsState::instance().bump_data_revision();
    settle();
    REQUIRE(subject_int("ams_device_ops_counters_over") == 1);
    REQUIRE(subject_int("ams_device_ops_can_edit_tool_map") == 1);
    AmsState::instance().set_backend(nullptr);
    get_ams_device_operations_overlay().refresh();
    CHECK(subject_int("ams_device_ops_has_statistics") == 0);
    CHECK(subject_int("ams_device_ops_counters_over") == 0);
    CHECK(subject_int("ams_device_ops_can_edit_tool_map") == 0);
}
