// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screws_tilt_share_text.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::build_screws_tilt_share_text;
using helix::format_screw_share_adjustment;

namespace {

ScrewTiltResult make_screw(const char* name, float z, const char* adjustment,
                           bool is_reference = false) {
    ScrewTiltResult s;
    s.screw_name = name;
    s.z_height = z;
    s.adjustment = adjustment;
    s.is_reference = is_reference;
    return s;
}

} // namespace

TEST_CASE("build_screws_tilt_share_text writes one line per screw",
          "[calibration][screws_tilt][share]") {
    struct Row {
        const char* name;
        std::vector<ScrewTiltResult> results;
        const char* body;
    };
    const Row rows[] = {
        {"a bed",
         {make_screw("front_left", 2.075f, "CW 00:20", true),
          make_screw("front_right", 2.0755f, "  CW 00:05  "),
          make_screw("rear_right", -0.125f, "CCW 01:30"), make_screw("rear_left", 0.0f, "   ")},
         "Front Left: z=2.075 base\n"
         "Front Right: z=2.076 CW 00:05\n"
         "Rear Right: z=-0.125 CCW 01:30\n"
         "Rear Left: z=0.000 --"},
        {"no screws", {}, "(no results)"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(build_screws_tilt_share_text(row.results) ==
              std::string("HelixScreen bed screw results\n") + row.body);
    }

    // The caller supplies the translated base label.
    CHECK(format_screw_share_adjustment(make_screw("a", 2.0f, "", true), "Basis") == "Basis");

    // A 6-screw bed fits the QR code: version 10, ECC-M, byte mode holds 271 bytes.
    const std::vector<ScrewTiltResult> six(6, make_screw("rear_right", 2.125f, "CCW 01:30"));
    CHECK(build_screws_tilt_share_text(six).size() < 271);
}
