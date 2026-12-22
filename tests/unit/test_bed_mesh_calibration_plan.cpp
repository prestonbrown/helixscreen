// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Where each bed mesh calibration tier stores a mesh the user named before
// probing, and what has to be copied once it finishes.

#include "bed_mesh_calibration_plan.h"
#include "printer_detector.h"

#include "../catch_amalgamated.hpp"

using helix::bed_mesh::CalibrationOutcome;
using helix::bed_mesh::check_calibration;
using helix::bed_mesh::gcode_param_value;
using helix::bed_mesh::is_profile_save_refusal;
using helix::bed_mesh::plan_calibration;
using helix::bed_mesh::profiles_replaced_by;
using helix::bed_mesh::stored_meshes_from_status;
using helix::bed_mesh::StoredMeshes;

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

TEST_CASE("stored meshes are read from the bed_mesh status object",
          "[bed_mesh][calibration_plan]") {
    const StoredMeshes meshes = stored_meshes_from_status(nlohmann::json::parse(
        R"({"profiles": {"default": {"points": [[0.1, 0.2]]}, "cold": {}}})"));
    REQUIRE(meshes.size() == 2);
    CHECK(meshes.at("default") == nlohmann::json::parse("[[0.1, 0.2]]"));
    CHECK(meshes.at("cold").is_null());
    CHECK(stored_meshes_from_status(nlohmann::json()).empty());
}

namespace {

const nlohmann::json kOldPoints = nlohmann::json::parse("[[0.1, 0.2]]");
const nlohmann::json kNewPoints = nlohmann::json::parse("[[0.15, 0.25]]");

helix::bed_mesh::CalibrationPlan plan_for(const char* detected, const char* configured,
                                          const char* name) {
    StandardMacroInfo slot;
    slot.detected_macro = detected;
    slot.configured_macro = configured;
    return plan_calibration(slot, name, 60);
}

} // namespace

TEST_CASE("calibration check: a mesh is trusted only where a profile changed",
          "[bed_mesh][calibration_plan]") {
    using Outcome = CalibrationOutcome;
    constexpr const char* kCal = "BED_MESH_CALIBRATE";
    constexpr const char* kPei = "BED_MESH_CALIBRATE PROFILE=pei";
    struct Row {
        const char* name;
        const char* detected;
        const char* configured;
        const char* profile;
        StoredMeshes before, after;
        Outcome outcome;
        const char* from; // nullptr with `to`: nothing to check
        const char* to;
    };
    const auto& o = kOldPoints;
    const auto& n = kNewPoints;
    const Row rows[] = {
        {"new", kCal, "", "cold", {}, {{"cold", n}}, Outcome::Stored, nullptr, "cold"},
        {"re-probed",
         kCal,
         "",
         "cold",
         {{"cold", o}},
         {{"cold", n}},
         Outcome::Stored,
         nullptr,
         "cold"},
        {"dropped its PROFILE",
         kCal,
         "",
         "cold",
         {{"default", o}, {"cold", o}},
         {{"default", n}, {"cold", o}},
         Outcome::Copy,
         "default",
         "cold"},
        {"G29",
         "G29",
         "",
         "cold",
         {{"default", o}},
         {{"default", n}},
         Outcome::Copy,
         "default",
         "cold"},
        {"G29, default unchanged",
         "G29",
         "",
         "cold",
         {{"default", o}},
         {{"default", o}},
         Outcome::NotStored,
         nullptr,
         nullptr},
        {"nothing changed",
         kCal,
         "",
         "cold",
         {{"default", o}, {"cold", o}},
         {{"default", o}, {"cold", o}},
         Outcome::NotStored,
         nullptr,
         nullptr},
        {"nothing at all", kCal, "", "cold", {}, {}, Outcome::NotStored, nullptr, nullptr},
        {"vanished", kCal, "", "cold", {{"cold", o}}, {}, Outcome::NotStored, nullptr, nullptr},
        {"chose default, stored there despite PROFILE",
         "",
         kPei,
         "default",
         {{"pei", o}, {"default", o}},
         {{"pei", o}, {"default", n}},
         Outcome::Stored,
         nullptr,
         "default"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = check_calibration(plan_for(row.detected, row.configured, row.profile),
                                         row.before, row.after);
        CHECK(r.outcome == row.outcome);
        if (row.from) {
            CHECK(r.from == row.from);
        }
        if (row.to) {
            CHECK(r.to == row.to);
        }
    }
}

TEST_CASE("replacement check: default is re-probed freely, anything else is asked about",
          "[bed_mesh][calibration_plan]") {
    const std::vector<std::string> stored{"default", "cold"};

    CHECK(profiles_replaced_by(plan_for("BED_MESH_CALIBRATE", "", "default"), stored).empty());
    CHECK(profiles_replaced_by(plan_for("BED_MESH_CALIBRATE", "", "warm"), stored).empty());
    CHECK(profiles_replaced_by(plan_for("BED_MESH_CALIBRATE", "", "cold"), stored) ==
          std::vector<std::string>{"cold"});

    // A command that stores in default first replaces it on the way to the chosen name.
    CHECK(profiles_replaced_by(plan_for("G29", "", "warm"), stored) ==
          std::vector<std::string>{"default"});
    CHECK(profiles_replaced_by(plan_for("G29", "", "cold"), stored) ==
          (std::vector<std::string>{"cold", "default"}));
    CHECK(profiles_replaced_by(plan_for("G29", "", "default"), stored).empty());
    // Nothing stored there yet, nothing to replace.
    CHECK(profiles_replaced_by(plan_for("G29", "", "warm"), {}).empty());
}
