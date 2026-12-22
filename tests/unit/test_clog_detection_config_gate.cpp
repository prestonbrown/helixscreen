// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_clog_detection_config_gate.cpp
 * @brief Backend gating for the clog detection config modal (#1155).
 *
 * MMU_TEST_CONFIG is a Happy Hare command, so a command goes out only for a backend that names
 * one, and the XML mode and length sections hide on the same signal.
 */

#include "../test_fixtures.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_state.h"
#include "clog_detection_config_modal.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <string>

#include "../catch_amalgamated.hpp"

// 1. The gcode decision itself

TEST_CASE("Save sends a detection-mode command for what the user changed", "[clog][gate]") {
    // Before the connect-time query names a version, the pre-3.42 names.
    helix::AmsBackendHappyHare hh(nullptr, nullptr);
    struct Row {
        int mode, original_mode;
        float length, original_length;
        const char* command; // nullptr: nothing goes out
    };
    const Row rows[] = {
        {1, 1, 20.0f, 20.0f, nullptr},
        {1, 1, 15.0f, 20.0f,
         "MMU_TEST_CONFIG enable_clog_detection=1 mmu_calibration_clog_length=15.0"},
        {1, 1, 0.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=1"},
        // Switched to manual without touching the length: the mode alone.
        {1, 2, 20.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=1"},
        // Auto and off never carry a length.
        {2, 1, 12.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=2"},
        {0, 1, 15.0f, 20.0f, "MMU_TEST_CONFIG enable_clog_detection=0"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mode, row.original_mode, row.length, row.original_length);
        const auto sent = ClogDetectionConfigModal::detection_save_gcode(
            &hh, row.mode, row.original_mode, row.length, row.original_length);
        CHECK(sent.value_or("") == (row.command ? row.command : ""));
    }
}

TEST_CASE("Detection-mode gcode is never emitted for backends without the setting",
          "[clog][gate]") {
    // AFC is the reported case (#1155): its nearest analogue is the buffer's
    // error_sensitivity, which is not a detection length, so there is no
    // drop-in mapping and sending nothing is correct.
    helix::AmsBackendAfc afc(nullptr, nullptr);
    for (int mode : {0, 1, 2}) {
        CAPTURE(mode);
        REQUIRE_FALSE(ClogDetectionConfigModal::build_detection_mode_gcode(&afc, mode, 12.0f));
        REQUIRE_FALSE(ClogDetectionConfigModal::build_detection_mode_gcode(nullptr, mode, 0.0f));
    }
}

// 2. The UI half — the XML sections hide on the same signal

TEST_CASE_METHOD(XMLTestFixture, "Clog config hides mode/length when the backend has no gcode",
                 "[clog][gate][xml]") {
    // Constructing the modal registers clog_cfg_* subjects and the button
    // callbacks into the global XML scope; the component must be created after.
    ClogDetectionConfigModal modal("clog_detection", "home");

    REQUIRE(register_component("components/clog_detection_config_modal"));

    lv_obj_t* dlg = create_component("clog_detection_config_modal");
    REQUIRE(dlg != nullptr);

    lv_obj_t* mode_section = lv_obj_find_by_name(dlg, "mode_section");
    lv_obj_t* det_length_section = lv_obj_find_by_name(dlg, "det_length_section");
    REQUIRE(mode_section != nullptr);
    REQUIRE(det_length_section != nullptr);

    // The subject name in the XML must be the one the modal actually registers.
    lv_subject_t* supported = lv_xml_get_subject(nullptr, "clog_cfg_mode_supported");
    REQUIRE(supported != nullptr);

    for (const int on : {0, 1}) {
        CAPTURE(on);
        lv_subject_set_int(supported, on);
        lv_obj_update_layout(dlg);
        CHECK(lv_obj_is_hidden(mode_section) == !on);
        CHECK(lv_obj_is_hidden(det_length_section) == !on);
    }

    // Tear the widget tree down before `modal` (and its subjects) go out of
    // scope — the bindings above observe subjects the modal owns.
    lv_obj_delete(dlg);
}

TEST_CASE_METHOD(XMLTestFixture, "Clog config hides the danger threshold for a motion sensor",
                 "[clog][gate][xml][motion][1823]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    ClogDetectionConfigModal modal("clog_detection", "home");
    REQUIRE(register_component("components/clog_detection_config_modal"));
    lv_obj_t* dlg = create_component("clog_detection_config_modal");
    REQUIRE(dlg != nullptr);
    lv_obj_t* threshold = lv_obj_find_by_name(dlg, "threshold_section");
    REQUIRE(threshold != nullptr);
    lv_subject_t* mode = ams.get_clog_meter_mode_subject();

    lv_subject_set_int(mode, 4); // Motion: a state has no danger band
    CHECK(lv_obj_is_hidden(threshold));
    lv_subject_set_int(mode, 1); // Encoder
    CHECK_FALSE(lv_obj_is_hidden(threshold));

    lv_obj_delete(dlg);
    lv_subject_set_int(mode, 0);
}
