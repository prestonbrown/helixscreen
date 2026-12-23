// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_buffer_reading.cpp
 * @brief buffer_reading(): which sensor a view reads and what it shows.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/buffer_infos.h"
#include "buffer_reading.h"
#include "translation_loader.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::ClogMeterStatus;

TEST_CASE("buffer_reading: the system follows the lane feeding the toolhead", "[buffer][reading]") {
    // Unit 0 reads 0.9 (bias +0.8), unit 1 reads 0.3 (bias -0.4).
    AmsSystemInfo info = test::fps_units({0.9f, 0.3f}, 0.5f, /*current_slot=*/5);
    CHECK(buffer_reading(info, -1).unit == 1);
    CHECK(buffer_reading(info, -1).bias == Catch::Approx(-0.4f));

    SECTION("several lanes loaded, no single current slot: the first lane with a sensor") {
        info.current_slot = -1;
        const BufferReading r = buffer_reading(info, -1);
        CHECK(r.unit == 0);
        CHECK(r.bias == Catch::Approx(0.8f));
        CHECK(r.status == ClogMeterStatus::Ok);
    }

    SECTION("a unit's own view reads its own lane") {
        CHECK(buffer_reading(info, 0).unit == 0);
        CHECK(buffer_reading(info, 0).bias == Catch::Approx(0.8f));
    }

    SECTION("a unit without a sensor reads the lane feeding the toolhead") {
        info.units[0].buffer_health.reset();
        CHECK(buffer_reading(info, 0).unit == 1);
    }

    SECTION("a unit index past the end reads the system") {
        CHECK(buffer_reading(info, 7).unit == 1);
    }

    SECTION("the feeding lane on a switched buffer falls back to the first sensor") {
        // Unit 1 keeps a buffer but reports no pressure: a switched TurtleNeck.
        info.units[1].buffer_health = BufferHealth{};
        REQUIRE(info.units[1].buffer_health.has_value());
        REQUIRE_FALSE(info.units[1].buffer_health->fps_reported);
        REQUIRE(info.get_unit_position_for_slot(info.current_slot) == 1);
        CHECK(info.feeding_pressure_unit() == 0);
        CHECK(buffer_reading(info, -1).unit == 0);
        CHECK(info.pressure_sensor_bias() == Catch::Approx(0.8f));
    }
}

TEST_CASE("buffer_position: a pressure places against its set point", "[buffer][reading][fill]") {
    BufferReading r;
    r.source = BufferSource::Fps;
    r.gauge = BufferGauge::Fill;
    r.has_slider = true;
    r.target_pct = 40;
    r.value_pct = 40;
    CHECK(buffer_position(r) == 0.0f);
    r.value_pct = 100;
    CHECK(buffer_position(r) == Catch::Approx(1.0f));
    r.value_pct = 0;
    CHECK(buffer_position(r) == Catch::Approx(-1.0f));
    r.value_pct = 20;
    CHECK(buffer_position(r) == Catch::Approx(-0.5f));
    r.target_pct = -1; // no set point: 50% stands in
    r.value_pct = 75;
    CHECK(buffer_position(r) == Catch::Approx(0.5f));
    CHECK(buffer_position(BufferReading{}) == 0.0f);
}
