// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_temperature_utils.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui::temperature;

TEST_CASE("is_residual_hot: hot above the threshold, cool at or below it",
          "[temperature][residual]") {
    CHECK(is_residual_hot(kResidualHeatThresholdDeci + 1));
    CHECK(is_residual_hot(2100));
    CHECK_FALSE(is_residual_hot(kResidualHeatThresholdDeci));
    CHECK_FALSE(is_residual_hot(250));
    CHECK_FALSE(is_residual_hot(0));
}
