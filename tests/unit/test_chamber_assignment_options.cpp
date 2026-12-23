// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "chamber_assignment_options.h"

#include "../catch_amalgamated.hpp"

using helix::settings::build_chamber_assignment_options;
using helix::settings::ChamberAssignmentLabels;

namespace {

// The overlay resolves these through lv_tr(); the builder takes them already
// translated so it stays free of LVGL.
ChamberAssignmentLabels labels() {
    return ChamberAssignmentLabels{"Auto", "(none detected)", "not detected", "None (disable)"};
}

const std::vector<std::string> kSensors = {"temperature_sensor mcu_temp",
                                           "temperature_sensor chamber"};

} // namespace

// The dropdown's handler reads "none" off index names.size() + 1 and an object off
// names[sel - 1], so the disable option stays last, after any stale entry.
TEST_CASE("build_chamber_assignment_options: option list, selection and names",
          "[settings][chamber][assignment]") {
    struct Row {
        const char* name;
        std::vector<std::string> discovered;
        const char* picked_by_discovery;
        const char* assignment;
        const char* prefix;
        const char* options; // the newline-separated dropdown list
        size_t selected;
        std::vector<std::string> names;
    };
    const char* const sp = "temperature_sensor ";
    const char* const chamber = "temperature_sensor chamber";
    const Row rows[] = {
        {"auto selects the first option", kSensors, chamber, "auto", sp,
         "Auto (chamber)\nmcu_temp\nchamber\nNone (disable)", 0, kSensors},
        {"unset falls back to auto", kSensors, "", "", sp,
         "Auto (none detected)\nmcu_temp\nchamber\nNone (disable)", 0, kSensors},
        {"discovery found nothing",
         {},
         "",
         "auto",
         sp,
         "Auto (none detected)\nNone (disable)",
         0,
         {}},
        {"none selects the last option", kSensors, chamber, "none", sp,
         "Auto (chamber)\nmcu_temp\nchamber\nNone (disable)", 3, kSensors},
        {"a discovered assignment selects its own", kSensors, chamber,
         "temperature_sensor mcu_temp", sp, "Auto (chamber)\nmcu_temp\nchamber\nNone (disable)", 1,
         kSensors},
        // A preset can name an object the printer's config leaves commented out.
        {"an undiscovered assignment is marked and selected",
         kSensors,
         chamber,
         "temperature_sensor chamber_temp",
         sp,
         "Auto (chamber)\nmcu_temp\nchamber\nchamber_temp (not detected)\nNone (disable)",
         3,
         {"temperature_sensor mcu_temp", chamber, "temperature_sensor chamber_temp"}},
        {"heater prefix is stripped for display",
         {"heater_generic chamber_heater"},
         "heater_generic chamber_heater",
         "heater_generic missing_heater",
         "heater_generic ",
         "Auto (chamber_heater)\nchamber_heater\nmissing_heater (not detected)\nNone (disable)",
         2,
         {"heater_generic chamber_heater", "heater_generic missing_heater"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto built = build_chamber_assignment_options(row.discovered, row.picked_by_discovery,
                                                            row.assignment, row.prefix, labels());
        CHECK(built.options == row.options);
        CHECK(built.selected == row.selected);
        CHECK(built.names == row.names);
    }
}
