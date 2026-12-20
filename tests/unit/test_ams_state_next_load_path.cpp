// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What AmsState publishes from the backend that Happy Hare's status feeds: the
// spool staged for the next load, the route's sensors, and what a backend going
// away leaves behind.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "../test_helpers/registered_backend.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendHappyHareTestHelper;
using helix::AmsState;
using helix::test::RegisteredBackend;

TEST_CASE_METHOD(LVGLTestFixture, "AmsState publishes the spool staged for the next load",
                 "[ams][ams_state][next_load]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    RegisteredBackend<AmsBackendHappyHareTestHelper> hh;
    hh->initialize_test_gates(4);
    const auto text = [&] {
        return std::string(lv_subject_get_string(ams.get_next_load_text_subject()));
    };

    CHECK(lv_subject_get_int(ams.get_next_load_spool_subject()) == 0);
    CHECK(text().empty());

    hh->test_parse_mmu_state({{"pending_spool_id", 12}});
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_next_load_spool_subject()) == 12);
    CHECK(text().find("#12") != std::string::npos);

    hh->test_parse_mmu_state({{"pending_spool_id", -1}});
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_next_load_spool_subject()) == 0);
    CHECK(text().empty());
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState publishes the route's sensors from the backend",
                 "[ams][ams_state][path_sensors]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    RegisteredBackend<AmsBackendHappyHareTestHelper> hh;
    hh->initialize_test_gates(4);
    REQUIRE(ams.path_sensors().empty());

    hh->test_parse_mmu_state(
        {{"gate", 0},
         {"filament_pos", 10},
         {"sensors", {{"mmu_shared_exit", true}, {"extruder", true}, {"toolhead", true}}}});
    ams.sync_from_backend();
    const auto& sensors = ams.path_sensors();
    const auto toolhead =
        std::find_if(sensors.begin(), sensors.end(),
                     [](const helix::PathSensor& s) { return s.id == "toolhead"; });
    REQUIRE(toolhead != sensors.end());
    CHECK(toolhead->state == helix::PathSensorState::Triggered);
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState drops the path sensors with their backend",
                 "[ams][ams_state][path_sensors][reset_subjects]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    {
        RegisteredBackend<AmsBackendHappyHareTestHelper> hh;
        hh->initialize_test_gates(4);
        hh->test_parse_mmu_state(
            {{"gate", 0}, {"filament_pos", 10}, {"sensors", {{"toolhead", true}}}});
        ams.sync_from_backend();
        REQUIRE(lv_subject_get_int(ams.get_path_sensor_count_subject()) > 0);
        REQUIRE_FALSE(ams.path_truth_route().empty());
    }
    ams.clear_backends();
    CHECK(lv_subject_get_int(ams.get_path_sensor_count_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_path_sensor_conflict_subject()) == 0);
    CHECK(ams.path_sensors().empty());
    CHECK(ams.path_truth_route().empty());
    CHECK(ams.path_truth_slot() == -1);
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AmsState clears the toolchange line and bowden path with its backend",
                 "[ams][ams_state][reset_subjects]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    {
        RegisteredBackend<AmsBackendHappyHareTestHelper> hh;
        hh->initialize_test_gates(4);
        ams.set_pending_target_slot(2);
        helix::ui::UpdateQueue::instance().drain();
        lv_subject_set_int(ams.get_path_bowden_progress_subject(), 40);
        REQUIRE(lv_subject_get_int(ams.get_toolchange_next_shown_subject()) == 1);
    }
    ams.clear_backends();
    CHECK(std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject())).empty());
    CHECK(lv_subject_get_int(ams.get_toolchange_next_shown_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_toolchange_next_color_subject()) ==
          static_cast<int>(helix::kNoFilamentPaint));
    CHECK(lv_subject_get_int(ams.get_path_bowden_progress_subject()) == -1);
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AmsState names its path-sensor, next-load and clog peak subjects for XML",
                 "[ams][ams_state][xml_subjects]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    for (const char* name :
         {"ams_path_sensor_count", "ams_path_sensor_conflict", "ams_path_sensors_version",
          "toolchange_next_text", "toolchange_next_color", "toolchange_next_shown",
          "ams_next_load_spool", "ams_next_load_text", "ams_next_load_text_short",
          "clog_meter_peak_lo_pct"}) {
        CAPTURE(name);
        CHECK(lv_xml_get_subject(nullptr, name) != nullptr);
    }
    ams.deinit_subjects();
}
