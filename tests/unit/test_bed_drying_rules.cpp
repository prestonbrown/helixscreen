// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The pure decisions behind drying on the heated bed (#1730).

#include "../../include/bed_drying.h"

#include "../catch_amalgamated.hpp"

using namespace helix::bed_drying;

TEST_CASE("availability needs a heated bed, an enclosure and 130 mm of Z", "[bed_drying]") {
    CHECK(available(true, true, true, 0.0, 250.0));
    CHECK(available(true, true, true, 0.0, 130.0));
    CHECK_FALSE(available(true, true, true, 0.0, 129.0));
    CHECK_FALSE(available(true, true, true, 20.0, 140.0));
    CHECK_FALSE(available(false, true, true, 0.0, 250.0));
    CHECK_FALSE(available(true, false, true, 0.0, 250.0));
    CHECK_FALSE(available(true, true, false, 0.0, 250.0));
}

TEST_CASE("bed temperature: the material's table value, capped at 90 C and the bed max",
          "[bed_drying]") {
    CHECK(bed_temp_c(kMaterials[0], 120) == 70); // PLA
    CHECK(bed_temp_c(kMaterials[2], 120) == 85); // PETG
    CHECK(bed_temp_c(kMaterials[4], 120) == 90); // ABS/ASA/PC/PA: 100 capped at 90
    CHECK(bed_temp_c(kMaterials[4], 80) == 80);  // a bed that tops out lower
    CHECK(bed_temp_c(kMaterials[0], 0) == 70);   // unknown bed max: no extra cap
    for (const auto& m : kMaterials) {
        CHECK(m.hours == 12);
    }
}

TEST_CASE("a custom run: held to 45-90 C and 1-48 h, its air 20 C below the bed", "[bed_drying]") {
    const Material m = custom_material({60, 6});
    CHECK(m.bed_c == 60);
    CHECK(m.hours == 6);
    CHECK(m.air_c == 40);
    CHECK(custom_material({30, 0}).bed_c == 45); // stays above the 40 C cool-down
    CHECK(custom_material({30, 0}).hours == 1);
    CHECK(custom_material({120, 100}).bed_c == 90);
    CHECK(custom_material({120, 100}).hours == 48);
    CHECK(bed_temp_c(custom_material({90, 12}), 80) == 80); // the bed's own max still caps it
}

TEST_CASE("the limits of the clearance move, custom lists, run timing and cool-down",
          "[bed_drying]") {
    CHECK(clearance_z(250.0) == Catch::Approx(230.0)); // 20 mm short of the end of Z

    CHECK(custom_temp_count(90) == 10); // 45 .. 90 in 5 C steps
    CHECK(custom_temp_count(88) == 9);  // 45 .. 85
    CHECK(custom_temp_at(9) == 90);
    CHECK(custom_temp_index(62, 90) == 3); // 60
    CHECK(custom_temp_index(90, 80) == 7); // past the cap: the cap's step
    CHECK(custom_hours_index(12) == 7);
    CHECK(custom_hours_index(5) == 3); // at or below: 4 h
    CHECK(custom_hours_index(0) == 0);

    const long long start = 1000;
    const long long end = start + 12 * 3600;
    CHECK_FALSE(flip_due(start + 6 * 3600 - 1, start, end));
    CHECK(flip_due(start + 6 * 3600, start, end));
    CHECK(phase_at(end - 1, end) == Phase::Running);
    CHECK(phase_at(end, end) == Phase::Ended);

    CHECK_FALSE(may_prompt_removal(40.0));
    CHECK(may_prompt_removal(39.9));
}
