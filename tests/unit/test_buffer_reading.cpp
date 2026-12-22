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

TEST_CASE("buffer_reading: a pressure sensor against its set point", "[buffer][reading]") {
    struct Row {
        float pressure, set_point;
        int value_pct, target_pct;
        float bias;
        ClogMeterStatus status;
    };
    constexpr auto ok = ClogMeterStatus::Ok;
    constexpr auto warn = ClogMeterStatus::Warning;
    // bias = (p - 0.5) / 0.5, the end-stop band judged on lround(bias * 100). Off center
    // is normal operation; past the rails warns, never faults.
    const Row row =
        GENERATE_COPY(Row{0.32f, 0.5f, 32, 50, -0.36f, ok},
                      Row{0.62f, -1.0f, 62, -1, 0.0f, ok}, // nothing to centre on
                      Row{1.2f, 0.5f, 100, 50, 1.0f, warn}, Row{-0.05f, 0.5f, 0, 50, -1.0f, warn},
                      Row{0.35f, 0.5f, 35, 50, -0.3f, ok}, Row{0.85f, 0.5f, 85, 50, 0.7f, ok},
                      Row{0.94f, 0.5f, 94, 50, 0.88f, ok}, Row{0.95f, 0.5f, 95, 50, 0.9f, warn},
                      Row{0.05f, 0.5f, 5, 50, -0.9f, warn});
    CAPTURE(row.pressure, row.set_point);
    const BufferReading r = buffer_reading(test::fps_units({row.pressure}, row.set_point), -1);
    CHECK(r.source == BufferSource::Fps);
    CHECK(r.present());
    CHECK(r.unit == 0);
    CHECK(r.has_slider == (row.set_point >= 0.0f));
    CHECK(r.value_pct == row.value_pct);
    CHECK(r.target_pct == row.target_pct);
    CHECK(r.bias == Catch::Approx(row.bias));
    CHECK(r.status == row.status);
}

TEST_CASE("buffer_reading: Happy Hare sync feedback is one buffer for the system",
          "[buffer][reading]") {
    AmsSystemInfo info;
    info.sync_feedback_bias = -0.45f;
    const BufferReading r = buffer_reading(info, -1);
    CHECK(r.source == BufferSource::Sync);
    CHECK(r.unit == -1);
    CHECK(r.has_slider);
    CHECK(r.value_pct == -45);
    CHECK(r.bias == Catch::Approx(-0.45f));
    CHECK(r.status == ClogMeterStatus::Ok);

    SECTION("a unit with no buffer of its own reads the same one") {
        AmsUnit unit;
        unit.slot_count = 4;
        info.units.push_back(unit);
        CHECK(buffer_reading(info, 0).source == BufferSource::Sync);
    }

    SECTION("no bias, no reading") {
        info.sync_feedback_bias = -2.0f;
        CHECK_FALSE(buffer_reading(info, -1).present());
    }
}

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

