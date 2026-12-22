// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_detail_buffer_box.cpp
 * @brief What the path canvas's buffer box draws: which reading, its label,
 *        and the severity its tint comes from.
 */

#include "ui_ams_detail.h"

#include "../test_helpers/buffer_infos.h"
#include "afc_status_parse.h"
#include "buffer_reading.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::ams_detail_buffer_box;

TEST_CASE("buffer box: the whole-backend view reads the lane feeding the toolhead",
          "[ams][buffer][path]") {
    AmsSystemInfo info = test::fps_units({0.9f, 0.3f}, 0.5f, /*current_slot=*/5);
    const auto box = ams_detail_buffer_box(info, -1);
    CHECK(box.present);
    CHECK(std::string(box.label) == "FPS");
    CHECK(box.bias == Catch::Approx(-0.4f));
    CHECK(box.fault == 0); // off center is normal operation

    SECTION("a unit's own view reads its own lane") {
        const auto own = ams_detail_buffer_box(info, 0);
        CHECK(own.bias == Catch::Approx(0.8f));
        CHECK(own.fault == 0);
    }
}

TEST_CASE("buffer box: no set point draws the FPS box untinted", "[ams][buffer][path]") {
    const auto box = ams_detail_buffer_box(test::fps_units({0.62f}, -1.0f), -1);
    CHECK(box.present);
    CHECK(std::string(box.label) == "FPS");
    CHECK(box.bias == -2.0f);
    CHECK(box.fault == -1);
}

// distance_to_fault counts DOWN to a fault: small is danger, negative is a
// stopped timer. Values are the HELIX_MOCK_BUFFER_STATE table's.
TEST_CASE("buffer box: the AFC fault countdown tints like the clog meter", "[ams][buffer][path]") {
    struct Row {
        float distance;
        float sensitivity;
        bool detection;
        int fault;
    };
    // The threshold is (11 - sensitivity) * 10 mm: 40mm at 7, 100mm at 1.
    for (const Row& row : {
             Row{-100.0f, 7.0f, true, 0}, // timer stopped
             Row{40.0f, 7.0f, true, 0},   // at the threshold: 0% danger
             Row{25.0f, 7.0f, true, 0},   // 37.5%, below the meter's danger mark
             Row{10.0f, 7.0f, true, 1},   // 75%: on the danger mark
             Row{5.0f, 7.0f, true, 2},    // 87.5%: fault imminent
             Row{60.0f, 7.0f, true, 0},   // just reset, above the threshold
             Row{15.0f, 1.0f, true, 2},   // 100mm threshold: 85% danger
             Row{15.0f, 7.0f, true, 0},   // 40mm threshold: 62.5%
             Row{1.0f, 7.0f, false, 0},   // detection off
         }) {
        CAPTURE(row.distance, row.sensitivity, row.detection);
        AmsSystemInfo info = test::fps_units({0.5f});
        auto& h = *info.units[0].buffer_health;
        h.fault_detection_enabled = row.detection;
        h.error_sensitivity = row.sensitivity;
        h.distance_to_fault = row.distance;
        CHECK(ams_detail_buffer_box(info, -1).fault == row.fault);
    }
}

TEST_CASE("buffer box: Happy Hare sync feedback", "[ams][buffer][path]") {
    AmsSystemInfo info;
    info.type = AmsType::HAPPY_HARE;
    info.sync_feedback_state = "tension";
    info.system_buffer_motion = BufferMotion::Expanded;
    info.sync_feedback_bias = -0.8f;
    const auto box = ams_detail_buffer_box(info, -1);
    CHECK(box.present);
    CHECK(box.state == 2);
    CHECK(std::string(box.label) == "BUF");
    CHECK(box.fault == 0);

    SECTION("at the end stop it warns") {
        info.sync_feedback_bias = -0.95f;
        CHECK(ams_detail_buffer_box(info, -1).fault == 1);
    }
}

// A multi-unit AFC whose only sensor is on unit 1: the all-units box takes its
// state from that unit, the same one the modal describes.
static AmsSystemInfo sensor_on_unit_1() {
    AmsSystemInfo info = test::fps_units({0.5f, 0.5f}, 0.5f, /*current_slot=*/5);
    info.type = AmsType::AFC;
    info.units[0].buffer_health.reset();
    info.units[1].buffer_health->state = "Advancing";
    info.units[1].buffer_health->motion = BufferMotion::Expanded;
    return info;
}

TEST_CASE("buffer box: AFC's words draw the buffer's real shape", "[ams][buffer][path][afc]") {
    AmsSystemInfo info = sensor_on_unit_1();
    for (const auto& [word, state] : {std::pair{"Advancing", 2}, {"Trailing", 1}, {"Neutral", 0}}) {
        info.units[1].buffer_health->motion = afc::buffer_motion(word);
        CHECK(ams_detail_buffer_box(info, 1).state == state);
    }
}

TEST_CASE("buffer box: a one-sided pressure places against its set point",
          "[ams][buffer][path][fill]") {
    auto box_of = [](float pressure, bool loaded = true, float set_point = 0.5f) {
        return ams_detail_buffer_box(
            test::fps_units({pressure}, set_point, -1, /*compression_only=*/true, loaded), -1);
    };

    SECTION("inside the rails: placed against the set point, untinted") {
        for (float pressure : {0.2f, 0.5f, 0.8f}) {
            const auto box = box_of(pressure);
            CHECK(box.present);
            CHECK(std::string(box.label) == "FPS");
            CHECK(box.bias == Catch::Approx((pressure - 0.5f) / 0.5f));
            CHECK(box.fault == -1);
        }
    }
    SECTION("the rails warn, and nothing faults") {
        CHECK(box_of(0.90f).bias == Catch::Approx(0.8f));
        CHECK(box_of(0.90f).fault == 1);
        CHECK(box_of(0.03f).fault == 1);
        CHECK(box_of(0.03f, /*loaded=*/false).fault == -1);
    }
    SECTION("no set point still warns at a rail") {
        CHECK(box_of(0.97f, true, -1.0f).fault == 1);
        CHECK(box_of(0.60f, true, -1.0f).fault == -1);
    }
}
