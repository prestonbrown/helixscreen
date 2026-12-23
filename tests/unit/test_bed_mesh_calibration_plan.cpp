// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Where each bed mesh calibration tier stores a mesh the user named before
// probing, and what has to be copied once it finishes.

#include "bed_mesh_calibration_plan.h"
#include "printer_detector.h"

#include "../catch_amalgamated.hpp"

using helix::bed_mesh::gcode_param_value;
using helix::bed_mesh::is_profile_save_refusal;
using helix::bed_mesh::plan_calibration;

TEST_CASE("calibration plan: the command, the profile it writes and the copy owed",
          "[bed_mesh][calibration_plan][cc1]") {
    PrinterDetector::reload();
    const std::string cc1 = PrinterDetector::get_bed_mesh_calibrate_gcode("Elegoo Centauri Carbon");
    const bool cc1_prepares = PrinterDetector::get_bed_mesh_self_prepares("Elegoo Centauri Carbon");
    REQUIRE_FALSE(cc1.empty());
    REQUIRE(cc1_prepares);

    constexpr const char* kTemplate = "BED_MESH_CALIBRATE{profile_arg} BED_TEMP={bed_temp}";
    constexpr const char* kSequence = "CLEAN_NOZZLE\nBED_MESH_CALIBRATE";
    struct Row {
        const char* name;
        std::string detected, configured, shipped;
        bool self_prepares;
        const char* profile;
        int bed_temp;
        const char* command; // nullptr: not the point of the row
        const char* writes;
        const char* copy_to;
        const char* final_profile;
    };
    const Row rows[] = {
        // Klipper writes default itself when no profile is named.
        {"own, default", "", "", "", false, "default", 60, "BED_MESH_CALIBRATE", "default", "",
         "default"},
        {"own, named", "", "", "", false, "cold", 60, "BED_MESH_CALIBRATE PROFILE=cold", "cold", "",
         "cold"},
        {"own, name with a space", "", "", "", false, "PEI Sheet", 60,
         "BED_MESH_CALIBRATE PROFILE=\"PEI Sheet\"", "PEI Sheet", "", "PEI Sheet"},
        {"detected", "BED_MESH_CALIBRATE", "", "", false, "cold", 60,
         "BED_MESH_CALIBRATE PROFILE=cold", "cold", "", "cold"},
        {"configured with arguments, any case", "", "bed_mesh_calibrate ADAPTIVE=1", "", false,
         "cold", 60, "bed_mesh_calibrate ADAPTIVE=1 PROFILE=cold", "cold", "", "cold"},
        {"configured with a quoted PROFILE", "",
         "BED_MESH_CALIBRATE PROFILE=\"PEI Sheet\" ADAPTIVE=1", "", false, "cold", 60, nullptr,
         "PEI Sheet", "cold", "cold"},
        {"single quoted", "", "BED_MESH_CALIBRATE PROFILE='a b'", "", false, "cold", 60, nullptr,
         "a b", "cold", "cold"},
        {"escaped quotes", "", "BED_MESH_CALIBRATE PROFILE=\"say \\\"hi\\\"\"", "", false, "cold",
         60, nullptr, "say \"hi\"", "cold", "cold"},
        {"a PROFILE of its own", "", "BED_MESH_CALIBRATE PROFILE=pei", "", false, "cold", 60,
         "BED_MESH_CALIBRATE PROFILE=pei", "pei", "cold", "cold"},
        // Klipper refuses BED_MESH_PROFILE SAVE=default.
        {"never copied into default", "", "BED_MESH_CALIBRATE PROFILE=pei", "", false, "default",
         60, nullptr, "pei", "", "pei"},
        {"G29", "G29", "", "", false, "cold", 60, "G29", "default", "cold", "cold"},
        {"G29, default", "G29", "", "", false, "default", 60, "G29", "default", "", "default"},
        {"shipped without a placeholder", "", "", kSequence, true, "cold", 60, kSequence, "default",
         "cold", "cold"},
        {"shipped, not self preparing", "", "", kTemplate, false, "default", 60,
         "BED_MESH_CALIBRATE BED_TEMP=60", "default", "", "default"},
        {"CC1, default", "", "", cc1, cc1_prepares, "default", 60, "BED_MESH_CALIBRATE BED_TEMP=60",
         "default", "", "default"},
        {"CC1, named", "", "", cc1, cc1_prepares, "cold", 95,
         "BED_MESH_CALIBRATE PROFILE=cold BED_TEMP=95", "cold", "", "cold"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        StandardMacroInfo slot;
        slot.detected_macro = row.detected;
        slot.configured_macro = row.configured;
        slot.shipped_macro = row.shipped;
        slot.shipped_self_prepares = row.self_prepares;
        // The conditional HELIX fallback is never what a calibration sends.
        slot.fallback_macro = "HELIX_BED_MESH_IF_NEEDED";

        const auto plan = plan_calibration(slot, row.profile, row.bed_temp);
        if (row.command) {
            CHECK(plan.command == row.command);
        }
        CHECK(plan.writes_profile == row.writes);
        CHECK(plan.copy_to == row.copy_to);
        CHECK(plan.final_profile() == row.final_profile);
        CHECK(plan.shipped == !row.shipped.empty());
        CHECK(plan.self_prepares == row.self_prepares);
    }
}

TEST_CASE("gcode_param_value quotes only what Klipper would split",
          "[bed_mesh][calibration_plan]") {
    CHECK(gcode_param_value("cold") == "cold");
    CHECK(gcode_param_value("PEI Sheet") == "\"PEI Sheet\"");
    CHECK(gcode_param_value("a#b") == "\"a#b\"");
    CHECK(gcode_param_value("say \"hi\"") == "\"say \\\"hi\\\"\"");
}

TEST_CASE("profile save refusals are recognised in the firmware's own words",
          "[bed_mesh][calibration_plan]") {
    // Klipper's bed_mesh.py, as notify_gcode_response delivers it.
    CHECK(is_profile_save_refusal(
        "// Unable to save to profile [cold], the bed has not been probed"));
    CHECK(is_profile_save_refusal(
        "// Profile 'default' is reserved, please choose another profile name."));
    CHECK_FALSE(is_profile_save_refusal("// Bed Mesh state has been saved to profile [cold]"));
    CHECK_FALSE(is_profile_save_refusal("// Mesh Bed Leveling Complete"));
}
