// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/bed_dimensions.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/printer_state_test_access.h"
#include "moonraker_api_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("bed_dimensions follows the build volume, else 235x235", "[bed_dimensions]") {
    struct Row {
        const char* name;
        float x_min, x_max, y_min, y_max;
        float w, h, origin_x, origin_y;
    };
    const Row rows[] = {
        // Not yet populated: a zero-width bed would give BedCoordMapper a zero scale.
        {"degenerate", 0, 0, 0, 0, 235, 235, 0, 0},
        {"populated", 0, 350, 0, 350, 350, 350, 0, 0},
        {"delta", -100, 100, -100, 100, 200, 200, -100, -100},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto d =
            helix::bed_dimensions_from_volume(row.x_min, row.x_max, row.y_min, row.y_max);
        CHECK(d.w_mm == Catch::Approx(row.w));
        CHECK(d.h_mm == Catch::Approx(row.h));
        CHECK(d.origin_x == Catch::Approx(row.origin_x));
        CHECK(d.origin_y == Catch::Approx(row.origin_y));
    }
    const auto none = helix::bed_dimensions(nullptr, nullptr);
    CHECK(none.w_mm == Catch::Approx(235.0f));
    CHECK(none.h_mm == Catch::Approx(235.0f));
    CHECK(none.origin_x == Catch::Approx(0.0f));
}

// A bed that really measures 235x235 with a non-zero origin is API data, though its
// size equals the fallback's.
TEST_CASE("bed_dimensions preserves origin for a coincidentally-235mm bed", "[bed_dimensions]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    BuildVolume vol;
    vol.x_min = -5.0f;
    vol.x_max = 230.0f;
    vol.y_min = -5.0f;
    vol.y_max = 230.0f;
    helix::writable_hardware(api).set_build_volume(vol);

    helix::BedDimensions d = helix::bed_dimensions(&api, nullptr);
    REQUIRE(d.w_mm == Catch::Approx(235.0f));
    REQUIRE(d.h_mm == Catch::Approx(235.0f));
    REQUIRE(d.origin_x == Catch::Approx(-5.0f));
    REQUIRE(d.origin_y == Catch::Approx(-5.0f));
}

TEST_CASE("bed_dimensions reports a delta's bed as round", "[bed_dimensions][bed_grid]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    BuildVolume vol;
    vol.x_min = -100.0f;
    vol.x_max = 100.0f;
    vol.y_min = -100.0f;
    vol.y_max = 100.0f;
    helix::writable_hardware(api).set_build_volume(vol);

    helix::writable_hardware(api).set_kinematics("corexy");
    CHECK_FALSE(helix::bed_dimensions(&api, nullptr).circular);
    helix::writable_hardware(api).set_kinematics("delta");
    CHECK(helix::bed_dimensions(&api, nullptr).circular);
    // No api: no kinematics to go on.
    CHECK_FALSE(helix::bed_dimensions(nullptr, nullptr).circular);
}
