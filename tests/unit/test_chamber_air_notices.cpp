// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_chamber_air_notices.cpp
 * @brief When the screen tells the user a chamber air accessory was fitted or
 *        removed, and the copy each provider supplies.
 */

#include "ui_chamber_air_notices.h"

#include "../test_helpers/scoped_runtime_config.h"
#include "runtime_config.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ui::ChamberAirNotice;
using helix::ui::decide_chamber_air_notice;

TEST_CASE("chamber air notices: which notice a presence reading calls for",
          "[chamber_air][notices]") {
    // present, at_startup, first_fit_shown, print_active
    CHECK(decide_chamber_air_notice(true, false, false, false) == ChamberAirNotice::FirstFit);
    // Booting with the accessory already fitted still says so, once.
    CHECK(decide_chamber_air_notice(true, true, false, false) == ChamberAirNotice::FirstFit);
    CHECK(decide_chamber_air_notice(true, true, true, false) == ChamberAirNotice::None);
    CHECK(decide_chamber_air_notice(true, false, true, false) == ChamberAirNotice::None);
    // A first fit during a print waits for the print to end.
    CHECK(decide_chamber_air_notice(true, false, false, true) == ChamberAirNotice::None);
    // Removal is warned every time, mid-print included, but connecting without it is not
    // a removal.
    CHECK(decide_chamber_air_notice(false, false, true, false) == ChamberAirNotice::Removed);
    CHECK(decide_chamber_air_notice(false, false, false, true) == ChamberAirNotice::Removed);
    CHECK(decide_chamber_air_notice(false, true, false, false) == ChamberAirNotice::None);
}
