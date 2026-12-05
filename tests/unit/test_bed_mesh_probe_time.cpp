// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bed_mesh_probe_time.h"

#include "../catch_amalgamated.hpp"

using namespace helix::bed_mesh;

TEST_CASE("a scanning probe's mesh takes a short fixed sweep whatever the grid",
          "[bed_mesh][probe_time]") {
    CHECK(probing_minutes(true, 25) == kScanningMeshMinutes);
    CHECK(probing_minutes(true, 81) == kScanningMeshMinutes);
    CHECK(probing_minutes(true, 0) == kScanningMeshMinutes);
}

TEST_CASE("a touch probe's mesh scales with the point count", "[bed_mesh][probe_time]") {
    const int five = probing_minutes(false, 5 * 5);
    const int nine = probing_minutes(false, 9 * 9);
    CHECK(five == 5);
    CHECK(nine == 16);
    CHECK(nine > five);
}

TEST_CASE("an unknown grid is priced as the usual 5x5", "[bed_mesh][probe_time]") {
    CHECK(probing_minutes(false, 0) == probing_minutes(false, kAssumedMeshPoints));
}
