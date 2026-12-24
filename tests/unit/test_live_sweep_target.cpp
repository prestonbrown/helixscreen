// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "live_sweep_preview.h"

#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration;

namespace {

ResonanceTesterConfig chips(const char* chip, const char* chip_x, const char* chip_y) {
    ResonanceTesterConfig cfg;
    cfg.accel_chip = chip;
    cfg.accel_chip_x = chip_x;
    cfg.accel_chip_y = chip_y;
    return cfg;
}

} // namespace

TEST_CASE("accel_chip_for_sweep picks the chip that records the motion",
          "[sweep_preview][target]") {
    const auto one = chips("adxl345", "", "");
    CHECK(accel_chip_for_sweep(one, SweepAxis::X) == "adxl345");
    CHECK(accel_chip_for_sweep(one, SweepAxis::Y) == "adxl345");
    CHECK(accel_chip_for_sweep(one, SweepAxis::DIAGONAL) == "adxl345");

    const auto split = chips("", "adxl345 x", "adxl345 y");
    CHECK(accel_chip_for_sweep(split, SweepAxis::X) == "adxl345 x");
    CHECK(accel_chip_for_sweep(split, SweepAxis::Y) == "adxl345 y");
    CHECK_FALSE(accel_chip_for_sweep(split, SweepAxis::DIAGONAL).has_value());

    const auto x_only = chips("adxl345", "lis2dw", "");
    CHECK(accel_chip_for_sweep(x_only, SweepAxis::X) == "lis2dw");
    CHECK(accel_chip_for_sweep(x_only, SweepAxis::Y) == "adxl345");
    CHECK_FALSE(accel_chip_for_sweep(x_only, SweepAxis::DIAGONAL).has_value());

    const auto same = chips("", "adxl345 hotend", "adxl345 hotend");
    CHECK(accel_chip_for_sweep(same, SweepAxis::DIAGONAL) == "adxl345 hotend");

    const auto none = chips("", "", "");
    CHECK_FALSE(accel_chip_for_sweep(none, SweepAxis::X).has_value());
    CHECK_FALSE(accel_chip_for_sweep(none, SweepAxis::Y).has_value());
    CHECK_FALSE(accel_chip_for_sweep(none, SweepAxis::DIAGONAL).has_value());

    CHECK(accel_chip_for_sweep(chips("  adxl345  ", "", ""), SweepAxis::X) == "adxl345");
}
