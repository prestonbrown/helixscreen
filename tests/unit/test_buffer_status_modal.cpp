// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/buffer_infos.h"
#include "buffer_status_modal.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

// Test Wrapper — accesses private members via friend declaration

class TestableBufferStatusModal : public BufferStatusModal {
  public:
    using BufferStatusModal::populate;

    // Read subject values for assertions (LVGL getters take non-const pointers)
    int type_value() {
        return lv_subject_get_int(&type_subject_);
    }
    int show_meter_value() {
        return lv_subject_get_int(&show_meter_subject_);
    }
    int show_espooler_value() {
        return lv_subject_get_int(&show_espooler_subject_);
    }
    int show_flow_value() {
        return lv_subject_get_int(&show_flow_subject_);
    }
    int show_distance_value() {
        return lv_subject_get_int(&show_distance_subject_);
    }

    const char* unsupported_value() {
        return lv_subject_get_string(&unsupported_subject_);
    }
    const char* description_value() {
        return lv_subject_get_string(&description_subject_);
    }
    const char* value_value() {
        return lv_subject_get_string(&value_subject_);
    }
    int show_reading_value() {
        return lv_subject_get_int(&show_reading_subject_);
    }
    const char* espooler_value() {
        return lv_subject_get_string(&espooler_value_subject_);
    }
    const char* gear_sync_value() {
        return lv_subject_get_string(&gear_sync_value_subject_);
    }
    const char* flow_value() {
        return lv_subject_get_string(&flow_value_subject_);
    }
    const char* buffer_state_value() {
        return lv_subject_get_string(&state_subject_);
    }
    int show_feedback_value() {
        return lv_subject_get_int(&show_feedback_subject_);
    }
    const char* feedback_value() {
        return lv_subject_get_string(&feedback_value_subject_);
    }
    int flow_help_available_value() {
        return lv_subject_get_int(&flow_help_available_subject_);
    }
};

// Helpers

static helix::AmsSystemInfo make_hh_info() {
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::HAPPY_HARE;
    info.sync_feedback_bias = 0.15f;
    info.espooler_state = "rewind";
    info.spool_motor = helix::SpoolMotorAction::Rewinding;
    info.sync_drive = true;
    info.clog_detection = 2;
    info.sync_feedback_flow_rate = 95.0f;
    info.encoder_flow_rate = -1;
    return info;
}

constexpr const char* kExpandedText =
    "Expanded: the toolhead pulls filament faster than it arrives";
constexpr const char* kCompressedText = "Compressed: filament arrives faster than it is used";

static helix::AmsSystemInfo make_afc_info(int unit_count = 1) {
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::AFC;
    for (int i = 0; i < unit_count; ++i) {
        helix::AmsUnit unit;
        unit.unit_index = i;
        helix::BufferHealth bh;
        bh.fault_detection_enabled = true;
        bh.distance_to_fault = 12.5f;
        bh.state = "Advancing";
        bh.motion = helix::BufferMotion::Expanded;
        unit.buffer_health = bh;
        info.units.push_back(unit);
    }
    return info;
}

// Happy Hare populate

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal shows each Happy Hare field in its row",
                 "[modals][buffer_status]") {
    using Motor = helix::SpoolMotorAction;
    using Feedback = helix::BufferFeedback;
    struct Row {
        const char* state;
        Motor motor;
        bool sync_drive;
        float sync_flow;
        int encoder_flow;
        Feedback feedback;
        // nullptr: the row is hidden.
        const char *espooler, *gear_sync, *flow, *feedback_text;
        bool flow_help; // only the sync-feedback flow figure is explained
    };
    const Row row = GENERATE(Row{"rewind", Motor::Rewinding, true, 95, 80, Feedback::Expanded,
                                 "Rewinding", "Active", "95%", "Expanded", true},
                             Row{"assist", Motor::Assisting, false, -1, 80, Feedback::Inactive,
                                 "Assisting", "Inactive", "80%", "Inactive", false},
                             Row{"custom_state", Motor::Other, true, -1, -1, Feedback::None,
                                 "custom_state", "Active", nullptr, nullptr, false},
                             Row{"", Motor::None, true, 95, -1, Feedback::None, nullptr, "Active",
                                 "95%", nullptr, true});
    CAPTURE(row.state);
    TestableBufferStatusModal modal;
    auto info = make_hh_info();
    info.espooler_state = row.state;
    info.spool_motor = row.motor;
    info.sync_drive = row.sync_drive;
    info.sync_feedback_flow_rate = row.sync_flow;
    info.encoder_flow_rate = row.encoder_flow;
    info.buffer_feedback = row.feedback;
    modal.populate(info, 0);

    CHECK(modal.show_espooler_value() == (row.espooler != nullptr));
    CHECK(modal.show_flow_value() == (row.flow != nullptr));
    CHECK(modal.show_feedback_value() == (row.feedback_text != nullptr));
    CHECK(modal.flow_help_available_value() == row.flow_help);
    CHECK(std::string(modal.gear_sync_value()) == row.gear_sync);
    if (row.espooler) {
        CHECK(std::string(modal.espooler_value()) == row.espooler);
    }
    if (row.flow) {
        CHECK(std::string(modal.flow_value()) == row.flow);
    }
    if (row.feedback_text) {
        CHECK(std::string(modal.feedback_value()) == row.feedback_text);
    }
}

