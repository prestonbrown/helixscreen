// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief BufferTrace: a 60 s step history of one buffer's bias.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/buffer_infos.h"
#include "buffer_reading.h"
#include "translation_loader.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
BufferReading fill(int pct, ui::ClogMeterStatus status = ui::ClogMeterStatus::Ok) {
    BufferReading r;
    r.source = BufferSource::Fps;
    r.gauge = BufferGauge::Fill;
    r.has_slider = true;
    r.value_pct = pct;
    r.target_pct = 50;
    r.status = status;
    return r;
}
} // namespace

TEST_CASE("BufferTrace: a reading holds until the next, into the window, and then expires",
          "[buffer][trace][fill]") {
    BufferTrace t;
    t.record(1000, true, 0.1f);
    t.record(31000, true, -0.4f);
    const auto w = t.window(61000);
    REQUIRE(w.size() == 2);
    CHECK(w[0].t_ms == 1000);
    CHECK(w[1].t_ms == 31000);
    // Once the first leaves the window, the second is what was held at its start.
    const auto later = t.window(91000);
    REQUIRE(later.size() == 1);
    CHECK(later[0].t_ms == 31000);
    CHECK(later[0].bias == -0.4f);

    // A reading that never changes holds across the whole window.
    const auto held = t.window(200000);
    REQUIRE(held.size() == 1);
    CHECK(held[0].t_ms == 200000 - BufferTrace::kWindowMs);
    CHECK(held[0].bias == -0.4f);
    CHECK(held[0].valid);

    BufferTrace old;
    old.record(0, true, 0.1f);
    old.record(10000, true, 0.2f);
    old.record(70001, true, 0.3f);
    CHECK(old.size() == 2); // 0 is gone; 10000 is held into [10001, 70001]

    // The value held into the window keeps its gauge and severity.
    BufferTrace gauge;
    gauge.record(0, fill(77, ui::ClogMeterStatus::Warning));
    const auto g = gauge.window(200000);
    REQUIRE(g.size() == 1);
    CHECK(g[0].gauge == BufferGauge::Fill);
    CHECK(g[0].fill_pct == 77);
    CHECK(g[0].status == ui::ClogMeterStatus::Warning);
}

TEST_CASE("BufferTrace: a reading that goes away is a gap", "[buffer][trace]") {
    BufferTrace t;
    t.record(0, true, 0.2f);
    t.record(10000, false, 0.9f);
    t.record(20000, false, 0.0f);
    REQUIRE(t.size() == 2);
    const auto w = t.window(20000);
    CHECK_FALSE(w.back().valid);
}

TEST_CASE("BufferTrace: a clock that goes back starts the trace again", "[buffer][trace]") {
    BufferTrace t;
    t.record(50000, true, 0.1f);
    t.record(40000, true, 0.5f);
    REQUIRE(t.size() == 1);
    const auto w = t.window(40000);
    REQUIRE(w.size() == 1);
    CHECK(w[0].bias == 0.5f);
}

TEST_CASE("BufferTrace: memory is bounded", "[buffer][trace]") {
    BufferTrace t;
    for (int i = 0; i < 600; ++i) {
        t.record(i, true, static_cast<float>(i % 2));
    }
    CHECK(t.size() == BufferTrace::kMaxPoints);
}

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