TEST_CASE("buffer_reading: a switched buffer snaps to three places on the scale",
          "[buffer][reading][switch]") {
    AmsSystemInfo info;
    AmsUnit unit;
    unit.slot_count = 4;
    BufferHealth turtleneck;
    turtleneck.fault_detection_enabled = true;
    turtleneck.distance_to_fault = 12.0f;
    unit.buffer_health = turtleneck;
    info.units.push_back(unit);
    // A pressure sensor elsewhere must not be borrowed by the switched unit.
    AmsSystemInfo other = test::fps_units({0.7f});
    info.units.push_back(other.units[0]);
    info.units[1].unit_index = 1;
    info.units[1].first_slot_global_index = 4;

    const BufferReading neutral = buffer_reading(info, 0);
    CHECK(neutral.source == BufferSource::Switch);
    CHECK(neutral.unit == 0);
    CHECK(neutral.has_slider);
    CHECK(neutral.bias == 0.0f);
    CHECK(neutral.status == ClogMeterStatus::Ok);
    CHECK(buffer_reading(info, 1).source == BufferSource::Fps);

    SECTION("advancing is compressed, short of the end stop") {
        info.units[0].buffer_health->motion = BufferMotion::Compressed;
        const BufferReading r = buffer_reading(info, 0);
        CHECK(r.bias == Catch::Approx(kSwitchedBufferBias));
        CHECK(r.status == ClogMeterStatus::Ok);
    }

    SECTION("trailing is expanded") {
        info.units[0].buffer_health->motion = BufferMotion::Expanded;
        CHECK(buffer_reading(info, 0).bias == Catch::Approx(-kSwitchedBufferBias));
    }

    SECTION("the system reads it when nothing proportional feeds the toolhead") {
        info.units.pop_back();
        const BufferReading r = buffer_reading(info, -1);
        CHECK(r.source == BufferSource::Switch);
        CHECK(r.unit == 0);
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

namespace {
/// One compression-only lane (as OpenAMS reports) at @p pressure.
BufferReading fill_reading(float pressure, float set_point = 0.5f, bool loaded = true) {
    return buffer_reading(test::fps_units({pressure}, set_point, -1, true, loaded), -1);
}
} // namespace

TEST_CASE("buffer_reading: a compression-only sensor is a fill gauge, not a bias",
          "[buffer][reading][fill]") {
    const BufferReading r = fill_reading(0.32f);
    CHECK(r.source == BufferSource::Fps);
    CHECK(r.gauge == BufferGauge::Fill);
    CHECK(r.is_fill());
    CHECK(r.has_slider);
    CHECK(r.value_pct == 32);
    CHECK(r.target_pct == 50);
    CHECK(r.bias == 0.0f);

    // An AFC FPS_PSF sensor and Happy Hare sync feedback are still a two-ended bias.
    const BufferReading afc = buffer_reading(test::fps_units({0.32f}), -1);
    CHECK(afc.gauge == BufferGauge::Bias);
    CHECK_FALSE(afc.is_fill());
    AmsSystemInfo sync;
    sync.sync_feedback_bias = -0.45f;
    CHECK(buffer_reading(sync, -1).gauge == BufferGauge::Bias);

    // Only the rails warn, never a fault; below the set point is less compression, not tension.
    struct Row {
        float pressure, set_point;
        bool loaded;
        ClogMeterStatus status;
    };
    constexpr auto ok = ClogMeterStatus::Ok;
    constexpr auto warn = ClogMeterStatus::Warning;
    for (const Row& row :
         {Row{0.20f, 0.5f, true, ok}, Row{0.32f, 0.5f, true, ok}, Row{0.50f, 0.5f, true, ok},
          Row{0.80f, 0.5f, true, ok}, Row{0.89f, 0.5f, true, ok}, Row{0.90f, 0.5f, true, warn},
          Row{1.2f, 0.5f, true, warn},
          // Near empty warns only while filament is loaded.
          Row{0.11f, 0.5f, true, ok}, Row{0.10f, 0.5f, true, warn}, Row{0.0f, 0.5f, true, warn},
          Row{0.10f, 0.5f, false, ok},
          // The rails need no set point.
          Row{0.97f, -1.0f, true, warn}, Row{0.03f, -1.0f, true, warn}}) {
        CAPTURE(row.pressure, row.set_point, row.loaded);
        CHECK(fill_reading(row.pressure, row.set_point, row.loaded).status == row.status);
    }
}

namespace {
BufferHealth fps_buffer(float smoothed, float set_point) {
    BufferHealth h;
    h.smoothed_fps = smoothed;
    h.fps_value = smoothed;
    h.fps_set_point = set_point;
    h.fps_reported = true;
    return h;
}
} // namespace

TEST_CASE("fps_to_bias: both rails from any set point, nothing from a frame without one",
          "[ams][afc][fps]") {
    // Moonraker forwards only changed keys, so a status update carrying one of
    // the three FPS fields is normal; buffer_reading() gates on this sentinel.
    BufferHealth partial;
    partial.smoothed_fps = 0.5f;
    partial.fps_reported = true;
    CHECK_FALSE(partial.has_fps());
    CHECK(partial.fps_to_bias() == -1.5f);

    // Each side is normalized against its own distance to the rail rather than
    // a shared span: AFCFPSBuffer::get_status does not publish low/high points.
    CHECK(fps_buffer(0.0f, 0.8f).fps_to_bias() == Catch::Approx(-1.0f));
    CHECK(fps_buffer(1.0f, 0.8f).fps_to_bias() == Catch::Approx(1.0f));
    CHECK(fps_buffer(0.3f, 0.3f).fps_to_bias() == Catch::Approx(0.0f));

    // AFC constrains set_point to 0.1..0.9, but this arrives over the wire: 0 and 1 are
    // rejected outright or stay in range.
    for (float sp : {0.0f, 1.0f}) {
        const auto b = fps_buffer(0.5f, sp);
        if (b.has_fps()) {
            CAPTURE(sp, b.fps_to_bias());
            CHECK(b.fps_to_bias() >= -1.0f);
            CHECK(b.fps_to_bias() <= 1.0f);
        }
    }
}
