// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"
#include "gcode_preview_gate.h"

#include "../catch_amalgamated.hpp"

using helix::ui::PreviewRateEntry;

TEST_CASE("preview rate entry parses only a well-formed, positive rate", "[gcode][preview_gate]") {
    const PreviewRateEntry entry{9.8, "fbdev/2c/0bm/480x272/16bpp", "1.1.0 (probe)"};
    const nlohmann::json node = helix::ui::preview_rate_json(entry);
    CHECK(helix::ui::parse_preview_rate(&node) == entry);

    CHECK_FALSE(helix::ui::parse_preview_rate(nullptr).has_value());
    for (const char* bad :
         {R"({"rate": 0, "board": "b", "version": "v"})",
          R"({"rate": -3.0, "board": "b", "version": "v"})",
          R"({"rate": "9.8", "board": "b", "version": "v"})", R"({"board": "b", "version": "v"})",
          R"({"rate": 9.8, "version": "v"})", R"([1, 2])"}) {
        CAPTURE(bad);
        const nlohmann::json node2 = nlohmann::json::parse(bad, nullptr, false);
        CHECK_FALSE(helix::ui::parse_preview_rate(&node2).has_value());
    }
}

TEST_CASE("decide_rate_record: idle rates are stored, print-time rates kept for the session",
          "[gcode][preview_gate]") {
    using helix::ui::decide_rate_record;
    using helix::ui::RateRecord;
    CHECK(decide_rate_record(10.0, true, /*printing=*/false, 0.0) == RateRecord::Persist);
    CHECK(decide_rate_record(10.0, true, /*printing=*/true, 0.0) == RateRecord::SessionOnly);
    // Same board saying the same thing: no config write.
    CHECK(decide_rate_record(10.5, true, false, 10.0) == RateRecord::SessionOnly);
    CHECK(decide_rate_record(9.5, true, false, 10.0) == RateRecord::SessionOnly);
    // A real change is stored.
    CHECK(decide_rate_record(12.0, true, false, 10.0) == RateRecord::Persist);
    CHECK(decide_rate_record(8.0, true, false, 10.0) == RateRecord::Persist);
    // Nothing to keep.
    CHECK(decide_rate_record(0.0, true, false, 0.0) == RateRecord::Ignore);
    CHECK(decide_rate_record(10.0, /*board_known=*/false, false, 0.0) == RateRecord::Ignore);
}