// AFC populate

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal shows an AFC buffer's state",
                 "[modals][buffer_status]") {
    using Motion = helix::BufferMotion;
    struct Row {
        const char* name;
        const char* state; // nullptr: no buffer health at all
        Motion motion;
        bool fault_detection, fps;
        int unit;
        const char* state_text;
        bool distance;
        const char* description;
    };
    const char* no_data = "No buffer data available";
    const Row row = GENERATE_COPY(
        Row{"advancing", "Advancing", Motion::Expanded, true, false, 0, kExpandedText, true, ""},
        Row{"trailing", "Trailing", Motion::Compressed, true, false, 0, kCompressedText, true, ""},
        Row{"unknown state", "Idle", Motion::Unknown, true, false, 0, "State: Idle", true, ""},
        Row{"empty state", "", Motion::Unknown, true, false, 0, "", true, ""},
        Row{"fault detection off", "Advancing", Motion::Expanded, false, false, 0, kExpandedText,
            false, ""},
        Row{"no buffer health", nullptr, Motion::Unknown, false, false, 0, no_data, false, ""},
        Row{"unit past the end", "Advancing", Motion::Expanded, true, false, 5, no_data, false, ""},
        Row{"no unit reads the first", "Advancing", Motion::Expanded, true, false, -1,
            kExpandedText, true, ""},
        // An FPS_PSF buffer gets the description Happy Hare does, beside AFC's own rows.
        Row{"FPS_PSF", "Advancing", Motion::Expanded, true, true, 0, kExpandedText, true,
            "Balanced"});
    INFO(row.name);
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);
    if (row.state) {
        auto& bh = *info.units[0].buffer_health;
        bh.state = row.state;
        bh.motion = row.motion;
        bh.fault_detection_enabled = row.fault_detection;
        if (row.fps) {
            bh.fps_value = bh.smoothed_fps = 0.505f;
            bh.fps_set_point = 0.5f;
            bh.fps_reported = true;
        }
    } else {
        info.units[0].buffer_health.reset();
    }
    modal.populate(info, row.unit);

    CHECK(std::string(modal.buffer_state_value()) == row.state_text);
    CHECK(modal.show_distance_value() == row.distance);
    if (row.unit <= 0 && row.state) {
        CHECK(modal.type_value() == 2);
        CHECK(modal.show_meter_value() == 1); // a switched buffer's three places
        CHECK(std::string(modal.description_value()) == row.description);
    }
    if (row.unit == -1) {
        CHECK(modal.show_reading_value() == 1);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "BufferStatusModal with no unit reads the lane feeding the toolhead",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    helix::AmsSystemInfo info = helix::test::fps_units({0.9f, 0.3f}, 0.5f, 5);
    info.type = helix::AmsType::OPENAMS;
    modal.populate(info, -1);
    CHECK(modal.type_value() == 3);
    CHECK(std::string(modal.value_value()) == "FPS 30%");
    CHECK(std::string(modal.description_value()) == "Running tight");
}

// Unknown AMS type

// Systems with no buffer hardware at all

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal explains itself on a system with no buffer",
                 "[modals][buffer_status]") {
    // Stock CFS (and AD5X IFS, tool changers, ACE, Snapmaker, QIDI) report no
    // buffer or flow data whatsoever. Every body section in the XML binds hidden
    // unless buf_type is 1, 2 or 3, so without a message the dialog renders as a
    // title and a button row over an empty box - which is exactly what a K2 Plus
    // owner saw. The modal is reachable from the AMS panel as well as the home
    // tile, so it has to answer for itself rather than lean on the tile's gate.
    TestableBufferStatusModal modal;
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::CFS;

    modal.populate(info, 0);

    CHECK(modal.type_value() == 0);
    CHECK(modal.show_meter_value() == 0);
    CHECK(std::string(modal.unsupported_value()).empty() == false);

    // The subjects outlive one modal, so a real buffer has to clear the notice.
    modal.populate(make_hh_info(), 0);
    CHECK(std::string(modal.unsupported_value()).empty());
}
