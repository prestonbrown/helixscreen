// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "klipper_config_editor.h"
#include "shaper_selection.h"

#include "../catch_amalgamated.hpp"

using helix::calibration::SelectedShaper;
using helix::calibration::shaper_config_edits;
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
