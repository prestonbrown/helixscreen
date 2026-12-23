// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "klipper_config_editor.h"
#include "shaper_selection.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using helix::calibration::SelectedShaper;
using helix::calibration::shaper_config_edits;
using helix::system::all_add_key;
using helix::system::ConfigEdit;

namespace {

SelectedShaper make_shaper(const std::string& type, float freq) {
    SelectedShaper s;
    s.type = type;
    s.frequency = freq;
    return s;
}

/// Value written for @p key, or "<absent>" when no edit touches it.
std::string edited_value(const std::vector<ConfigEdit>& edits, const std::string& key) {
    for (const auto& e : edits) {
        if (e.key == key)
            return e.value;
    }
    return "<absent>";
}

} // namespace

TEST_CASE("shaper_config_edits writes both axes", "[input_shaper][config_edits]") {
    auto edits = shaper_config_edits(make_shaper("mzv", 47.4f), make_shaper("ei", 35.0f));

    REQUIRE(edits.size() == 4);
    // ADD_KEY, so the same list works whether or not the printer already has the
    // key: apply_edits() self-heals ADD_KEY to SET_VALUE when the key is present.
    CHECK(all_add_key(edits));

    CHECK(edited_value(edits, "shaper_type_x") == "mzv");
    CHECK(edited_value(edits, "shaper_freq_x") == "47.4");
    CHECK(edited_value(edits, "shaper_type_y") == "ei");
    CHECK(edited_value(edits, "shaper_freq_y") == "35.0");
}

TEST_CASE("shaper_config_edits writes only valid axes, to one decimal",
          "[input_shaper][config_edits]") {
    constexpr const char* kNone = "<absent>";
    struct Row {
        const char* name;
        const char* x_type;
        float x_freq;
        const char* y_type;
        float y_freq;
        const char* type_x;
        const char* freq_x;
        const char* type_y;
        const char* freq_y;
    };
    const Row rows[] = {
        {"X only", "mzv", 47.4f, "", 0.0f, "mzv", "47.4", kNone, kNone},
        {"Y only", "", 0.0f, "2hump_ei", 61.2f, kNone, kNone, "2hump_ei", "61.2"},
        {"neither", "", 0.0f, "", 0.0f, kNone, kNone, kNone, kNone},
        // 0 Hz would be written as a real config value and wedge Klipper.
        {"type without frequency", "mzv", 0.0f, "ei", 0.0f, kNone, kNone, kNone, kNone},
        {"frequency without type", "", 47.4f, "", 35.0f, kNone, kNone, kNone, kNone},
        {"whole number keeps .0", "mzv", 32.0f, "", 0.0f, "mzv", "32.0", kNone, kNone},
        {"rounds down", "mzv", 47.449f, "", 0.0f, "mzv", "47.4", kNone, kNone},
        {"rounds up", "mzv", 47.46f, "", 0.0f, "mzv", "47.5", kNone, kNone},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto edits =
            shaper_config_edits(make_shaper(r.x_type, r.x_freq), make_shaper(r.y_type, r.y_freq));
        size_t written = 0;
        for (const auto& [key, want] :
             {std::pair{"shaper_type_x", r.type_x}, std::pair{"shaper_freq_x", r.freq_x},
              std::pair{"shaper_type_y", r.type_y}, std::pair{"shaper_freq_y", r.freq_y}}) {
            CAPTURE(key);
            CHECK(edited_value(edits, key) == want);
            written += std::string(want) != kNone;
        }
        CHECK(edits.size() == written);
    }
}

// Composition guard over the two units above: the edit list the save path builds
// has to survive apply_edits() on a printer that has never been calibrated, which
// is where the old SAVE_CONFIG path silently wrote the wrong shaper.
TEST_CASE("shaper_config_edits applied to a config with no [input_shaper]",
          "[input_shaper][config_edits]") {
    helix::system::KlipperConfigEditor editor;

    std::string content = "[printer]\nkinematics: corexy\nmax_velocity: 300\n"
                          "\n"
                          "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
                          "#*# [probe]\n"
                          "#*# z_offset = 1.234\n";

    auto edits = shaper_config_edits(make_shaper("ei", 58.2f), make_shaper("mzv", 35.0f));
    auto result = editor.apply_edits(content, "input_shaper", edits);
    REQUIRE(result.has_value());

    auto structure = editor.parse_structure(*result);
    REQUIRE(structure.sections.count("input_shaper") == 1);
    CHECK(structure.find_key("input_shaper", "shaper_type_x")->value == "ei");
    CHECK(structure.find_key("input_shaper", "shaper_freq_x")->value == "58.2");
    CHECK(structure.find_key("input_shaper", "shaper_type_y")->value == "mzv");
    CHECK(structure.find_key("input_shaper", "shaper_freq_y")->value == "35.0");

    // Klipper's own block stays below everything we wrote
    CHECK(result->find("[input_shaper]") < result->find("#*# <-"));
    CHECK(result->find("#*# z_offset = 1.234") != std::string::npos);

    // Re-applying is idempotent: no second section, no duplicate keys
    auto again = editor.apply_edits(*result, "input_shaper", edits);
    REQUIRE(again.has_value());
    CHECK(again->find("[input_shaper]") == again->rfind("[input_shaper]"));
    auto structure2 = editor.parse_structure(*again);
    CHECK(structure2.sections["input_shaper"].keys.size() == 4);
}
