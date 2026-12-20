// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_hub_buffer_meter.cpp
 * @brief Where the hub buffer meter's thumb sits for a compressed, neutral or expanded buffer.
 */

#include "hub_buffer_meter.h"

#include "../catch_amalgamated.hpp"

using helix::ui::buffer_meter_thumb_x;

TEST_CASE("hub buffer meter: compressed reads left, expanded right", "[buffer][hub_meter]") {
    constexpr int32_t cx = 100;
    constexpr int32_t len = 40;
    CHECK(buffer_meter_thumb_x(cx, len, 0.0f) == cx);
    CHECK(buffer_meter_thumb_x(cx, len, 1.0f) < cx);
    CHECK(buffer_meter_thumb_x(cx, len, 0.5f) < cx);
    CHECK(buffer_meter_thumb_x(cx, len, -1.0f) > cx);
    CHECK(buffer_meter_thumb_x(cx, len, -0.5f) > cx);
    // The ends stay inside the track.
    CHECK(buffer_meter_thumb_x(cx, len, 1.0f) == cx - (len - 4) / 2);
    CHECK(buffer_meter_thumb_x(cx, len, -1.0f) == cx + (len - 4) / 2);
}
