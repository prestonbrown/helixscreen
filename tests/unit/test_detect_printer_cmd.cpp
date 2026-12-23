// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "detect_printer_cmd.h"
#include "printer_detector.h"
#include "printer_discovery.h"

#include <algorithm>
#include <vector>

#include "catch_amalgamated.hpp"
#include "hv/json.hpp"

TEST_CASE("format_detect_verdict: the line the installer reads", "[detect_cmd]") {
    PrinterDetectionResult full{"Qidi Q2", 90, "chamber"};
    full.preset = "qidi_q2";
    full.runner_up_type_name = "Qidi Q1 Pro";
    full.runner_up_confidence = 70;
    struct Row {
        PrinterDetectionResult result;
        const char* runner_up_preset;
        std::vector<const char*> fields;
    };
    const Row rows[] = {
        {full,
         "qidi_q1_pro",
         {"\"model\":\"Qidi Q2\"", "\"preset\":\"qidi_q2\"", "\"confidence\":90",
          "\"runner_up_preset\":\"qidi_q1_pro\"", "\"runner_up_confidence\":70"}},
        {{"Mystery Printer", 40, "corexy"},
         "",
         {"\"preset\":null", "\"runner_up_preset\":null", "\"runner_up_confidence\":0"}},
    };
    for (const Row& row : rows) {
        const std::string json =
            helix::detect::format_detect_verdict(row.result, row.runner_up_preset);
        INFO(json);
        for (const char* field : row.fields) {
            CHECK(json.find(field) != std::string::npos);
        }
    }
}

TEST_CASE("populate_discovery: null, missing and non-object answers are skipped", "[detect_cmd]") {
    struct Row {
        const char* name;
        const char* info;
        const char* cfg;
        const char* hostname;
        const char* kinematics;
    };
    const Row rows[] = {
        // Voron 2.4 reports toolhead.kinematics=null; configfile is what counts.
        {"kinematics from configfile", R"({"hostname": "voronv2"})",
         R"({"configfile": {"settings": {"printer": {"kinematics": "corexy"}}}})", "voronv2",
         "corexy"},
        {"null hostname and kinematics", R"({"hostname": null})",
         R"({"configfile": {"settings": {"printer": {"kinematics": null}}}})", "", ""},
        {"no hostname key", R"({"software_version": "v0.12.0"})", "{}", "", ""},
        {"info is not an object", R"("oops")", "{}", "", ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::PrinterDiscovery disc;
        REQUIRE_NOTHROW(helix::detect::populate_discovery(disc, nlohmann::json::array({"extruder"}),
                                                          nlohmann::json::parse(row.info),
                                                          nlohmann::json::parse(row.cfg)));
        CHECK(disc.hostname() == row.hostname);
        CHECK(disc.kinematics() == row.kinematics);
    }
}

// Detection scores object_exists, macro_match and macro_exclude against printer_objects(),
// which `--detect-printer` (scripts/lib/installer/printer_seed.sh) fills only this way.

TEST_CASE("populate_discovery: the raw object list reaches detection", "[detect_cmd][objects]") {
    nlohmann::json info = {{"hostname", "voron"}};
    nlohmann::json cfg = {
        {"configfile", {{"settings", {{"printer", {{"kinematics", "corexy"}}}}}}}};

    helix::PrinterDiscovery with_qgl;
    helix::detect::populate_discovery(
        with_qgl, nlohmann::json::array({"extruder", "heater_bed", "quad_gantry_level"}), info,
        cfg);

    REQUIRE_FALSE(with_qgl.printer_objects().empty());
    REQUIRE(std::find(with_qgl.printer_objects().begin(), with_qgl.printer_objects().end(),
                      "quad_gantry_level") != with_qgl.printer_objects().end());

    // And it must actually be scored: quad_gantry_level is a 95-point signal, so
    // the same rig without it cannot score as high. Asserted comparatively so a
    // future database retune does not turn this into a maintenance chore.
    helix::PrinterDiscovery without_qgl;
    helix::detect::populate_discovery(without_qgl,
                                      nlohmann::json::array({"extruder", "heater_bed"}), info, cfg);

    auto hit = PrinterDetector::auto_detect(with_qgl);
    auto miss = PrinterDetector::auto_detect(without_qgl);
    INFO("with QGL: " << hit.type_name << " @" << hit.confidence << " / without: " << miss.type_name
                      << " @" << miss.confidence);
    REQUIRE(hit.confidence > miss.confidence);
}

TEST_CASE("populate_discovery: a macro_exclude heuristic actually excludes",
          "[detect_cmd][objects]") {
    // flashforge_ad5m_pro carries `macro_exclude SUPPORT_FORGE_X`; the ForgeX
    // sibling carries `macro_match SUPPORT_FORGE_X` at 99. A rig running ForgeX
    // must therefore land on the ForgeX entry, and the stock entry must be ruled
    // out entirely. With the object list dropped, neither heuristic can fire and
    // the stock entry wins by default - which is what our own AD5M did.
    nlohmann::json info = {{"hostname", "ad5m-pro"}};
    nlohmann::json cfg = {
        {"configfile", {{"settings", {{"printer", {{"kinematics", "corexy"}}}}}}}};
    nlohmann::json objects =
        nlohmann::json::array({"extruder", "heater_bed", "mod_params",
                               "gcode_macro SUPPORT_FORGE_X", "led chamber_light"});

    helix::PrinterDiscovery disc;
    helix::detect::populate_discovery(disc, objects, info, cfg);

    auto result = PrinterDetector::auto_detect(disc);
    INFO("detected " << result.type_name << " @" << result.confidence << " runner-up "
                     << result.runner_up_type_name);
    REQUIRE(result.type_name == "FlashForge Adventurer 5M Pro (ForgeX)");
    REQUIRE(result.type_name != "FlashForge Adventurer 5M Pro");
}
