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
    const char* target_value() {
        return lv_subject_get_string(&target_subject_);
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
    const char* fault_distance_value() {
        return lv_subject_get_string(&fault_distance_subject_);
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

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate HH with bias",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    SECTION("positive bias shows loose description") {
        info.sync_feedback_bias = 0.15f;
        modal.populate(info, 0);

        REQUIRE(modal.type_value() == 1);
        REQUIRE(modal.show_meter_value() == 1);
        REQUIRE(std::string(modal.description_value()) == "Running loose");
        REQUIRE(std::string(modal.value_value()) == "Sync +15%");
    }

    SECTION("negative bias shows pulling tight") {
        info.sync_feedback_bias = -0.3f;
        modal.populate(info, 0);

        REQUIRE(std::string(modal.description_value()) == "Running tight");
    }

    SECTION("near-zero bias shows balanced") {
        info.sync_feedback_bias = 0.01f;
        modal.populate(info, 0);

        REQUIRE(std::string(modal.description_value()) == "Balanced");
    }

    SECTION("exactly -0.02 is still balanced (abs < 0.02)") {
        info.sync_feedback_bias = -0.019f;
        modal.populate(info, 0);

        REQUIRE(std::string(modal.description_value()) == "Balanced");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate HH without bias",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();
    info.sync_feedback_bias = -2.0f; // unavailable (default)

    modal.populate(info, 0);

    REQUIRE(modal.type_value() == 1);
    REQUIRE(modal.show_meter_value() == 0);
    REQUIRE(std::string(modal.description_value()) == "");
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate HH bias boundary at -1.5",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    SECTION("exactly -1.5 is no-bias (> not >=)") {
        info.sync_feedback_bias = -1.5f;
        modal.populate(info, 0);
        REQUIRE(modal.show_meter_value() == 0);
    }

    SECTION("just above -1.5 has bias") {
        info.sync_feedback_bias = -1.49f;
        modal.populate(info, 0);
        REQUIRE(modal.show_meter_value() == 1);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate HH espooler states",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    SECTION("rewind") {
        info.espooler_state = "rewind";
        info.spool_motor = helix::SpoolMotorAction::Rewinding;
        modal.populate(info, 0);
        REQUIRE(modal.show_espooler_value() == 1);
        REQUIRE(std::string(modal.espooler_value()) == "Rewinding");
    }

    SECTION("assist") {
        info.espooler_state = "assist";
        info.spool_motor = helix::SpoolMotorAction::Assisting;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.espooler_value()) == "Assisting");
    }

    SECTION("unknown state passes through raw") {
        info.espooler_state = "custom_state";
        info.spool_motor = helix::SpoolMotorAction::Other;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.espooler_value()) == "custom_state");
    }

    SECTION("empty hides row") {
        info.espooler_state = "";
        info.spool_motor = helix::SpoolMotorAction::None;
        modal.populate(info, 0);
        REQUIRE(modal.show_espooler_value() == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate HH gear sync",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    SECTION("sync active") {
        info.sync_drive = true;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.gear_sync_value()) == "Active");
    }

    SECTION("sync inactive") {
        info.sync_drive = false;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.gear_sync_value()) == "Inactive");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate HH flow rate",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    SECTION("sync feedback flow rate preferred") {
        info.sync_feedback_flow_rate = 95.0f;
        info.encoder_flow_rate = 80;
        modal.populate(info, 0);
        REQUIRE(modal.show_flow_value() == 1);
        REQUIRE(std::string(modal.flow_value()) == "95%");
    }

    SECTION("encoder flow rate as fallback") {
        info.sync_feedback_flow_rate = -1;
        info.encoder_flow_rate = 80;
        modal.populate(info, 0);
        REQUIRE(modal.show_flow_value() == 1);
        REQUIRE(std::string(modal.flow_value()) == "80%");
    }

    SECTION("no flow rate hides row") {
        info.sync_feedback_flow_rate = -1;
        info.encoder_flow_rate = -1;
        modal.populate(info, 0);
        REQUIRE(modal.show_flow_value() == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal names the feedback buffer's state",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    SECTION("steering: the buffer's own words") {
        info.buffer_feedback = helix::BufferFeedback::Expanded;
        modal.populate(info, 0);
        CHECK(modal.show_feedback_value() == 1);
        CHECK(std::string(modal.feedback_value()) == "Expanded");
    }

    SECTION("enabled but not steering") {
        info.buffer_feedback = helix::BufferFeedback::Inactive;
        modal.populate(info, 0);
        CHECK(std::string(modal.feedback_value()) == "Inactive");
    }

    SECTION("no feedback buffer hides the row") {
        info.buffer_feedback = helix::BufferFeedback::None;
        modal.populate(info, 0);
        CHECK(modal.show_feedback_value() == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal explains only the sync-feedback flow figure",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_hh_info();

    info.sync_feedback_flow_rate = 95.0f;
    modal.populate(info, 0);
    CHECK(modal.flow_help_available_value() == 1);

    // An encoder's flow figure is a different measurement.
    info.sync_feedback_flow_rate = -1;
    info.encoder_flow_rate = 80;
    modal.populate(info, 0);
    CHECK(modal.flow_help_available_value() == 0);
}

// AFC populate

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate AFC with buffer health",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);

    modal.populate(info, 0);

    REQUIRE(modal.type_value() == 2);
    REQUIRE(modal.show_meter_value() == 1); // a switched buffer's three places
    REQUIRE(std::string(modal.buffer_state_value()) == kExpandedText);
    REQUIRE(modal.show_distance_value() == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate AFC state translations",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);

    SECTION("Advancing") {
        info.units[0].buffer_health->state = "Advancing";
        info.units[0].buffer_health->motion = helix::BufferMotion::Expanded;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.buffer_state_value()) == kExpandedText);
    }

    SECTION("Trailing") {
        info.units[0].buffer_health->state = "Trailing";
        info.units[0].buffer_health->motion = helix::BufferMotion::Compressed;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.buffer_state_value()) == kCompressedText);
    }

    SECTION("unknown state shows raw with prefix") {
        info.units[0].buffer_health->state = "Idle";
        info.units[0].buffer_health->motion = helix::BufferMotion::Unknown;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.buffer_state_value()) == "State: Idle");
    }

    SECTION("empty state sets empty string") {
        info.units[0].buffer_health->state = "";
        info.units[0].buffer_health->motion = helix::BufferMotion::Unknown;
        modal.populate(info, 0);
        REQUIRE(std::string(modal.buffer_state_value()) == "");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate AFC fault detection off",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);
    info.units[0].buffer_health->fault_detection_enabled = false;

    modal.populate(info, 0);

    REQUIRE(modal.show_distance_value() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate AFC no buffer health",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);
    info.units[0].buffer_health = std::nullopt;

    modal.populate(info, 0);

    REQUIRE(std::string(modal.buffer_state_value()) == "No buffer data available");
    REQUIRE(modal.show_distance_value() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate AFC out-of-range unit",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);

    SECTION("unit index too high") {
        modal.populate(info, 5);
        REQUIRE(std::string(modal.buffer_state_value()) == "No buffer data available");
    }

    SECTION("no unit reads the first unit's rows") {
        modal.populate(info, -1);
        REQUIRE(std::string(modal.buffer_state_value()) == kExpandedText);
    }
}

// Unknown AMS type

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal populate unknown type",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::NONE;

    modal.populate(info, 0);

    REQUIRE(modal.type_value() == 0);
    REQUIRE(modal.show_meter_value() == 0);
}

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
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "BufferStatusModal clears the unsupported notice for a real buffer",
                 "[modals][buffer_status]") {
    // The subjects are static and outlive any one modal, so a notice left from a
    // previous open would sit underneath a supported backend's body.
    TestableBufferStatusModal modal;

    helix::AmsSystemInfo none_info;
    none_info.type = helix::AmsType::CFS;
    modal.populate(none_info, 0);
    REQUIRE(std::string(modal.unsupported_value()).empty() == false);

    auto hh = make_hh_info();
    hh.sync_feedback_bias = 0.15f;
    modal.populate(hh, 0);

    CHECK(modal.type_value() == 1);
    CHECK(std::string(modal.unsupported_value()).empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal shows a pressure sensor's reading",
                 "[buffer_status_modal][openams]") {
    TestableBufferStatusModal modal;
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::OPENAMS;
    helix::AmsUnit unit;
    helix::BufferHealth fps;
    fps.fps_value = fps.smoothed_fps = 0.62f;
    fps.fps_set_point = 0.5f;
    fps.fps_reported = true;
    unit.buffer_health = fps;
    info.units.push_back(unit);

    modal.populate(info, 0);

    CHECK(modal.type_value() == 3);
    CHECK(std::string(modal.unsupported_value()).empty());

    SECTION("with a set_point: meter, description and target") {
        CHECK(modal.show_meter_value() == 1);
        CHECK(std::string(modal.description_value()) == "Running loose");
        CHECK(std::string(modal.value_value()) == "FPS 62%");
        CHECK(std::string(modal.target_value()) == "target 50%");
    }

    SECTION("under set_point the filament is pulling tight") {
        info.units[0].buffer_health->smoothed_fps = 0.3f;
        modal.populate(info, 0);
        CHECK(std::string(modal.description_value()) == "Running tight");
    }

    SECTION("without a set_point: the reading alone, no meter") {
        info.units[0].buffer_health->fps_set_point = -1.0f;
        modal.populate(info, 0);
        CHECK(modal.type_value() == 3);
        CHECK(modal.show_meter_value() == 0);
        CHECK(std::string(modal.description_value()).empty());
        CHECK(std::string(modal.value_value()) == "Pressure: 62%");
        CHECK(std::string(modal.target_value()).empty());
    }

    SECTION("a buffer with no pressure reading stays unsupported") {
        info.units[0].buffer_health->fps_reported = false;
        modal.populate(info, 0);
        CHECK(modal.type_value() == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal draws the meter for an AFC FPS_PSF buffer",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = make_afc_info();
    auto& bh = *info.units[0].buffer_health;

    SECTION("switched TurtleNeck: the meter snapped to its place, its state in the rows") {
        modal.populate(info, 0);
        CHECK(modal.type_value() == 2);
        CHECK(modal.show_meter_value() == 1);
        CHECK(std::string(modal.description_value()).empty());
    }

    SECTION("FPS_PSF: meter and the same description Happy Hare gets") {
        bh.fps_value = bh.smoothed_fps = 0.505f;
        bh.fps_set_point = 0.5f;
        bh.fps_reported = true;
        modal.populate(info, 0);
        CHECK(modal.type_value() == 2);
        CHECK(modal.show_meter_value() == 1);
        CHECK(std::string(modal.description_value()) == "Balanced");
        // AFC's own rows stay.
        CHECK(std::string(modal.buffer_state_value()) == kExpandedText);
        CHECK(modal.show_distance_value() == 1);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "BufferStatusModal with no unit reads the lane feeding the toolhead",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;

    SECTION("OpenAMS, two lanes") {
        helix::AmsSystemInfo info = helix::test::fps_units({0.9f, 0.3f}, 0.5f, 5);
        info.type = helix::AmsType::OPENAMS;
        modal.populate(info, -1);
        CHECK(modal.type_value() == 3);
        CHECK(std::string(modal.value_value()) == "FPS 30%");
        CHECK(std::string(modal.description_value()) == "Running tight");
    }

    SECTION("AFC switched buffer: its rows still read, beside its reading") {
        auto info = make_afc_info();
        modal.populate(info, -1);
        CHECK(modal.type_value() == 2);
        CHECK(std::string(modal.buffer_state_value()) == kExpandedText);
        CHECK(modal.show_reading_value() == 1);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal all-units view describes the sensor's unit",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    auto info = helix::test::fps_units({0.5f, 0.5f}, 0.5f, /*current_slot=*/5);
    info.type = helix::AmsType::AFC;
    info.units[0].buffer_health.reset();
    info.units[1].buffer_health->state = "Trailing";
    info.units[1].buffer_health->motion = helix::BufferMotion::Compressed;

    modal.populate(info, -1);

    REQUIRE(std::string(modal.buffer_state_value()) == kCompressedText);
}
