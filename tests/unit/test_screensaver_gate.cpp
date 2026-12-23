// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "screensaver_level_store.h"

#include "../catch_amalgamated.hpp"

using helix::ui::SaverLevelEntry;

// Level store

TEST_CASE("malformed level entries are ignored and a written entry parses back",
          "[screensaver][screensaver_gate]") {
    using nlohmann::json;
    SaverLevelEntry entry{1, true, "1.2.3 (abc)", "sdl/8c/0bm/800x480/32bpp"};
    entry.threads = 2;
    const json written = helix::ui::level_entry_json(entry);
    CHECK(helix::ui::parse_level_entry(&written) == entry);
    entry.threads = 1;

    // The version string contains ")" before a quote, so the raw string needs its own
    // delimiter or it would end at "(abc)".
    const json parsed_from_text = json::parse(
        R"json({"level": 1, "too_heavy": true, "version": "1.2.3 (abc)", "board": "sdl/8c/0bm/800x480/32bpp"})json");
    CHECK(helix::ui::parse_level_entry(&parsed_from_text) == entry);

    CHECK_FALSE(helix::ui::parse_level_entry(nullptr).has_value());
    for (const char* bad : {
             R"("level one")",
             R"({"too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": -1, "too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": 1.5, "too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": "1", "too_heavy": false, "version": "v", "board": "b"})",
             R"({"level": 1, "too_heavy": "no", "version": "v", "board": "b"})",
             R"({"level": 1, "too_heavy": false, "board": "b"})",
             R"({"level": 1, "too_heavy": false, "version": "v", "board": 7})",
             R"({"level": 1, "too_heavy": false, "version": "v", "board": "b", "threads": 0})",
             R"({"level": 1, "too_heavy": false, "version": "v", "board": "b", "threads": "2"})",
         }) {
        CAPTURE(bad);
        const json node = json::parse(bad);
        CHECK_FALSE(helix::ui::parse_level_entry(&node).has_value());
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
