// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/printer_capture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "config.h"
#include "core/data_root_resolver.h"
#include "klipper_extruder_naming.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <thread>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::test;
// Machine captures (prestonbrown/helixscreen#1603)
//
// Real-machine captures live in tests/fixtures/printers/<model>.json, so adding
// a printer is a capture and a file. They are OBSERVATIONS of what a machine
// reports over Moonraker, not copies of the database: the two are not supposed
// to agree, and the point of testing against them is to measure the gap.
// Transcribe them faithfully; deriving them from database entries would make
// the test circular.

namespace {

// Heuristic-class scores stay under this test-chosen bar, below the
// production autosave bar kAutosaveMinConfidence = 85 (#1284).
constexpr int kHeuristicClassCeiling = 70;

/// The hardware -> expected model rows in tests/fixtures/printers/detection_cases.json,
/// read once: each DYNAMIC_SECTION re-enters its test case, and a re-read would
/// repeat the load's assertions once per row.
const nlohmann::json& load_detection_corpus() {
    static const nlohmann::json corpus = load_printer_capture("detection_cases");
    return corpus;
}

} // namespace

/**
 * @brief Test fixture providing common hardware configurations
 */
class PrinterDetectorFixture {
  protected:
    // A real Qidi Q2 as its owner's machine reports itself (debug bundle
    // NPN3LYBJ). The capture file records why its hostname and build volume
    // look wrong for a spec sheet and must not be "fixed".
    PrinterHardwareData qidi_q2_hardware() {
        return printer_capture("qidi_q2");
    }

    // Elegoo Centauri Carbon running OpenCentauri COSMOS, as the bench machine
    // reports itself. Its hostname names neither vendor nor model; the capture
    // file records what actually identifies the machine.
    PrinterHardwareData elegoo_centauri_carbon_hardware() {
        return printer_capture("elegoo_centauri_carbon");
    }
};

// Detection corpus: hardware -> expected model. [slow]: every row scores the whole database.
//
// One row of tests/fixtures/printers/detection_cases.json per printer shape:
// the hardware a machine reports and what detection must make of it. A new
// printer is a row there, not a test case. Each key a row carries is one
// assertion on the result:
//
//   expect          identified outright as this model (detected, margin >= kDetectMinMargin)
//   detected, none  detected() is true / false
//   type_name       the winner's name, exactly (no detection implied)
//   confidence, confidence_below, margin_above   numeric bounds
//   family, runner_family   winner / runner-up is SOME model with this name prefix
//   runner_up       the runner-up, exactly
//   tie, tied       margin() == 0 / tied_count > 1: nothing separates the leaders
//   autosave        meets_autosave_threshold() is this value
//   not, contains, not_contains, runner_not_contains, contains_any   name checks
//   reason_any      the reason text names at least one of these
//   preset          the result's preset field
//
// Scoring rules whose assertions compare two detections or reach beyond the
// result stay as cases below.

TEST_CASE_METHOD(PrinterDetectorFixture, "PrinterDetector: corpus rows detect their expected model",
                 "[printer][detector][corpus][1284][ad5m][ad5x][anycubic][artillery][board_match]["
                 "build_volume][case_sensitivity][combined][cpu_arch_match][creality][elegoo]["
                 "flsun][heuristics][hostname_exclude][hostname_match][kinematics][led_match]["
                 "macros][mcu][negative][non_printer][objects][prusa][qidi][ratos][ratrig][real_"
                 "world][regression][sensor_match][sovol][steppers][tool_count][slow]") {
    const nlohmann::json& corpus = load_detection_corpus();
    auto strings = [](const nlohmann::json& row, const char* key) {
        std::vector<std::string> out;
        if (row.contains(key)) {
            for (const auto& item : row.at(key)) {
                out.push_back(item.get<std::string>());
            }
        }
        return out;
    };
    auto starts_with = [](const std::string& s, const std::string& prefix) {
        return s.rfind(prefix, 0) == 0;
    };
    auto has = [](const std::string& s, const std::string& part) {
        return s.find(part) != std::string::npos;
    };
    REQUIRE_FALSE(corpus.empty());
    for (const auto& row : corpus) {
        const std::string name = row.at("name").get<std::string>();
        // One section per row: a bad row reports on its own and the rows after it still run.
        DYNAMIC_SECTION(name) {
            helix::test::SampleChecks samples;
            std::size_t expected_checks = 0;
            const PrinterHardwareData hardware = row.contains("capture")
                                                     ? printer_capture(row.at("capture"))
                                                     : hardware_from_json(row.at("hardware"), name);
            auto result = PrinterDetector::detect(hardware);
            const std::string label =
                "row '" + name + "' detected " + result.type_name + " confidence " +
                std::to_string(result.confidence) + " runner-up " + result.runner_up_type_name +
                " " + std::to_string(result.runner_up_confidence) + " margin " +
                std::to_string(result.margin()) + " tied " + std::to_string(result.tied_count) +
                " reason: " + result.reason;

            // "expect": identified outright as this model.
            if (row.contains("expect")) {
                expected_checks += 3;
                SAMPLE_CHECK(samples, result.detected(), label);
                SAMPLE_CHECK(samples, result.type_name == row.at("expect").get<std::string>(),
                             label);
                SAMPLE_CHECK(samples, result.margin() >= PrinterDetector::kDetectMinMargin, label);
            }
            if (row.value("detected", false)) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.detected(), label);
            }
            if (row.value("none", false)) {
                ++expected_checks;
                SAMPLE_CHECK_FALSE(samples, result.detected(), label);
            }
            if (row.contains("type_name")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.type_name == row.at("type_name").get<std::string>(),
                             label);
            }
            if (row.contains("confidence")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.confidence == row.at("confidence").get<int>(), label);
            }
            if (row.contains("confidence_below")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.confidence < row.at("confidence_below").get<int>(),
                             label);
            }
            // "family" / "runner_family": the winner or runner-up is SOME model
            // of that family; "tie": nothing separates it from the runner-up.
            if (row.contains("family")) {
                ++expected_checks;
                SAMPLE_CHECK(samples,
                             starts_with(result.type_name, row.at("family").get<std::string>()),
                             label);
            }
            if (row.contains("runner_family")) {
                ++expected_checks;
                SAMPLE_CHECK(samples,
                             starts_with(result.runner_up_type_name,
                                         row.at("runner_family").get<std::string>()),
                             label);
            }
            if (row.contains("runner_up")) {
                ++expected_checks;
                SAMPLE_CHECK(samples,
                             result.runner_up_type_name == row.at("runner_up").get<std::string>(),
                             label);
            }
            if (row.value("tie", false)) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.margin() == 0, label);
            }
            if (row.value("tied", false)) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.tied_count > 1, label);
            }
            if (row.contains("margin_above")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.margin() > row.at("margin_above").get<int>(), label);
            }
            if (row.contains("autosave")) {
                ++expected_checks;
                SAMPLE_CHECK(samples,
                             PrinterDetector::meets_autosave_threshold(result) ==
                                 row.at("autosave").get<bool>(),
                             label);
            }
            for (const auto& other : strings(row, "not")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.type_name != other, label);
            }
            for (const auto& part : strings(row, "contains")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, has(result.type_name, part), label);
            }
            for (const auto& part : strings(row, "not_contains")) {
                ++expected_checks;
                SAMPLE_CHECK_FALSE(samples, has(result.type_name, part), label);
            }
            for (const auto& part : strings(row, "runner_not_contains")) {
                ++expected_checks;
                SAMPLE_CHECK_FALSE(samples, has(result.runner_up_type_name, part), label);
            }
            if (row.contains("contains_any")) {
                ++expected_checks;
                const auto parts = strings(row, "contains_any");
                SAMPLE_CHECK(
                    samples,
                    std::any_of(parts.begin(), parts.end(),
                                [&](const std::string& p) { return has(result.type_name, p); }),
                    label);
            }
            if (row.contains("reason_any")) {
                ++expected_checks;
                const auto parts = strings(row, "reason_any");
                SAMPLE_CHECK(
                    samples,
                    std::any_of(parts.begin(), parts.end(),
                                [&](const std::string& p) { return has(result.reason, p); }),
                    label);
            }
            if (row.contains("preset")) {
                ++expected_checks;
                SAMPLE_CHECK(samples, result.preset == row.at("preset").get<std::string>(), label);
            }
            samples.done(expected_checks);
        }
    }
}

TEST_CASE("PrinterDetector: corpus rows are unique and use only known keys",
          "[printer][detector][corpus]") {
    const nlohmann::json& corpus = load_detection_corpus();
    // A misspelled key would be an assertion the corpus case never makes.
    static const std::set<std::string> kRowKeys = {"name",
                                                   "note",
                                                   "capture",
                                                   "hardware",
                                                   "expect",
                                                   "detected",
                                                   "none",
                                                   "type_name",
                                                   "confidence",
                                                   "confidence_below",
                                                   "margin_above",
                                                   "family",
                                                   "runner_family",
                                                   "runner_up",
                                                   "tie",
                                                   "tied",
                                                   "autosave",
                                                   "not",
                                                   "contains",
                                                   "not_contains",
                                                   "runner_not_contains",
                                                   "contains_any",
                                                   "reason_any",
                                                   "preset"};
    std::set<std::string> names;
    for (const auto& row : corpus) {
        names.insert(row.at("name").get<std::string>());
        for (const auto& item : row.items()) {
            INFO("row '" << row.at("name").get<std::string>() << "' key " << item.key());
            CHECK(kRowKeys.count(item.key()) == 1);
        }
    }
    REQUIRE(!corpus.empty());
    REQUIRE(names.size() == corpus.size());
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: detection matches while the resident database holds no "
                 "heuristics",
                 "[printer][database][regression]") {
    // Adding a second printer in one session runs detect() again after the
    // first printer's detection and lookups have loaded the shared database.
    // Real-world repro: Voron 2.4 + Creality K2 Plus on one Sonic Pad, where the
    // K2 came back "Unknown".
    PrinterHardwareData k2_plus = printer_capture("creality_k2_plus");

    // A name lookup loads the resident database, which drops the heuristics.
    REQUIRE_FALSE(PrinterDetector::get_preset_for_name("Creality K2 Plus").empty());
    REQUIRE(PrinterDetector::get_load_status().loaded);
    REQUIRE_FALSE(PrinterDetector::resident_holds_heuristics());

    auto first = PrinterDetector::detect(k2_plus);
    CAPTURE(first.type_name, first.confidence, first.runner_up_type_name,
            first.runner_up_confidence, first.margin(), first.tied_count);
    REQUIRE(first.detected());
    REQUIRE(first.type_name == "Creality K2 Plus");
    REQUIRE(first.margin() >= PrinterDetector::kDetectMinMargin);

    // Detection leaves nothing of its heuristics copy resident, and a second
    // detection gives the same answer.
    CHECK_FALSE(PrinterDetector::resident_holds_heuristics());
    auto second = PrinterDetector::detect(k2_plus);
    REQUIRE(second.type_name == first.type_name);
    REQUIRE(second.confidence == first.confidence);
}

// K2 Plus and K2 Pro share their platform objects; the hostname or the bed names the model.
// On k2-improvements, _START_PRINT_VARS rules the stock entries out; without it the mod's are.
TEST_CASE_METHOD(PrinterDetectorFixture, "PrinterDetector: a K2 is named by its bed and its mod",
                 "[printer][build_volume][k2][k2improvements]") {
    struct Row {
        const char* hostname;
        bool mod;
        float bed;
        const char* model;
    };
    const Row rows[] = {
        {"creality-k2plus", false, 350, "Creality K2 Plus"},
        {"creality-k2pro", false, 300, "Creality K2 Pro"},
        {"creality-k2", true, 300, "Creality K2 Pro (k2-improvements)"},
        {"creality-k2", true, 350, "Creality K2 Plus (k2-improvements)"},
        {"creality-k2", false, 300, "Creality K2 Pro"},
        {"creality-k2", false, 350, "Creality K2 Plus"},
    };
    for (const auto& row : rows) {
        PrinterHardwareData hardware{
            .heaters = {"extruder", "heater_bed", "heater_generic chamber_heater"},
            .sensors = {"chamber_temp"},
            .fans = {"chamber_fan"},
            .hostname = row.hostname,
            .printer_objects = {"box", "motor_control", "fan_feedback", "load_ai", "filament_rack",
                                "heater_generic chamber_heater", "prtouch_v3"},
            .kinematics = "corexy",
            .build_volume = {.declared_bed_x = row.bed, .declared_bed_y = row.bed}};
        if (row.mod) {
            hardware.printer_objects.insert(
                hardware.printer_objects.end(),
                {"gcode_macro _START_PRINT_VARS", "gcode_macro START_PRINT"});
        }
        hardware.objects_reported = true;
        const auto result = PrinterDetector::detect(hardware);
        CAPTURE(row.hostname, row.mod, row.bed, result.type_name, result.confidence,
                result.margin());
        CHECK(result.type_name == row.model);
        CHECK(result.margin() >= PrinterDetector::kDetectMinMargin);
        if (row.mod) {
            CHECK(PrinterDetector::meets_autosave_threshold(result));
        }
    }
}

// A K2 on k2-improvements scores the mod's definitive macro on both mod entries. With no
// declared bed they tie, and the tie is about the model, which the saved type already answers.
TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: a saved model settles a tie between firmware variants",
                 "[printer][detector][mismatch][k2][k2improvements][2087]") {
    using PD = PrinterDetector;
    using MD = PD::MismatchDecision;
    PrinterHardwareData hardware{.heaters = {"extruder", "heater_bed"},
                                 .hostname = "k2plus",
                                 .printer_objects = {"motor_control", "fan_feedback", "load_ai",
                                                     "gcode_macro _START_PRINT_VARS",
                                                     "gcode_macro START_PRINT"},
                                 .kinematics = "corexy"};
    const auto tied = PD::detect(hardware);
    CAPTURE(tied.type_name, tied.confidence, tied.runner_up_type_name, tied.margin());
    REQUIRE(tied.confidence == 100);
    REQUIRE(tied.ambiguous());
    REQUIRE(tied.contenders.size() == 2);

    const std::string plus = "Creality K2 Plus (k2-improvements)";
    const std::string pro = "Creality K2 Pro (k2-improvements)";
    CHECK(PD::mismatch_subject("Creality K2 Plus", tied) == plus);
    CHECK(PD::mismatch_subject("Creality K2 Pro", tied) == pro);
    CHECK(PD::mismatch_subject("Creality K2", tied) == tied.type_name);
    struct Row {
        std::string saved;
        PD::MismatchAnswer answered;
        MD decision;
    };
    for (const Row& row :
         {Row{"Creality K2 Plus", {}, MD::Warn}, Row{"Creality K2 Pro", {}, MD::Warn},
          Row{pro, {}, MD::MatchesSavedType}, Row{"Creality K2", {}, MD::Ambiguous},
          Row{"Voron 2.4", {}, MD::Ambiguous},
          Row{"Creality K2 Plus", {"Creality K2 Plus", plus}, MD::AlreadyDismissed}}) {
        CAPTURE(row.saved);
        CHECK(PD::classify_type_mismatch(row.saved, tied, row.answered) == row.decision);
    }

    // A saved mod entry is never told it is stock, whether or not a bed separates them.
    hardware.printer_objects.insert(
        hardware.printer_objects.end(),
        {"box", "filament_rack", "heater_generic chamber_heater", "prtouch_v3"});
    hardware.hostname = "K2Plus-50C1";
    hardware.objects_reported = true;
    for (const float bed : {0.0f, 350.0f}) {
        hardware.build_volume = {.declared_bed_x = bed, .declared_bed_y = bed};
        const auto result = PD::detect(hardware);
        CAPTURE(bed, result.type_name, result.margin());
        CHECK(PD::classify_type_mismatch(plus, result, {}) == MD::MatchesSavedType);
        CHECK(PD::relate_types(plus, PD::mismatch_subject(plus, result)).relation !=
              PD::TypeRelation::DetectedVariant);
    }
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: Jacobean's firmware states a nominal build volume",
                 "[printer][detector][k2][2264]") {
    // Stepper travel on a 350 mm machine reads 352.5 mm: the firmware declares no bed.
    BuildVolume plus;
    plus.x_max = 352.5f;
    plus.y_max = 352.0f;
    plus.z_max = 352.5f;
    PrinterDetector::apply_nominal_build_volume("Creality K2 Plus (Jacobean firmware)", plus);
    CHECK(plus.printable_x() == 350.0f);
    CHECK(plus.printable_y() == 350.0f);
    CHECK(plus.printable_z() == 350.0f);
    // The raw travel the detection heuristics read is untouched.
    CHECK(plus.x_max == 352.5f);
    CHECK(plus.z_max == 352.5f);

    BuildVolume pro;
    pro.x_max = 307.0f;
    pro.y_max = 307.0f;
    pro.z_max = 307.0f;
    PrinterDetector::apply_nominal_build_volume("Creality K2 Pro (Jacobean firmware)", pro);
    CHECK(pro.printable_x() == 300.0f);
    CHECK(pro.printable_z() == 300.0f);

    // A printer without the block keeps its travel.
    BuildVolume stock;
    stock.x_max = 353.0f;
    stock.z_max = 353.0f;
    PrinterDetector::apply_nominal_build_volume("Creality K2 Plus", stock);
    CHECK(stock.nominal_x == 0.0f);
    CHECK(stock.printable_z() == 353.0f);
}

// The replacement firmware ships a _START_PRINT_VARS of its own, the macro the
// k2-improvements entries read as definitive; extended_zone_transform tells it apart. It runs
// on the K2 Plus and Pro alike and declares no bed, so stepper travel names the model. No K2
// Pro on it has been captured: that machine is the Plus capture with the K2 Pro config's travel.
TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: Jacobean's firmware is its own entry, named by its travel",
                 "[printer][detector][build_volume][mismatch][k2][k2improvements][2087][2148]") {
    using PD = PrinterDetector;
    for (const char* capture :
         {"creality_k2_plus_jacobean", "creality_k2_plus_jacobean_cartographer"}) {
        for (const bool reported : {false, true}) {
            PrinterHardwareData hardware = printer_capture(capture);
            hardware.objects_reported = reported;
            const auto result = PD::detect(hardware);
            CAPTURE(capture, reported, result.type_name, result.confidence, result.margin());

            REQUIRE(result.type_name == "Creality K2 Plus (Jacobean firmware)");
            CHECK(result.contenders ==
                  std::vector<std::string>{"Creality K2 Plus (Jacobean firmware)"});
            CHECK(result.margin() >= PD::kDetectMinMargin);
            CHECK(PD::meets_autosave_threshold(result));
            CHECK(result.runner_up_type_name.find("k2-improvements") == std::string::npos);
            CHECK(PD::classify_type_mismatch("Creality K2 Plus", result, {}) ==
                  PD::MismatchDecision::Warn);
            CHECK(PD::classify_type_mismatch(result.type_name, result, {}) ==
                  PD::MismatchDecision::MatchesSavedType);
        }
    }
    const std::string plus = "Creality K2 Plus (Jacobean firmware)";
    const auto from_stock = PD::relate_types("Creality K2 Plus", plus);
    CHECK(from_stock.relation == PD::TypeRelation::DetectedVariant);
    CHECK(from_stock.detected_label == "Jacobean firmware");
    const auto from_mod = PD::relate_types("Creality K2 Plus (k2-improvements)", plus);
    CHECK(from_mod.relation == PD::TypeRelation::SiblingVariants);
    CHECK(from_mod.saved_label == "k2-improvements");

    PrinterHardwareData pro = printer_capture("creality_k2_plus_jacobean");
    auto& objects = pro.printer_objects;
    objects.erase(
        std::remove_if(objects.begin(), objects.end(),
                       [](const std::string& o) { return o == "stepper_z1" || o == "z_tilt"; }),
        objects.end());
    pro.build_volume = {
        .x_min = -4.0f, .x_max = 302.0f, .y_min = -6.5f, .y_max = 302.0f, .z_max = 303.0f};
    const auto named = PD::detect(pro);
    REQUIRE(named.type_name == "Creality K2 Pro (Jacobean firmware)");
    CHECK(named.margin() >= PD::kDetectMinMargin);
    CHECK(PD::meets_autosave_threshold(named));

    // Without travel the two stay a tie nothing may save.
    pro.build_volume = {};
    const auto tied = PD::detect(pro);
    CHECK(tied.type_name.find("(Jacobean firmware)") != std::string::npos);
    CHECK(tied.runner_up_type_name.find("(Jacobean firmware)") != std::string::npos);
    CHECK(tied.margin() == 0);
    CHECK_FALSE(PD::meets_autosave_threshold(tied));

    const auto stock = PD::detect(printer_capture("creality_k2_pro"));
    REQUIRE(stock.type_name == "Creality K2 Pro");
    for (const auto& contender : stock.contenders) {
        CHECK(contender.find("Jacobean") == std::string::npos);
    }
}

TEST_CASE("PrinterDetector: a tied model sharing the saved model's picture does not settle the tie",
          "[printer][detector][mismatch]") {
    // The Neptune 4 line shares one image across four sizes. A Max tied with
    // another machine is no evidence that a saved Pro is really a Max.
    PrinterDetectionResult tied{"Elegoo Neptune 4 Max", 95, "tied"};
    tied.runner_up_type_name = "Voron 2.4";
    tied.runner_up_confidence = 95;
    tied.contenders = {"Elegoo Neptune 4 Max", "Voron 2.4"};
    REQUIRE(tied.ambiguous());

    CHECK(PrinterDetector::mismatch_subject("Elegoo Neptune 4 Pro", tied) == tied.type_name);
    CHECK(PrinterDetector::classify_type_mismatch("Elegoo Neptune 4 Pro", tied, {}) ==
          PrinterDetector::MismatchDecision::Ambiguous);
}

TEST_CASE("PrinterDetector: auto_detect counts a parsed temperature_sensor weightValue",
          "[printer][detector][1981]") {
    // weightValue is a spool-weight reading, not a temperature: parse_objects keeps it out of
    // sensors(), so the FlashForge heuristics must read it from printer_objects. On this
    // otherwise anonymous machine it is the only FlashForge evidence.
    auto detect = [](bool with_weight) {
        nlohmann::json objects = {"extruder", "heater_bed"};
        if (with_weight) {
            objects.push_back("temperature_sensor weightValue");
        }
        helix::PrinterDiscovery parsed;
        parsed.parse_objects(objects);
        parsed.set_hostname("test");
        REQUIRE(parsed.sensors().empty());
        return PrinterDetector::auto_detect(parsed);
    };

    const auto with_weight = detect(true);
    const auto without_weight = detect(false);
    CAPTURE(with_weight.type_name, with_weight.confidence, without_weight.type_name,
            without_weight.confidence);
    CHECK(with_weight.type_name.rfind("FlashForge", 0) == 0);
    CHECK(with_weight.confidence > without_weight.confidence);
}

TEST_CASE("PrinterDetector: auto_detect carries the reported flag from discovery",
          "[printer][led_required][1498]") {
    // The flag is set by parsing an object list, never by hand: a discovery
    // that parsed one reports absences, one that did not stays silent.
    helix::PrinterDiscovery parsed;
    parsed.parse_objects(
        nlohmann::json::array({"extruder", "heater_bed", "temperature_sensor tvocValue",
                               "temperature_sensor weightValue"}));
    parsed.set_hostname("flashforge-ad5m-pro");
    parsed.set_kinematics("corexy");
    REQUIRE(parsed.objects_reported());
    CHECK(PrinterDetector::auto_detect(parsed).type_name == "FlashForge Adventurer 5M");

    helix::PrinterDiscovery unparsed;
    unparsed.set_hostname("flashforge-ad5m-pro");
    unparsed.set_kinematics("corexy");
    REQUIRE_FALSE(unparsed.objects_reported());
    CHECK(PrinterDetector::auto_detect(unparsed).type_name == "FlashForge Adventurer 5M Pro");

    parsed.clear();
    CHECK_FALSE(parsed.objects_reported());
}

namespace {
// Stock Q2 on 1.1.1 firmware (no M4029 macro). The 01.01.02+ generation adds
// M4029, which the caller appends for that firmware.
PrinterHardwareData stock_q2_hardware(bool with_m4029) {
    PrinterHardwareData hardware = printer_capture("qidi_q2_stock");
    if (with_m4029) {
        hardware.printer_objects.emplace_back("gcode_macro M4029");
    }
    return hardware;
}
} // namespace

// probe_air and multi_color_controller are QIDI firmware objects shared across the range
// (#1047). 01.01.02+ adds an M4029 macro, which vetoes the Artillery M1 Pro but not the Max 4.
TEST_CASE("PrinterDetector: a stock Q2 is never an Artillery or another QIDI",
          "[printer][qidi][q2][regression]") {
    auto result = PrinterDetector::detect(stock_q2_hardware(/*with_m4029=*/false));
    CAPTURE(result.type_name, result.runner_up_type_name, result.margin());
    REQUIRE(result.type_name == "Qidi Q2");
    CHECK(PrinterDetector::meets_autosave_threshold(result));

    const auto newer = PrinterDetector::detect(stock_q2_hardware(/*with_m4029=*/true));
    REQUIRE(newer.detected());
    CHECK(newer.type_name != "Artillery M1 Pro");
    CHECK(newer.type_name != "Qidi Max 4");
}

// Real machines whose hostname names no model, read through discovery's own
// object parse. The objects alone either name the machine or leave an honest
// tie that includes it; they never name another one.
namespace {
/// @p adjust edits what discovery read before detection runs.
PrinterDetectionResult detect_fleet_capture(
    const char* name,
    const std::function<void(helix::PrinterDiscovery&, BuildVolume&)>& adjust = nullptr) {
    const auto cap = helix::test::load_printer_capture(name);
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(cap.at("printer_objects"));
    discovery.set_hostname(cap.at("hostname").get<std::string>());
    discovery.set_kinematics(cap.value("kinematics", std::string{}));
    discovery.set_mcu(cap.value("mcu", std::string{}));
    BuildVolume volume = helix::test::printer_capture(name).build_volume;
    if (adjust) {
        adjust(discovery, volume);
    }
    discovery.set_build_volume(volume);
    return PrinterDetector::auto_detect(discovery);
}
} // namespace

TEST_CASE("PrinterDetector: a fleet machine is named from its objects, or ties honestly",
          "[printer][detector][fleet][qidi][2351]") {
    struct Row {
        const char* capture;
        const char* model;
        std::optional<bool> autosave;
        std::vector<std::string> contenders; ///< checked when the objects leave a tie
    };
    const Row rows[] = {
        // The Q2 probes with probe_air, the Plus 4 with qdprobe and smart_effector.
        {"qidi_q2_fleet", "Qidi Q2", std::nullopt, {}},
        {"qidi_plus_4_stock", "Qidi Plus 4", std::nullopt, {}},
        {"flashforge_ad5x_afclite", "FlashForge Adventurer 5X", true, {}},
        {"qidi_q2_load_cell", "Qidi Q2", true, {}},
        {"flsun_s1_generic_host", "FLSUN S1 / S1 Pro", true, {}},
        {"creality_k2_plus_stock_generic_host", "Creality K2 Plus", true, {}},
        {"creality_k2_plus_k2improvements_generic_host",
         "Creality K2 Plus (k2-improvements)",
         true,
         {}},
        {"sovol_sv08_generic_host", "Sovol SV08", true, {}},
        // The 300 mm bed rules out the K1's 220 mm siblings: offered, not saved.
        {"creality_k1_max_generic_host", "Creality K1 Max", false, {}},
        {"creality_k1c_generic_host", "", false, {"Creality K1", "Creality K1C"}},
        {"creality_ender3_v3_generic_host",
         "",
         false,
         {"Creality Ender-3 V3", "PrusaWire", "Voron Switchwire"}},
    };
    for (const auto& row : rows) {
        const auto result = detect_fleet_capture(row.capture);
        CAPTURE(row.capture, result.type_name, result.confidence, result.runner_up_type_name,
                result.margin());
        if (row.contenders.empty()) {
            CHECK(result.type_name == row.model);
            CHECK(result.margin() >= PrinterDetector::kDetectMinMargin);
        } else {
            auto contenders = result.contenders;
            std::sort(contenders.begin(), contenders.end());
            CHECK(contenders == row.contenders);
        }
        if (row.autosave) {
            CHECK(PrinterDetector::meets_autosave_threshold(result) == *row.autosave);
        }
    }
}

// A size rule judges only what the configfile reported: with no volume the K2
// family's objects tie again rather than losing or gaining a member.
TEST_CASE("PrinterDetector: an unreported size excludes nobody",
          "[printer][detector][build_volume]") {
    auto hardware = helix::test::printer_capture("creality_k2_plus_stock_generic_host");
    const float height = GENERATE(0.0f, 270.0f, 303.0f, 360.0f);
    hardware.build_volume.z_max = height;
    auto contenders = PrinterDetector::detect(hardware).contenders;
    std::sort(contenders.begin(), contenders.end());
    CAPTURE(height);
    if (height == 0.0f) {
        CHECK(contenders ==
              std::vector<std::string>{"Creality K2", "Creality K2 Plus", "Creality K2 Pro"});
    } else {
        const char* model = height < 280.0f   ? "Creality K2"
                            : height < 320.0f ? "Creality K2 Pro"
                                              : "Creality K2 Plus";
        CHECK(contenders == std::vector<std::string>{model});
    }
}

// An owner can lower a travel limit. Between and beyond the sizes the models
// ship with (the windows' edges and both sides of them here), a family always
// keeps a member: ruling all of them out would hand
// a K2 package install the family's default, saved without a question.
TEST_CASE("PrinterDetector: no size rules out a whole printer family",
          "[printer][detector][build_volume]") {
    struct Row {
        const char* capture;
        const char* family;
        float BuildVolume::*axis;
        std::vector<int> sizes;
    };
    const auto row =
        GENERATE(Row{"creality_k2_plus_stock_generic_host",
                     "Creality K2",
                     &BuildVolume::z_max,
                     {200, 284, 285, 286, 288, 291, 324, 325, 326, 330, 336, 381, 420}},
                 Row{"creality_k1_max_generic_host",
                     "Creality K1",
                     &BuildVolume::x_max,
                     {200, 261, 265, 269, 270, 271, 275, 281, 340}});
    std::vector<std::string> ruled_out;
    for (const int mm : row.sizes) {
        const auto result =
            detect_fleet_capture(row.capture, [&](helix::PrinterDiscovery&, BuildVolume& volume) {
                volume.*row.axis = static_cast<float>(mm);
            });
        if (result.type_name.rfind(row.family, 0) != 0) {
            ruled_out.push_back(std::to_string(mm) + ": " + result.type_name);
        }
    }
    CAPTURE(row.capture);
    CHECK(ruled_out == std::vector<std::string>{});
}

TEST_CASE("PrinterDetector: a hostname that names the model outranks its size",
          "[printer][detector][build_volume]") {
    struct Row {
        const char* capture;
        const char* hostname;
        float BuildVolume::*axis;
        float mm;
        const char* model;
    };
    // 330 is a lowered K2 Plus; 303 and 270 are the K2 Pro's and the K2's own heights.
    // "creality" names a maker, so there the size still decides.
    const char* k2 = "creality_k2_plus_stock_generic_host";
    const auto row =
        GENERATE_COPY(Row{k2, "K2Plus-50C1", &BuildVolume::z_max, 330, "Creality K2 Plus"},
                      Row{k2, "K2Plus-50C1", &BuildVolume::z_max, 303, "Creality K2 Plus"},
                      Row{k2, "K2Plus-50C1", &BuildVolume::z_max, 270, "Creality K2 Plus"},
                      Row{k2, "creality", &BuildVolume::z_max, 303, "Creality K2 Pro"},
                      Row{"creality_k1_max_generic_host", "K1Max-50C1", &BuildVolume::x_max, 255,
                          "Creality K1 Max"});
    const auto result = detect_fleet_capture(
        row.capture, [&](helix::PrinterDiscovery& discovery, BuildVolume& volume) {
            discovery.set_hostname(row.hostname);
            volume.*row.axis = row.mm;
        });
    CAPTURE(row.hostname, row.mm, result.type_name, result.confidence, result.margin());
    CHECK(result.type_name == row.model);
    CHECK(PrinterDetector::meets_autosave_threshold(result));
}

// The SV08's three limits together rule out a Voron 2.4; a 350 mm 2.4 shares
// at most two of them.
TEST_CASE("PrinterDetector: a 350 mm Voron 2.4 is not ruled out by an SV08's size",
          "[printer][detector][build_volume]") {
    auto hardware = helix::test::printer_capture("sovol_sv08_generic_host");
    hardware.build_volume.z_max = GENERATE(0.0f, 330.0f);
    const auto result = PrinterDetector::detect(hardware);
    CAPTURE(hardware.build_volume.z_max, result.type_name, result.confidence);
    CHECK(result.type_name == "Voron 2.4");
}

// HelixScreen's own macro pack adds _HELIX_PHASE_Z_TILT to any printer.
TEST_CASE("PrinterDetector: a macro's name is not a hardware object",
          "[printer][detector][objects]") {
    const PrinterHardwareData bare{.heaters = {"extruder", "heater_bed"},
                                   .hostname = "localhost",
                                   .printer_objects = {"bed_mesh"},
                                   .kinematics = "corexy",
                                   .objects_reported = true};
    auto with_macros = bare;
    for (const char* name : {"_HELIX_PHASE_Z_TILT", "QUAD_GANTRY_LEVEL", "RELOAD_CAMERA"}) {
        with_macros.printer_objects.push_back(std::string("gcode_macro ") + name);
    }
    const auto expected = PrinterDetector::detect(bare);
    const auto result = PrinterDetector::detect(with_macros);
    CAPTURE(result.type_name, result.confidence);
    CHECK(result.confidence == expected.confidence);
    CHECK(result.contenders == expected.contenders);

    // A pattern that names a macro still reaches it.
    auto ratos = bare;
    ratos.printer_objects.emplace_back("gcode_macro RatOS");
    CHECK(PrinterDetector::detect(ratos).confidence > expected.confidence);
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: a detection result carries its own margin into the warning "
                 "decision",
                 "[printer][detector][qidi][q2][mismatch]") {
    // The overload the running app calls. It reads the margin off the result
    // rather than being handed one, so a tie reaches the decision as a tie: a
    // caller that lost the value would otherwise warn on evidence that fits
    // several models equally (prestonbrown/helixscreen#1431). Without its
    // probe_air a Q2 carries nothing that separates it from the older QIDIs.
    auto probeless = stock_q2_hardware(/*with_m4029=*/false);
    auto& objects = probeless.printer_objects;
    objects.erase(std::remove(objects.begin(), objects.end(), "probe_air"), objects.end());
    const auto tied = PrinterDetector::detect(probeless);
    REQUIRE(tied.detected());
    REQUIRE(tied.margin() == 0);
    CHECK(PrinterDetector::classify_type_mismatch("Qidi Max 4", tied, {}) ==
          PrinterDetector::MismatchDecision::Ambiguous);

    // The counterpart, so declining a tie does not become declining everything:
    // the same machine naming itself is separated, and does warn.
    auto identified_hw = qidi_q2_hardware();
    identified_hw.hostname = "QIDI@Q2";
    const auto identified = PrinterDetector::detect(identified_hw);
    CHECK(identified.type_name == "Qidi Q2");
    CHECK(PrinterDetector::meets_autosave_threshold(identified));
    REQUIRE(identified.margin() >= PrinterDetector::kDetectMinMargin);
    // An owner who saved Q2 is told nothing (#1431).
    CHECK(PrinterDetector::classify_type_mismatch("Qidi Q2", identified, {}) ==
          PrinterDetector::MismatchDecision::MatchesSavedType);
    CHECK(PrinterDetector::classify_type_mismatch("Qidi Max 4", identified, {}) ==
          PrinterDetector::MismatchDecision::Warn);

    // A pass that identified nothing is not a contradiction of anything.
    PrinterDetectionResult undetected;
    CHECK(PrinterDetector::classify_type_mismatch("Qidi Max 4", undetected, {}) ==
          PrinterDetector::MismatchDecision::NoDetection);
}

TEST_CASE("PrinterDetector: relate_types names the variant between two entries for one machine",
          "[detector][mismatch][type-mismatch]") {
    using Relation = PrinterDetector::TypeRelation;
    const std::vector<PrinterDetector::VariantEntry> entries = {
        {"k2", "K2 Plus", "", ""},
        {"k2_mod", "K2 Plus (mod)", "k2", "mod"},
        {"k2_cfs", "K2 Plus (CFS)", "k2", "CFS"},
        {"voron", "Voron 2.4", "", ""},
        {"orphan", "Orphan (mod)", "no_such_id", "mod"},
        {"unlabeled", "K2 Plus (unlabeled)", "k2", ""},
    };

    SECTION("detected is a variant of the saved base") {
        const auto r = PrinterDetector::relate_types(entries, "K2 Plus", "K2 Plus (mod)");
        CHECK(r.relation == Relation::DetectedVariant);
        CHECK(r.base == "K2 Plus");
        CHECK(r.detected_label == "mod");
        CHECK(r.saved_label.empty());
    }
    SECTION("saved is a variant and the hardware looks like its base") {
        const auto r = PrinterDetector::relate_types(entries, "K2 Plus (CFS)", "K2 Plus");
        CHECK(r.relation == Relation::SavedVariant);
        CHECK(r.base == "K2 Plus");
        CHECK(r.saved_label == "CFS");
        CHECK(r.detected_label.empty());
    }
    SECTION("both are variants of one base") {
        const auto r = PrinterDetector::relate_types(entries, "K2 Plus (CFS)", "K2 Plus (mod)");
        CHECK(r.relation == Relation::SiblingVariants);
        CHECK(r.base == "K2 Plus");
        CHECK(r.saved_label == "CFS");
        CHECK(r.detected_label == "mod");
    }
    SECTION("unrelated models, either way round") {
        for (const auto& [saved, detected] :
             {std::pair{"Voron 2.4", "K2 Plus (mod)"}, std::pair{"K2 Plus", "Voron 2.4"},
              std::pair{"K2 Plus (mod)", "Voron 2.4"}}) {
            INFO(saved << " vs " << detected);
            const auto r = PrinterDetector::relate_types(entries, saved, detected);
            CHECK(r.relation == Relation::DifferentModel);
            CHECK(r.base.empty());
            CHECK(r.saved_label.empty());
            CHECK(r.detected_label.empty());
        }
    }
    SECTION("a variant_of naming no entry is a model of its own") {
        CHECK(PrinterDetector::relate_types(entries, "K2 Plus", "Orphan (mod)").relation ==
              Relation::DifferentModel);
        CHECK(PrinterDetector::relate_types(entries, "Orphan (mod)", "K2 Plus (mod)").relation ==
              Relation::DifferentModel);
    }
    SECTION("a variant without a label is a model of its own") {
        CHECK(PrinterDetector::relate_types(entries, "K2 Plus", "K2 Plus (unlabeled)").relation ==
              Relation::DifferentModel);
    }
    SECTION("a name outside the entries relates to nothing") {
        CHECK(PrinterDetector::relate_types(entries, "My Custom Rig", "K2 Plus").relation ==
              Relation::DifferentModel);
    }
}

TEST_CASE("PrinterDetector: the bundled database relates its firmware and add-on variants",
          "[detector][mismatch][type-mismatch]") {
    using Relation = PrinterDetector::TypeRelation;
    const auto mod =
        PrinterDetector::relate_types("Creality K2 Plus", "Creality K2 Plus (k2-improvements)");
    CHECK(mod.relation == Relation::DetectedVariant);
    CHECK(mod.base == "Creality K2 Plus");
    CHECK(mod.detected_label == "k2-improvements");

    const auto stock = PrinterDetector::relate_types("FlashForge Adventurer 5M Pro (ForgeX)",
                                                     "FlashForge Adventurer 5M Pro");
    CHECK(stock.relation == Relation::SavedVariant);
    CHECK(stock.base == "FlashForge Adventurer 5M Pro");
    CHECK(stock.saved_label == "ForgeX");

    CHECK(PrinterDetector::relate_types("Creality K1 (with CFS)", "Creality K1 Max").relation ==
          Relation::DifferentModel);
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: an original Centauri Carbon is never scored as a CC2",
                 "[printer][real_world][elegoo][cc2]") {
    // The hostname is user-editable: the second CC1 on a farm can be named this.
    auto hw = elegoo_centauri_carbon_hardware();
    hw.hostname = "centauri-carbon-2";

    const auto result = PrinterDetector::detect(hw);

    CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
            result.runner_up_confidence);
    CHECK(result.type_name == "Elegoo Centauri Carbon");
    CHECK(result.runner_up_type_name != "Elegoo Centauri Carbon 2");
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: _START_PRINT_VARS off corexy is not a k2-improvements K2",
                 "[printer][real_world][flsun][k2][macros]") {
    // The T1 Pro's macros.cfg carries a user _START_PRINT_VARS, the macro the
    // k2-improvements entry reads as definitive. A neutral hostname leaves only the
    // macro and the hardware to decide.
    auto hardware = printer_capture("flsun_t1_pro");
    hardware.hostname = "mainsailos";
    REQUIRE(std::find(hardware.printer_objects.begin(), hardware.printer_objects.end(),
                      "gcode_macro _START_PRINT_VARS") != hardware.printer_objects.end());

    for (const char* kinematics : {"delta", "cartesian"}) {
        hardware.kinematics = kinematics;
        auto result = PrinterDetector::detect(hardware);
        CAPTURE(kinematics, result.type_name, result.confidence, result.runner_up_type_name);
        CHECK(result.type_name.find("k2-improvements") == std::string::npos);
        CHECK(result.runner_up_type_name.find("k2-improvements") == std::string::npos);
    }
}

TEST_CASE("PrinterDetector: Pre-print option set lookup", "[printer][capabilities]") {
    const auto ad5m = PrinterDetector::get_pre_print_option_set("flashforge ADVENTURER 5m pro");
    REQUIRE(ad5m.macro_name == "START_PRINT");
    const PrePrintOption* bed_mesh = ad5m.find("bed_mesh");
    REQUIRE(bed_mesh != nullptr);
    REQUIRE(bed_mesh->strategy_kind == PrePrintStrategyKind::MacroParam);
    const auto* macro = std::get_if<PrePrintStrategyMacroParam>(&bed_mesh->strategy);
    REQUIRE(macro != nullptr);
    CHECK(macro->param_name == "SKIP_LEVELING");
    CHECK(macro->skip_value == "1");
    CHECK(macro->enable_value == "0");

    const auto k1 = PrinterDetector::get_pre_print_option_set("Creality K1");
    CHECK(k1.setup_gcode == "PRINT_PREPARED");
    const PrePrintOption* k1_mesh = k1.find("bed_mesh");
    REQUIRE(k1_mesh != nullptr);
    const auto* k1_macro = std::get_if<PrePrintStrategyMacroParam>(&k1_mesh->strategy);
    REQUIRE(k1_macro != nullptr);
    CHECK(k1_macro->param_name == "PREPARE");

    // Voron macros are the owner's own, and an unknown name has no entry.
    CHECK(PrinterDetector::get_pre_print_option_set("Voron 2.4").empty());
    CHECK(PrinterDetector::get_pre_print_option_set("Nonexistent Printer Model XYZ").empty());
}

TEST_CASE("PrinterDetector: the picker list, its entries and its indices agree",
          "[printer][extensions][selector][kinematics_filter]") {
    PrinterDetector::reload();
    for (const char* kinematics : {"", "delta", "corexy"}) {
        INFO("kinematics=" << kinematics);
        const auto& names = PrinterDetector::get_list_names(kinematics);
        const auto& entries = PrinterDetector::get_list_entries(kinematics);
        REQUIRE(entries.size() == names.size());
        REQUIRE(names.size() > 2);
        CHECK(names[names.size() - 2] == "Custom/Other");
        CHECK(names.back() == "Unknown");
        for (size_t i = 0; i < names.size(); ++i) {
            INFO("entry " << names[i]);
            CHECK(entries[i].name == names[i]);
            // Every machine has a vendor to drill into; the two pseudo-entries have none.
            CHECK(entries[i].manufacturer.empty() == (i + 2 >= names.size()));
        }
    }
    const auto& entries = PrinterDetector::get_list_entries("");
    const auto ad5m = std::find_if(entries.begin(), entries.end(), [](const PrinterListEntry& e) {
        return e.name == "FlashForge Adventurer 5M";
    });
    REQUIRE(ad5m != entries.end());
    CHECK(ad5m->manufacturer == "FlashForge");

    const int unknown = PrinterDetector::get_unknown_list_index();
    CHECK(PrinterDetector::find_list_index("voron 2.4") ==
          PrinterDetector::find_list_index("VORON 2.4"));
    CHECK(PrinterDetector::find_list_index("Voron 2.4") != unknown);
    CHECK(PrinterDetector::find_list_index("Nonexistent Printer XYZ123") == unknown);
    const int delta_unknown = PrinterDetector::get_unknown_list_index("delta");
    CHECK(PrinterDetector::find_list_index("Doron Velta", "delta") != delta_unknown);
    CHECK(PrinterDetector::find_list_index("Voron 2.4", "delta") == delta_unknown);
}

TEST_CASE("PrinterDetector: a kinematics filter keeps its own class and drops the others",
          "[printer][kinematics_filter]") {
    PrinterDetector::reload();

    // Kalico's limited_* and hybrid_* kinematics filter as the class they name.
    struct Row {
        const char* filter;
        std::vector<std::string> includes;
        std::vector<std::string> excludes;
    };
    const Row rows[] = {
        {"delta", {"FLSUN V400", "Doron Velta"}, {"Voron 2.4"}},
        {"corexy", {"Voron 2.4"}, {"FLSUN V400"}},
        {"limited_corexy", {"Voron 2.4", "Voron Trident"}, {"FLSUN V400"}},
        {"hybrid_corexy", {"Voron 2.4"}, {"FLSUN V400"}},
        {"limited_cartesian", {"Creality Ender 3"}, {"Voron 2.4"}},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.filter) {
            const auto& names = PrinterDetector::get_list_names(row.filter);
            auto listed = [&names](const std::string& name) {
                return std::find(names.begin(), names.end(), name) != names.end();
            };
            for (const auto& name : row.includes) {
                CHECK(listed(name));
            }
            for (const auto& name : row.excludes) {
                CHECK_FALSE(listed(name));
            }
            // Custom/Other and Unknown close every filtered list.
            REQUIRE(names.size() >= 2);
            CHECK(names[names.size() - 2] == "Custom/Other");
            CHECK(names.back() == "Unknown");
        }
    }
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: tool_count counts only strict extruder names",
                 "[printer][heuristics][tool_count][1502]") {
    // extruder_mixing passes the loose "extruder"-prefix test discovery uses
    // when building the heater list (printer_discovery.h keeps it deliberately:
    // sensor enumeration), so a name like this reaches hardware.heaters — but
    // it is not a numbered extruder, and a tool count is exactly what the
    // strict grammar exists for. Counting it would inflate 3 real extruders to
    // tool_count_4 and select the AD5X profile.
    REQUIRE_FALSE(helix::is_extruder_name("extruder_mixing"));

    PrinterHardwareData hardware{
        .heaters = {"extruder", "extruder1", "extruder2", "extruder_mixing", "heater_bed"},
        .sensors = {},
        .fans = {},
        .leds = {},
        .hostname = "shop-printer-7",
        .printer_objects = {},
        .steppers = {},
        .kinematics = "corexy"};

    auto result = PrinterDetector::detect(hardware);
    CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
            result.runner_up_confidence, result.margin(), result.tied_count);

    // Three extruders must not satisfy tool_count_4 through a loose-prefix
    // heater name. With tool_count cold, scoring rests on kinematics alone:
    // a corexy tie at 40 broken by database order, so the tie is pinned by
    // margin and the winner by name — under loose counting AD5X's
    // tool_count_4 fires and it wins outright at 88.
    REQUIRE(result.detected());
    REQUIRE(result.margin() == 0);
    REQUIRE(result.type_name == "Voron 2.4");
}

// Creator 5 Pro Detection Tests (two firmwares, one machine)
// The same hardware runs either the FlashForge fork (K4C5: ff_* printer
// objects) or Z-Mod (ghzserg/z_c5pro: no ff_* objects, but head-dock grab
// buttons). zmod_color alone is NOT a C5 fingerprint - AD5X Z-Mod carries it
// too - so the directional pairs below pin all three ways the entries can
// steal each other's machine.

namespace {

/// A Creator 5 on OpenCreator, from opencreator-fs fs/usr/data/config:
/// creator5_toolchanger (printer.creator5.cfg), AFC standalone with its
/// tool_start runout switches (printer.afc-standalone.cfg), the wheel motion
/// sensors (printer.filament.cfg) and the stock dock/grab buttons
/// (printer.base.cfg). @p pro adds printer.pro.cfg's chamber hardware.
PrinterHardwareData opencreator_c5_hardware(bool pro) {
    PrinterHardwareData hardware{
        .heaters = {"extruder", "extruder1", "extruder2", "extruder3", "heater_bed"},
        .sensors = {},
        .fans = {"heater_fan heat_fan", "fan_generic fanM106"},
        .leds = {"led chamber_led"},
        .hostname = "creator5",
        .printer_objects = {"creator5_toolchanger", "AFC", "AFC_Toolchanger Tools"},
        .steppers = {},
        .kinematics = "corexy",
        .cpu_arch = "mips",
        .objects_reported = true};
    for (int i = 0; i < 4; ++i) {
        const std::string n = std::to_string(i);
        hardware.printer_objects.push_back("AFC_extruder extruder" + n);
        hardware.printer_objects.push_back("AFC_lane extruder" + n);
        hardware.printer_objects.push_back("filament_switch_sensor extruder" + n + "_tool_start");
        hardware.printer_objects.push_back("filament_motion_sensor fm_ex" + n);
    }
    for (int i = 1; i <= 4; ++i) {
        hardware.printer_objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        hardware.printer_objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    if (pro) {
        hardware.heaters.push_back("heater_generic chamber_heater");
        hardware.fans.insert(hardware.fans.end(),
                             {"fan_generic chamber_fan", "fan_generic chamber_loop_fan",
                              "fan_generic chamber_cool_fan"});
        hardware.printer_objects.insert(
            hardware.printer_objects.end(),
            {"heater_generic chamber_heater", "heater_fan_throttled chamber_heat_fan"});
    }
    return hardware;
}

} // namespace

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: OpenCreator's creator5_toolchanger establishes both models",
                 "[printer][heuristics][creator5]") {
    const bool pro = GENERATE(false, true);
    CAPTURE(pro);
    auto result = PrinterDetector::detect(opencreator_c5_hardware(pro));
    CAPTURE(result.type_name, result.confidence, result.reason, result.runner_up_type_name,
            result.runner_up_confidence, result.margin(), result.tied_count);

    REQUIRE(result.detected());
    REQUIRE(result.type_name == (pro ? "FlashForge Creator 5 Pro" : "FlashForge Creator 5"));
    REQUIRE(result.margin() >= PrinterDetector::kDetectMinMargin);
    // The changer extra itself identifies the machine, not the grab buttons.
    CHECK(result.best_single_confidence == 99);
}

// 'heater_generic chamber_heater' is a config name any enclosed printer can carry, so
// outside the Creator 5 line it must not identify the Pro.
TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: a chamber heater alone is not a Creator 5 Pro",
                 "[printer][heuristics][creator5]") {
    PrinterHardwareData hardware = printer_capture("voron_trident_tzt85mq3");
    hardware.hostname = "";
    hardware.heaters.push_back("heater_generic chamber_heater");
    hardware.printer_objects.push_back("heater_generic chamber_heater");

    auto result = PrinterDetector::detect(hardware);
    CAPTURE(result.type_name, result.runner_up_type_name, result.margin());
    REQUIRE(result.type_name == "Voron Trident");
    CHECK(result.runner_up_type_name.find("Creator 5") == std::string::npos);
}

TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: Z-Mod's codename names the Creator 5 model, not the chamber "
                 "heater",
                 "[printer][heuristics][creator5][1881]") {
    // A rooted non-Pro publishes the same chamber heater, chamber fans and
    // ptcTemp sensor as the Pro (#1881), so the object list cannot tell them
    // apart. Z-Mod copies the stock firmware's model into the distribution
    // codename: "Creator5Pro <version>" or "Creator5 <version>".
    PrinterHardwareData hardware = printer_capture("flashforge_creator5_pro_zmod");
    REQUIRE(hardware.os_codename == "Creator5Pro 2.0.0");

    SECTION("the Pro's own capture is a Creator 5 Pro") {
        auto result = PrinterDetector::detect(hardware);
        CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
                result.runner_up_confidence, result.margin(), result.tied_count);

        REQUIRE(result.type_name == "FlashForge Creator 5 Pro");
        REQUIRE(result.margin() >= PrinterDetector::kDetectMinMargin);
    }

    SECTION("the same objects under a non-Pro codename are a Creator 5") {
        hardware.os_codename = "Creator5 2.0.0";
        auto result = PrinterDetector::detect(hardware);
        CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
                result.runner_up_confidence, result.margin(), result.tied_count);

        REQUIRE(result.type_name == "FlashForge Creator 5");
        REQUIRE(result.margin() >= PrinterDetector::kDetectMinMargin);
    }

    SECTION("auto_detect reads the codename discovery parsed") {
        const auto cap = helix::test::load_printer_capture("flashforge_creator5_pro_zmod");
        helix::PrinterDiscovery discovery;
        discovery.parse_objects(cap.at("printer_objects"));
        discovery.set_hostname("flashforge");
        discovery.set_kinematics("corexy");
        discovery.set_os_codename("Creator5 2.0.0");
        auto result = PrinterDetector::auto_detect(discovery);
        CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
                result.runner_up_confidence, result.margin(), result.tied_count);

        REQUIRE(result.type_name == "FlashForge Creator 5");
    }

    SECTION("with no codename the chamber heater still leans to the Pro") {
        hardware.os_codename.clear();
        auto result = PrinterDetector::detect(hardware);
        CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
                result.runner_up_confidence, result.margin(), result.tied_count);

        REQUIRE(result.type_name == "FlashForge Creator 5 Pro");
        REQUIRE(result.margin() >= PrinterDetector::kDetectMinMargin);
    }
}

TEST_CASE("Z-offset strategy and persistence lookups", "[printer_detector][zoffset]") {
    struct Strategy {
        const char* printer;
        const char* strategy;
    };
    for (const Strategy& row :
         {Strategy{"FlashForge Adventurer 5M (ForgeX)", "firmware_managed"},
          Strategy{"flashforge adventurer 5m pro (forgex)", "firmware_managed"},
          Strategy{"FlashForge Adventurer 5M", "probe_calibrate"},
          Strategy{"FlashForge Adventurer 5M Pro", "probe_calibrate"},
          Strategy{"Elegoo Centauri Carbon", "endstop"}, Strategy{"Some Random Printer", ""}}) {
        CAPTURE(row.printer);
        CHECK(PrinterDetector::get_z_offset_calibration_strategy(row.printer) == row.strategy);
    }

    struct Saving {
        const char* printer;
        bool persists;
        bool tool_change_resets;
        const char* save;
    };
    for (const Saving& row : {Saving{"Snapmaker U1", false, true, "probe"},
                              Saving{"FlashForge Adventurer 5X", true, false, ""},
                              Saving{"Some Random Printer", true, false, ""}}) {
        CAPTURE(row.printer);
        CHECK(PrinterDetector::z_offset_persists(row.printer) == row.persists);
        CHECK(PrinterDetector::tool_change_resets_z_offset(row.printer) == row.tool_change_resets);
        CHECK(PrinterDetector::z_offset_save(row.printer) == row.save);
    }
}

TEST_CASE("Shipped bed mesh and screws tilt sequences",
          "[printer_detector][screws_tilt][bed_mesh]") {
    PrinterDetector::reload();
    const std::string mesh =
        PrinterDetector::get_bed_mesh_calibrate_gcode("elegoo centauri carbon");
    // COSMOS's BED_MESH_CALIBRATE heats, homes, cleans, tares and probes by itself. Its M729
    // and M8213 are emergency stops, the wipe and tare wrappers do not exist, and M190/M109
    // also wait for a hot bed to cool.
    for (const char* absent :
         {"M729", "M8213", "M190", "M109", "TEMPERATURE_WAIT", "WITH_WIPE", "SAVE_TARE"}) {
        INFO("template contains " << absent);
        CHECK(mesh.find(absent) == std::string::npos);
    }
    // The profile rides on the calibration: its Z-offset step clears the active mesh.
    CHECK(mesh.find("BED_MESH_CALIBRATE{profile_arg} ") == 0);
    CHECK(mesh.find("BED_TEMP={bed_temp}") != std::string::npos);
    CHECK(PrinterDetector::get_bed_mesh_self_prepares("elegoo centauri carbon"));

    const std::string screws = PrinterDetector::get_screws_tilt_gcode("Elegoo Centauri Carbon");
    CHECK(screws.find("{screws_tilt_builtin}") != std::string::npos);
    CHECK(screws.find("LOAD_CELL_CALIBRATE TARE=TRUE") != std::string::npos);
    CHECK(PrinterDetector::get_screws_tilt_self_prepares("Elegoo Centauri Carbon"));

    for (const char* printer : {"FlashForge Adventurer 5M", "Some Random Printer", ""}) {
        CAPTURE(printer);
        CHECK(PrinterDetector::get_bed_mesh_calibrate_gcode(printer).empty());
        CHECK(PrinterDetector::get_screws_tilt_gcode(printer).empty());
        CHECK_FALSE(PrinterDetector::get_bed_mesh_self_prepares(printer));
        CHECK_FALSE(PrinterDetector::get_screws_tilt_self_prepares(printer));
    }
}

TEST_CASE("Centauri Carbon preset buttons name only commands COSMOS defines",
          "[printer_detector][cc1]") {
    // What COSMOS 26.08 lacks, or defines as an emergency stop (M729, M8213).
    constexpr std::array<const char*, 6> ABSENT = {"WIPE_NOZZLE",
                                                   "BED_MESH_CALIBRATE_WITH_WIPE",
                                                   "FULL_CALIBRATION",
                                                   "LOAD_CELL_SAVE_TARE",
                                                   "M729",
                                                   "M8213"};

    const std::string path = "assets/config/presets/cc1.json";
    INFO("reading " << path << " (tests must run from the repo root)");
    std::ifstream in(path);
    REQUIRE(in.good());
    const auto preset = nlohmann::json::parse(in);
    const auto& macros = preset.at("printer").at("default_macros");

    int buttons = 0;
    for (const auto& [slot, value] : macros.items()) {
        const std::string gcode =
            value.is_string() ? value.get<std::string>() : value.value("gcode", std::string{});
        if (gcode.empty()) {
            continue;
        }
        ++buttons;
        for (const char* absent : ABSENT) {
            INFO(slot << " sends " << gcode);
            CHECK(gcode.find(absent) == std::string::npos);
        }
    }
    // The loop must have looked at the macro buttons, not an empty object.
    REQUIRE(buttons >= 3);
}

TEST_CASE("PrinterDetector: preset and name resolve each other", "[printer_detector][preset]") {
    PrinterDetector::reload();
    struct Row {
        const char* preset;
        const char* name;
    };
    // Several entries share "k1", "k1c", "k2" and "anycubic_kobra_3": the family's base model,
    // marked preset_default, answers for each.
    for (const Row& row :
         {Row{"AD5X", "FlashForge Adventurer 5X"}, Row{"k2", "Creality K2"},
          Row{"k1", "Creality K1"}, Row{"k1c", "Creality K1C"},
          Row{"anycubic_kobra_3", "Anycubic Kobra 3"}, Row{"qidi_q2", "Qidi Q2"},
          Row{"qidi_max4", "Qidi Max 4"}, Row{"not_a_real_preset_xyz", ""}, Row{"", ""}}) {
        CAPTURE(row.preset);
        CHECK(PrinterDetector::get_name_for_preset(row.preset) == row.name);
    }
    CHECK(PrinterDetector::get_preset_for_name("FlashForge Adventurer 5X") == "ad5x");
    CHECK(PrinterDetector::get_preset_for_name("FlashForge Adventurer 5M Pro") == "ad5m_pro");
    CHECK(PrinterDetector::get_preset_for_name("Qidi Q2") == "qidi_q2");
    CHECK(PrinterDetector::get_preset_for_name("Qidi Max 4") == "qidi_max4");
    CHECK(PrinterDetector::get_preset_for_name("Not A Real Printer").empty());
    CHECK(PrinterDetector::get_preset_for_name("").empty());
}

TEST_CASE("Creality family from the saved printer type", "[printer_detector]") {
    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    struct Row {
        const char* type;
        bool k1;
        bool k2;
        bool hi;
    };
    // AmsBackendCfs routes its dialect on these, so they stay mutually exclusive.
    for (const Row& row :
         {Row{"Creality K1", true, false, false}, Row{"Creality K1C", true, false, false},
          Row{"Creality K2 Plus", false, true, false}, Row{"Creality Hi", false, false, true},
          Row{"SomeOther K1 Printer", false, false, false},
          Row{"Voron 2.4", false, false, false}}) {
        CAPTURE(row.type);
        config->set<std::string>(type_path, row.type);
        CHECK(PrinterDetector::is_creality_k1() == row.k1);
        CHECK(PrinterDetector::is_creality_k2() == row.k2);
        CHECK(PrinterDetector::is_creality_hi() == row.hi);
    }
    config->set<std::string>(type_path, "");
}

namespace {

/// Restores cwd on destruction so failed/early-exiting tests don't pollute.
struct CwdGuard {
    std::string original;
    CwdGuard() {
        char buf[4096];
        original = getcwd(buf, sizeof(buf)) != nullptr ? buf : "";
    }
    ~CwdGuard() {
        if (!original.empty()) {
            int r = chdir(original.c_str());
            (void)r;
        }
    }
};

/// A data dir holding only @p database (plus @p extension, when given), with the detector
/// loaded from it. The destructor puts the bundled database back.
struct TempDatabase {
    std::filesystem::path root;
    std::optional<helix::ScopedEnv> data_env;
    std::optional<helix::ScopedEnv> config_env;
    std::optional<CwdGuard> cwd;

    explicit TempDatabase(const std::string& database, const std::string& extension = "",
                          const char* extension_name = "ext.json") {
        namespace fs = std::filesystem;
        std::string pattern = (fs::temp_directory_path() / "helix_printer_db_XXXXXX").string();
        REQUIRE(mkdtemp(pattern.data()) != nullptr);
        root = pattern;
        data_env.emplace("HELIX_DATA_DIR", nullptr);
        config_env.emplace("HELIX_CONFIG_DIR", nullptr);
        cwd.emplace();
        fs::create_directories(root / "assets" / "config");
        fs::create_directories(root / "config_dir" / "printer_database.d");
        std::ofstream(db_path()) << database;
        if (!extension.empty()) {
            std::ofstream(root / "config_dir" / "printer_database.d" / extension_name) << extension;
        }
        setenv("HELIX_DATA_DIR", root.c_str(), 1);
        setenv("HELIX_CONFIG_DIR", (root / "config_dir").c_str(), 1);
        // Away from the project root, where a stray database could shadow this one.
        REQUIRE(chdir(root.c_str()) == 0);
        PrinterDetector::reload();
    }
    std::filesystem::path db_path() const {
        return root / "assets" / "config" / "printer_database.json";
    }
    ~TempDatabase() {
        data_env.reset();
        config_env.reset();
        cwd.reset();
        PrinterDetector::reload();
        std::filesystem::remove_all(root);
    }
};

} // namespace

TEST_CASE("PrinterDetector: loads printer_database.json from HELIX_DATA_DIR/assets/config/",
          "[printer][seed_resolution]") {
    TempDatabase db(R"({
                "version": "test-seed-1.0",
                "printers": [
                    {
                        "id": "test_printer",
                        "name": "Seed Test Printer",
                        "manufacturer": "TestCorp",
                        "kinematics": "cartesian",
                        "heuristics": [
                            {
                                "type": "hostname_match",
                                "field": "hostname",
                                "pattern": "test-seed-host",
                                "confidence": 100,
                                "reason": "Test seed host match"
                            }
                        ]
                    }
                ]
            })");
    auto status = PrinterDetector::get_load_status();

    REQUIRE(status.loaded);
    REQUIRE(status.total_printers == 1);
    REQUIRE(!status.loaded_files.empty());
    REQUIRE(status.loaded_files[0].find(db.root.string()) == 0);

    PrinterHardwareData hw;
    hw.heaters = {"extruder", "heater_bed"};
    hw.hostname = "test-seed-host";
    auto result = PrinterDetector::detect(hw);
    CAPTURE(result.type_name, result.confidence, result.runner_up_type_name,
            result.runner_up_confidence, result.margin(), result.tied_count);
    REQUIRE(result.detected());
    REQUIRE(result.type_name == "Seed Test Printer");
    REQUIRE(result.margin() >= PrinterDetector::kDetectMinMargin);
}

TEST_CASE("PrinterDetector: lookups resolve names, ids and former names in database order",
          "[printer][seed_resolution]") {
    TempDatabase db(R"({
                "printers": [
                    { "id": "shared", "name": "First", "preset": "p0",
                      "console_filter_patterns": ["zero"] },
                    { "id": "one", "name": "Shared", "preset": "p1",
                      "console_filter_patterns": ["one"], "aliases": ["Old One"] },
                    { "id": "first", "name": "Two", "preset": "p2",
                      "console_filter_patterns": ["two"] },
                    { "id": "three", "name": "Three", "preset": "p3" },
                    { "id": "four", "name": "Four", "preset": "p4" },
                    { "id": "five", "name": "Five", "preset": "p5" }
                ]
            })");
    REQUIRE(PrinterDetector::get_load_status().total_printers == 6);

    // Names match case-insensitively; an id never answers a name lookup.
    CHECK(PrinterDetector::get_preset_for_name("SHARED") == "p1");
    CHECK(PrinterDetector::get_preset_for_name("first") == "p0");
    CHECK(PrinterDetector::get_preset_for_name("old one") == "p1");
    CHECK(PrinterDetector::get_preset_for_name("five") == "p5");
    CHECK(PrinterDetector::get_preset_for_name("one").empty());

    // Where an id may answer, the earlier entry wins between id and name.
    CHECK(PrinterDetector::get_console_filter_patterns("Shared") ==
          std::vector<std::string>{"zero"});
    CHECK(PrinterDetector::get_console_filter_patterns("First") ==
          std::vector<std::string>{"zero"});
    CHECK(PrinterDetector::get_console_filter_patterns("ONE") == std::vector<std::string>{"one"});

    // More printers than lookups keep decoded, then the first again.
    for (const char* name : {"Three", "Four", "Five", "Two", "Shared", "First"}) {
        CHECK_FALSE(PrinterDetector::get_preset_for_name(name).empty());
    }
    CHECK(PrinterDetector::get_preset_for_name("Three") == "p3");

    CHECK(PrinterDetector::get_name_for_preset("p2") == "Two");
    CHECK(PrinterDetector::canonical_type_name("Old One") == "Shared");
}

TEST_CASE("PrinterDetector: list-valued database members keep their valid entries",
          "[printer][db_shape][json]") {
    TempDatabase db(R"({
                "console_filter_sets": {
                    "noise": { "patterns": ["a", 5, "b"] },
                    "dup": { "patterns": ["b", "c"] }
                },
                "printers": [
                    { "id": "p1", "name": "Alpha", "preset": "pa",
                      "aliases": ["Old Alpha", 7, "Older Alpha"],
                      "console_filters": ["noise", 3, "missing", "dup"],
                      "console_filter_patterns": ["z", 9, "a"],
                      "calibration": { "steps": { "bed_mesh": "auto", "screws": 7,
                                                  "z_offset": "manual" } },
                      "thermal_rates": { "extruder": 2.5, "bed": 1.0, "heater_bed": -1 } }
                ]
            })");
    REQUIRE(PrinterDetector::get_load_status().total_printers == 1);

    CHECK(PrinterDetector::get_preset_for_name("old alpha") == "pa");
    CHECK(PrinterDetector::get_preset_for_name("OLDER ALPHA") == "pa");
    CHECK(PrinterDetector::canonical_type_name("Older Alpha") == "Alpha");
    CHECK(PrinterDetector::get_console_filter_patterns("Alpha") ==
          std::vector<std::string>{"a", "b", "c", "z"});
    CHECK(PrinterDetector::get_calibration_step_tiers("Alpha") ==
          std::vector<std::pair<std::string, std::string>>{{"bed_mesh", "auto"},
                                                           {"z_offset", "manual"}});
    const auto rates = PrinterDetector::get_thermal_rates("Alpha");
    CHECK(rates == std::map<std::string, float>{{"extruder", 2.5f}});

    // An extension's filter set replaces the bundled one of the same name.
    std::ofstream(db.root / "config_dir" / "printer_database.d" / "ext.json") << R"({
                "console_filter_sets": { "noise": { "patterns": ["x"] },
                                         "extra": { "patterns": ["e"] } }
            })";
    PrinterDetector::reload();
    CHECK(PrinterDetector::get_console_filter_patterns("Alpha") ==
          std::vector<std::string>{"x", "b", "c", "z", "a"});
}

TEST_CASE("PrinterDetector: hide_manual_z_calibration reads the database field",
          "[printer_detector][tool_offset_cal][seed_resolution]") {
    TempDatabase db(R"({
                "version": "test-toolcal-1.0",
                "printers": [
                    {
                        "id": "covers_reference",
                        "name": "Covers Reference Tool",
                        "manufacturer": "TestCorp",
                        "hide_manual_z_calibration": true
                    },
                    {
                        "id": "stock_toolchanger",
                        "name": "Stock Toolchanger",
                        "manufacturer": "TestCorp"
                    }
                ]
            })");
    REQUIRE(PrinterDetector::get_load_status().total_printers == 2);

    REQUIRE(PrinterDetector::hide_manual_z_calibration("Covers Reference Tool"));
    REQUIRE(PrinterDetector::hide_manual_z_calibration("covers reference tool"));
    REQUIRE_FALSE(PrinterDetector::hide_manual_z_calibration("Stock Toolchanger"));
}

TEST_CASE("PrinterDetector: print_start_default_phases returns each printer's measured durations",
          "[printer][preprint]") {
    using Phase = helix::PrintStartPhase;
    auto at = [](Phase p) { return static_cast<int>(p); };
    // Heating phases stay absent everywhere: the thermal model owns them.
    struct Row {
        const char* printer;
        std::map<int, int> phases;
    };
    const Row rows[] = {
        // COSMOS PRINT_START: G28 ~23s, the default 1-minute heat soak, stored
        // mesh load under 1s, KAMP purge ~13s. No QGL, Z tilt or wipe.
        {"Elegoo Centauri Carbon",
         {{at(Phase::HOMING), 25},
          {at(Phase::SOAKING), 60},
          {at(Phase::BED_MESH), 2},
          {at(Phase::PURGING), 15}}},
        // Measured on hardware: the generic 30s homing and 20s cleaning
        // under-predict the K1C prep chain several times over.
        {"Creality K1C",
         {{at(Phase::HOMING), 60}, {at(Phase::CLEANING), 85}, {at(Phase::BED_MESH), 125}}},
        // Three homing rail rounds ~15s; nozzle wipe plus both BOX_NOZZLE_CLEAN
        // passes ~60s; the optional bed-mesh check ~6s when it passes.
        {"Creality K2 Plus",
         {{at(Phase::HOMING), 15}, {at(Phase::CLEANING), 60}, {at(Phase::BED_MESH), 10}}},
        {"Creality K2 Pro",
         {{at(Phase::HOMING), 15}, {at(Phase::CLEANING), 60}, {at(Phase::BED_MESH), 10}}},
        // No print_start_default_phases field: the generic defaults apply.
        // A Voron levels its gantry or tilts its bed, never both; the small ones do neither.
        {"Voron Trident",
         {{at(Phase::HOMING), 30},
          {at(Phase::Z_TILT), 45},
          {at(Phase::BED_MESH), 90},
          {at(Phase::CLEANING), 20},
          {at(Phase::PURGING), 15}}},
        {"Voron 2.4",
         {{at(Phase::HOMING), 30},
          {at(Phase::QGL), 60},
          {at(Phase::BED_MESH), 90},
          {at(Phase::CLEANING), 20},
          {at(Phase::PURGING), 15}}},
        {"Voron 0.2",
         {{at(Phase::HOMING), 20},
          {at(Phase::BED_MESH), 30},
          {at(Phase::CLEANING), 15},
          {at(Phase::PURGING), 10}}},
        {"Voron Switchwire",
         {{at(Phase::HOMING), 25},
          {at(Phase::BED_MESH), 60},
          {at(Phase::CLEANING), 20},
          {at(Phase::PURGING), 15}}},
        {"Creality Ender 3", {}},
        {"Not A Real Printer", {}},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.printer) {
            CHECK(PrinterDetector::get_print_start_default_phases(row.printer) == row.phases);
        }
    }
}

TEST_CASE("PrinterDetector: pre-print lookups share one entry, and rates name known heaters",
          "[printer][preprint]") {
    TempDatabase db(R"({
                "version": "test-preprint-1.0",
                "printers": [
                    {
                        "id": "preprint_printer",
                        "name": "Preprint Test Printer",
                        "manufacturer": "TestCorp",
                        "kinematics": "cartesian",
                        "print_start_profile": "preprint_profile",
                        "print_start_default_phases": { "HOMING": 12, "SOAKING": 30, "HEATING_BED": 99 },
                        "thermal_rates": { "heater_bed": 3.5, "bed": 9.0, "extruder": -1 },
                        "heuristics": [
                            {
                                "type": "hostname_match",
                                "field": "hostname",
                                "pattern": "test-preprint-host",
                                "confidence": 100,
                                "reason": "Test preprint host match"
                            }
                        ]
                    }
                ]
            })");
    REQUIRE(PrinterDetector::get_load_status().total_printers == 1);

    // Names match case-insensitively, the same way for every field.
    REQUIRE(PrinterDetector::get_print_start_profile("PREPRINT TEST PRINTER") ==
            "preprint_profile");
    // Heating has no stored duration, so its default is dropped.
    const auto phases = PrinterDetector::get_print_start_default_phases("preprint test printer");
    REQUIRE(phases.size() == 2);
    REQUIRE(phases.at(static_cast<int>(helix::PrintStartPhase::HOMING)) == 12);
    REQUIRE(phases.at(static_cast<int>(helix::PrintStartPhase::SOAKING)) == 30);

    // "bed" is no heater the rate model reads back, and -1 is no rate.
    const auto rates = PrinterDetector::get_thermal_rates("Preprint Test Printer");
    REQUIRE(rates.size() == 1);
    REQUIRE(rates.at("heater_bed") == Catch::Approx(3.5f));
}

// printer_database.json is user-editable on the device and the firmware build
// has no exceptions, so a malformed file must degrade to "no printers", never throw.
TEST_CASE("PrinterDetector: a malformed database degrades without throwing",
          "[printer][db_shape]") {
    // An extension that adds a printer and a filter set exercises every write
    // merge_user_extensions makes into the bundled document.
    const char* extension = R"({
            "console_filter_sets": { "noise": { "patterns": ["x"] } },
            "printers": [ { "id": "ext", "name": "Extension Printer", "probe_type": "eddy" } ]
        })";
    for (const char* bundled : {"[]", R"({ "printers": { "a": 1 } })"}) {
        CAPTURE(bundled);
        TempDatabase db(bundled, extension);
        CHECK_FALSE(PrinterDetector::get_load_status().loaded);
        CHECK(PrinterDetector::get_probe_type("Extension Printer").empty());
        CHECK(PrinterDetector::get_list_names() ==
              std::vector<std::string>{"Custom/Other", "Unknown"});
    }
}

TEST_CASE("PrinterDetector: an unchanged broken database is read once, not once per lookup",
          "[printer][db_shape]") {
    TempDatabase temp("[]");
    const auto db = temp.db_path();
    REQUIRE_FALSE(PrinterDetector::get_load_status().loaded);

    // A valid file under the broken one's mtime is not re-read: only the
    // first lookup paid for the read.
    const auto broken_mtime = std::filesystem::last_write_time(db);
    std::ofstream(db, std::ios::trunc)
        << R"({ "printers": [ { "id": "r", "name": "Retry Printer", "probe_type": "eddy" } ] })";
    std::filesystem::last_write_time(db, broken_mtime);
    REQUIRE(PrinterDetector::get_probe_type("Retry Printer").empty());

    // Editing the file is what earns another attempt.
    std::filesystem::last_write_time(db, broken_mtime + std::chrono::seconds(5));
    REQUIRE(PrinterDetector::get_probe_type("Retry Printer") == "eddy");
}

TEST_CASE("PrinterDetector: wrong-typed entry fields read as absent", "[printer][db_shape]") {
    TempDatabase db(R"({
                "printers": [
                    7,
                    {
                        "id": "typed", "name": "Typed Printer", "preset": 5,
                        "print_start_profile": 42, "probe_type": ["eddy"],
                        "image": {}, "toolhead_style": null, "enclosed": [true],
                        "calibration": "none", "thermal_rates": [1],
                        "print_start_default_phases": { "HOMING": "slow" },
                        "console_filters": "noise", "console_filter_patterns": [3],
                        "aliases": 9, "belt_tensioner": 3,
                        "variant_of": 4, "variant_label": ["x"]
                    },
                    { "id": "4", "name": "Base Printer" }
                ]
            })");
    const std::string name = "Typed Printer";
    REQUIRE(PrinterDetector::get_print_start_profile(name).empty());
    REQUIRE(PrinterDetector::get_probe_type(name).empty());
    REQUIRE(PrinterDetector::get_toolhead_style(name).empty());
    REQUIRE(PrinterDetector::get_toolhead_style(name).empty());
    REQUIRE(PrinterDetector::get_preset_for_name(name).empty());
    REQUIRE_FALSE(PrinterDetector::is_enclosed(name));
    REQUIRE(PrinterDetector::get_belt_tensioner(name) ==
            helix::calibration::BeltTensionerKind::UNKNOWN);
    REQUIRE(PrinterDetector::get_bed_mesh_calibrate_gcode(name).empty());
    REQUIRE_FALSE(PrinterDetector::get_bed_mesh_self_prepares(name));
    REQUIRE(PrinterDetector::get_thermal_rates(name).empty());
    REQUIRE(PrinterDetector::get_print_start_default_phases(name).empty());
    REQUIRE(PrinterDetector::get_console_filter_patterns(name).empty());
    REQUIRE(PrinterDetector::canonical_type_name("Old Name") == "Old Name");
    REQUIRE(PrinterDetector::get_name_for_preset("5").empty());
    REQUIRE(PrinterDetector::relate_types(name, "Base Printer").relation ==
            PrinterDetector::TypeRelation::DifferentModel);
}

TEST_CASE("PrinterDetector: belt_tensioner maps the database string to a kind",
          "[printer][belt_tension]") {
    using helix::calibration::BeltTensionerKind;
    auto check = [](const char* printer, BeltTensionerKind kind) {
        CAPTURE(printer);
        CHECK(PrinterDetector::get_belt_tensioner(printer) == kind);
    };
    check("Voron 2.4", BeltTensionerKind::SCREW);
    check("Voron Trident", BeltTensionerKind::SCREW);
    check("Creality K1C", BeltTensionerKind::UNKNOWN);
    check("Not A Real Printer", BeltTensionerKind::UNKNOWN);

    TempDatabase db(R"({
                "printers": [
                    { "id": "a", "name": "Screw Printer", "belt_tensioner": "screw" },
                    { "id": "b", "name": "Spring Printer", "belt_tensioner": "spring" },
                    { "id": "c", "name": "Empty Printer", "belt_tensioner": "" },
                    { "id": "d", "name": "Odd Printer", "belt_tensioner": "cam" }
                ]
            })");
    check("Screw Printer", BeltTensionerKind::SCREW);
    check("Spring Printer", BeltTensionerKind::SPRING);
    check("Empty Printer", BeltTensionerKind::UNKNOWN);
    check("Odd Printer", BeltTensionerKind::UNKNOWN);
}

namespace helix {

/// Set up the env vars + temp dir + symlink to the shipped printer DB so
/// apply_preset_with_variants finds the seed-bundle preset files via
/// helix::find_readable. Mirrors PresetConfigFixture in test_config_preset.cpp
/// but local to this file to avoid cross-file fixture coupling.
class VariantPresetFixture {
  protected:
    Config config;
    std::string temp_dir;
    std::string saved_config_dir_;
    std::string saved_data_dir_;
    bool had_config_dir_ = false;
    bool had_data_dir_ = false;

    VariantPresetFixture() {
        namespace fs = std::filesystem;
        // Per-process, like the seed fixture above. A fixed name is shared by
        // every shard that runs a test on this fixture, and remove_all() in one
        // shard races create_directories() in another: "cannot remove:
        // Directory not empty". Which shard gets which test moves whenever a
        // test is added anywhere in the suite, so the collision surfaces at
        // random.
        temp_dir = (fs::temp_directory_path() / ("helix_variant_test_" + std::to_string(getpid())))
                       .string();
        fs::create_directories(temp_dir + "/presets");
        fs::create_directories(temp_dir + "/assets/config/presets");

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        if (const char* prev = std::getenv("HELIX_DATA_DIR")) {
            saved_data_dir_ = prev;
            had_data_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);
        setenv("HELIX_DATA_DIR", temp_dir.c_str(), 1);

        std::error_code ec;
        fs::path real_db = fs::current_path() / "assets" / "config" / "printer_database.json";
        if (fs::exists(real_db)) {
            fs::path linked = fs::path(temp_dir) / "assets" / "config" / "printer_database.json";
            fs::create_symlink(real_db, linked, ec);
            if (ec) {
                fs::copy_file(real_db, linked, fs::copy_options::overwrite_existing, ec);
            }
        }

        ConfigTestAccess::path(config) = temp_dir + "/settings.json";
        ConfigTestAccess::active_printer_id(config) = "default";
        ConfigTestAccess::data(config) = {
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "127.0.0.1"}, {"wizard_completed", false}}}}}};
        get_printer_state().set_printer_type_sync("");
    }

    ~VariantPresetFixture() {
        get_printer_state().set_printer_type_sync("");
        helix::ui::UpdateQueue::instance().drain_until_empty();
        std::filesystem::remove_all(temp_dir);
        if (had_config_dir_)
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        else
            unsetenv("HELIX_CONFIG_DIR");
        if (had_data_dir_)
            setenv("HELIX_DATA_DIR", saved_data_dir_.c_str(), 1);
        else
            unsetenv("HELIX_DATA_DIR");
    }

    /// The shipped presets of these names, copied into the temp data dir.
    void install_presets(std::initializer_list<const char*> names) {
        for (const char* name : names) {
            std::filesystem::copy_file(std::filesystem::current_path() / "assets/config/presets" /
                                           (std::string(name) + ".json"),
                                       temp_dir + "/assets/config/presets/" + name + ".json");
        }
    }

    void write_seed_preset(const std::string& name, const std::string& part_fan_role) {
        std::string path = temp_dir + "/assets/config/presets/" + name + ".json";
        std::ofstream f(path);
        f << R"({"preset": ")" << name
          << R"(", "wizard_completed": false, "printer": {"fans": {"part": ")" << part_fan_role
          << R"("}, "heaters": {"bed": "heater_bed"}}})";
    }
};

} // namespace helix

// ForgeX and Z-Mod are exclusive mods that share the `fan_generic fanM106` rename, and stock
// Creator 5 firmware reports that fan too (#1754).
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "apply_preset_with_variants: the objects choose the preset's variant",
                 "[printer_detector][variant][regression]") {
    struct Row {
        const char* base;
        std::vector<std::string> variants; ///< seeded beside the base
        std::vector<std::string> objects;
        const char* suffix;
    };
    const std::vector<std::string> m106 = {"fan_generic fanM106", "extruder", "heater_bed"};
    const std::vector<std::string> changer = {"creator5_toolchanger", "AFC", "fan_generic fanM106",
                                              "extruder"};
    const Row rows[] = {
        {"ad5m_pro", {"_zmod"}, m106, "_zmod"},
        {"creator5_pro", {"_zmod"}, {"fan_generic fanM106", "extruder"}, ""},
        {"creator5_pro", {"_zmod"}, {"zmod", "fan_generic fanM106", "extruder"}, "_zmod"},
        {"ad5m_pro_forgex", {"_zmod"}, m106, ""},
        {"creator5", {"_opencreator", "_zmod"}, changer, "_opencreator"},
        {"creator5_pro", {"_opencreator", "_zmod"}, changer, "_opencreator"},
        // Only the _forgex suffix suppresses _zmod, not the substring.
        {"ad5m_forgex_special", {"_zmod"}, m106, "_zmod"},
    };
    const Row& row = rows[GENERATE(range(0, 7))];
    CAPTURE(row.base, row.suffix);
    write_seed_preset(row.base, "fan");
    for (const auto& variant : row.variants) {
        write_seed_preset(row.base + variant, "fan_generic " + variant);
    }
    helix::PrinterDiscovery hw;
    hw.set_printer_objects(row.objects);

    const std::string chosen = std::string(row.base) + row.suffix;
    REQUIRE(PrinterDetector::apply_preset_with_variants(&config, row.base, hw) == chosen);
    CHECK(config.get<std::string>(config.df() + "fans/part", "") ==
          (*row.suffix ? std::string("fan_generic ") + row.suffix : std::string("fan")));
}

TEST_CASE("classify_type_mismatch: each reason to warn or stay quiet", "[detector][mismatch]") {
    using PD = PrinterDetector;
    using MD = PD::MismatchDecision;
    const std::string ad5m = "FlashForge Adventurer 5M Pro";
    const std::string trident = "Voron Trident";
    const std::string k1max = "Creality K1 Max (with CFS)";
    struct Row {
        std::string saved;
        std::string detected;
        int confidence;
        PD::MismatchAnswer answered;
        MD decision;
        int margin = PD::kDetectMinMargin;
    };
    const Row rows[] = {
        {ad5m, trident, PD::kMismatchMinConfidence, {}, MD::Warn},
        {ad5m, trident, PD::kMismatchMinConfidence - 1, {}, MD::ConfidenceTooLow},
        {ad5m, ad5m, 95, {}, MD::MatchesSavedType},
        {ad5m, "", 0, {}, MD::NoDetection},
        {"", trident, 95, {}, MD::SavedTypeNotSpecific},
        {"Custom/Other", trident, 95, {}, MD::SavedTypeNotSpecific},
        {"Unknown", trident, 95, {}, MD::SavedTypeNotSpecific},
        {ad5m, trident, 92, {}, MD::Ambiguous, 0},
        {ad5m, trident, 85, {ad5m, trident}, MD::AlreadyDismissed},
        // Another saved type, another detected type, or an answer with no detected
        // type each make it a new question.
        {k1max, trident, 85, {ad5m, trident}, MD::Warn},
        {ad5m, k1max, 85, {ad5m, trident}, MD::Warn},
        {ad5m, trident, 85, {ad5m, ""}, MD::Warn},
    };
    for (const Row& row : rows) {
        CAPTURE(row.saved, row.detected, row.confidence, row.margin);
        CHECK(PD::classify_type_mismatch(row.saved, row.detected, row.confidence, row.answered,
                                         row.margin) == row.decision);
    }

    // A Kobra X saved as the Kobra 3 V2 it shares a platform with, before the database knew
    // it, is offered the switch (#2075).
    const std::string saved = "Anycubic Kobra 3 V2";
    const std::string kobra_x = "Anycubic Kobra X";
    const auto result = PD::detect(printer_capture("anycubic_kobra_x_kobrian"));
    CAPTURE(result.type_name, result.confidence, result.margin());
    REQUIRE(result.type_name == kobra_x);
    CHECK(PD::classify_type_mismatch(saved, result, {}) == MD::Warn);
    CHECK(PD::mismatch_subject(saved, result) == kobra_x);
    CHECK(PD::classify_type_mismatch(saved, result, {saved, "Anycubic Kobra 3"}) == MD::Warn);
    CHECK(PD::classify_type_mismatch(saved, result, {saved, kobra_x}) == MD::AlreadyDismissed);
}

TEST_CASE("canonical_type_name resolves former database names", "[detector][mismatch]") {
    using PD = PrinterDetector;

    for (const char* current : {"Voron Trident", "Voron 0.2", "", "Custom/Other",
                                "Some Rig That Is Not In The Database"}) {
        CHECK(PD::canonical_type_name(current) == current);
    }
    REQUIRE(PD::canonical_type_name("Voron 0.1") == "Voron 0.2");
    REQUIRE(PD::canonical_type_name("FlashForge AD5M Pro") == "FlashForge Adventurer 5M Pro");
    REQUIRE(PD::canonical_type_name("Zero G Nebula 255") == "Zero G Mercury One.1 Nebula");
    REQUIRE(PD::canonical_type_name("Zero G Nebula 370") == "Zero G Mercury One.1 Plus Nebula");
    REQUIRE(PD::canonical_type_name("ZeroG Mercury Hydra 255") == "Zero G Mercury One.1 Hydra");
    REQUIRE(PD::canonical_type_name("WonderMaker ZR Ultra S") == "WonderMaker ZR Ultra-S");
    for (const char* ke : {"Ender 3 V3 KE", "Ender-3 V3 KE", "creality_ender_3_v3_ke"}) {
        REQUIRE(PD::canonical_type_name(ke) == "Creality Ender-3 V3 KE");
    }
    REQUIRE(PD::get_image_for_printer("ZeroG Mercury Hydra 255") ==
            PD::get_image_for_printer("Zero G Mercury One.1 Hydra"));
    REQUIRE_FALSE(PD::get_image_for_printer("ZeroG Mercury Hydra 255").empty());
    REQUIRE(PD::get_image_for_printer("Ender 3 V3 KE") ==
            PD::get_image_for_printer("Creality Ender-3 V3 KE"));
    REQUIRE_FALSE(PD::get_image_for_printer("Ender 3 V3 KE").empty());
    REQUIRE(PD::get_toolhead_style("Ender 3 V3 KE") == "ender3");
}

// Auto-Save Confidence Gate
//
// The installer (scripts/lib/installer/printer_seed.sh) has always
// gated the install-time preset seed on HELIX_DETECT_MIN_CONFIDENCE=85 AND
// HELIX_DETECT_MIN_MARGIN=10. The runtime path had no equivalent bar: it wrote
// whatever scored above zero, and PRINTER_TYPE being non-empty then short-
// circuits detection permanently. These pin the runtime path to the same
// standard the installer already used.

TEST_CASE("meets_autosave_threshold table", "[detector][autosave]") {
    using PD = PrinterDetector;
    auto res = [](int conf, int runner_up) {
        PrinterDetectionResult r;
        r.type_name = "FlashForge Adventurer 5M Pro";
        r.confidence = conf;
        r.runner_up_confidence = runner_up;
        return r;
    };

    SECTION("unambiguous high-confidence match saves") {
        REQUIRE(PD::meets_autosave_threshold(res(100, 0)));
    }
    SECTION("boundary: 85 saves, 84 does not") {
        REQUIRE(PD::meets_autosave_threshold(res(85, 0)));
        REQUIRE_FALSE(PD::meets_autosave_threshold(res(84, 0)));
    }
    SECTION("a clear lead over the nearest rival outcome saves") {
        // The runner-up is the best candidate offering a DIFFERENT outcome, so
        // a gap here is a gap between two answers the user would tell apart.
        REQUIRE(PD::meets_autosave_threshold(res(100, 91)));
        REQUIRE(PD::meets_autosave_threshold(res(100, 100 - PD::kDetectMinMargin)));
    }
    SECTION("a rival outcome inside the margin blocks the save") {
        // Writing either name into the config makes a coin flip permanent: a
        // non-empty printer type short-circuits every later detection attempt.
        REQUIRE_FALSE(PD::meets_autosave_threshold(res(100, 100)));
        REQUIRE_FALSE(PD::meets_autosave_threshold(res(100, 101 - PD::kDetectMinMargin)));
    }
    SECTION("undetected never saves") {
        REQUIRE_FALSE(PD::meets_autosave_threshold(res(0, 0)));
    }
    SECTION("an empty type name never saves regardless of score") {
        PrinterDetectionResult r;
        r.type_name = "";
        r.confidence = 100;
        r.runner_up_confidence = 0;
        REQUIRE_FALSE(PD::meets_autosave_threshold(r));
    }
}

// The creality_k2_plus and creality_k2_pro database entries are identical apart
// from their k2plus/k2pro hostname heuristic, their height and their
// build_volume_range window. A host named plainly "creality-k2" matches neither
// hostname pattern, so size is the ONLY thing that can tell the two apart. The
// height travel rules out the siblings on every firmware. The bed windows are
// separators, which decide when no height is reported: a bed inside one entry's
// window gives that entry a real margin over the sibling, enough to auto-save;
// a bed in neither window leaves the family tie, which stays a guess nothing may
// persist. The windows read the bed size the firmware config declares
// (Creality's gcode_macro product_param): on both real machines X and Y travel
// overshoots the bed to reach the nozzle-clean position. The discovery-side parse fills the reading
// before detection runs; the safety-limits fetch, the other writer of the volume, runs after it.
TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: build volume from configfile.settings decides K2 Pro vs K2 Plus",
                 "[printer][build_volume][detector][1606]") {
    struct Row {
        const char* label;
        const char* hostname;
        const char* capture; ///< whose configfile.settings are parsed; nullptr for none
        const char* bed;     ///< declared bed written into them; nullptr keeps their own
        bool height;         ///< whether stepper_z is left in
        bool chamber_heater; ///< the base K2 has none
        bool platform;       ///< the full K2 object set, or motor_control alone
        const char* model;
        const char* runner;
        bool saved;
        std::vector<std::string> contenders; ///< empty: not checked
    };
    const std::string plus = "Creality K2 Plus";
    const std::string pro = "Creality K2 Pro";
    // The K2 Pro report records no product_param and no base K2 has been captured, so the
    // 300mm and 260mm beds are Creality's specs.
    const Row rows[] = {
        {"no settings: the family ties",
         "creality-k2",
         nullptr,
         nullptr,
         false,
         true,
         true,
         "Creality K2",
         "Creality K2",
         false,
         {plus, pro, "Creality K2"}},
        {"a declared 300mm bed",
         "creality-k2",
         "creality_k2_pro",
         "300",
         false,
         true,
         true,
         "Creality K2 Pro",
         "Creality K2 Plus",
         true,
         {}},
        {"a 260mm bed and no chamber heater",
         "creality-k2",
         "creality_k2_pro",
         "260",
         false,
         false,
         true,
         "Creality K2",
         "Creality K2 Plus",
         true,
         {}},
        // X travel is 362.5mm on a 350mm bed, so only the declared bed fits the window.
        {"the real K2 Plus configfile",
         "creality-k2",
         "creality_k2_plus",
         nullptr,
         true,
         true,
         true,
         "Creality K2 Plus",
         "",
         true,
         {plus}},
        {"no bed declared: the height names it",
         "creality-k2",
         "creality_k2_pro",
         nullptr,
         true,
         true,
         true,
         "Creality K2 Pro",
         "",
         true,
         {pro}},
        {"hostname and bed disagree",
         "creality-k2plus",
         "creality_k2_pro",
         "300",
         false,
         true,
         true,
         "Creality K2 Plus",
         "Creality K2 Pro",
         false,
         {plus, pro}},
        // Below the identification bar the bed adds nothing, so a sparse corexy rig sharing
        // the window collects no sibling's name.
        {"sparse evidence",
         "mainsailos",
         "creality_k2_pro",
         "300",
         false,
         true,
         false,
         "Creality K2",
         "Creality K2",
         false,
         {}},
    };
    for (const Row& row : rows) {
        INFO(row.label);
        std::vector<std::string> objects = {"extruder", "heater_bed", "motor_control"};
        if (row.platform) {
            objects.insert(objects.end(), {"box", "fan_feedback", "load_ai", "filament_rack",
                                           "temperature_sensor chamber_temp"});
            if (row.chamber_heater) {
                objects.push_back("heater_generic chamber_heater");
            }
        } else {
            objects.push_back("bed_mesh");
        }
        helix::PrinterDiscovery disc;
        disc.parse_objects(nlohmann::json(objects));
        disc.set_printer_objects(objects);
        disc.set_hostname(row.hostname);
        disc.parse_config_keys(nlohmann::json{{"printer", {{"kinematics", "corexy"}}}});
        if (row.capture) {
            auto settings = load_printer_capture(row.capture).at("configfile_settings");
            if (row.bed) {
                settings["gcode_macro product_param"] = {{"variable_bed_size_x", row.bed},
                                                         {"variable_bed_size_y", row.bed}};
            }
            if (!row.height) {
                settings.erase("stepper_z");
            }
            REQUIRE(disc.parse_build_volume(settings));
        }

        const auto result = PrinterDetector::auto_detect(disc);
        CAPTURE(result.type_name, result.confidence, result.runner_up_type_name, result.margin());
        CHECK(result.type_name.rfind(row.model, 0) == 0);
        CHECK(result.runner_up_type_name.rfind(row.runner, 0) == 0);
        CHECK(result.ambiguous() == !row.saved);
        CHECK(PrinterDetector::meets_autosave_threshold(result) == row.saved);
        if (!row.contenders.empty()) {
            CHECK(result.contenders == row.contenders);
        }
    }
}

// The two real K2s on record. A hostname carrying the model names the machine on its own;
// under a plain "k2" the height and the declared bed separate the siblings.
TEST_CASE_METHOD(PrinterDetectorFixture,
                 "PrinterDetector: real K2 captures resolve to their own variant",
                 "[printer][build_volume][detector][1606]") {
    struct Row {
        const char* capture;
        const char* hostname; ///< nullptr keeps the capture's own
        float bed;            ///< Creality's spec bed, for a report that declares none
        bool height;
        const char* model;
    };
    const Row rows[] = {
        {"creality_k2_plus", nullptr, 0, true, "Creality K2 Plus"},
        {"creality_k2_plus", "k2", 0, true, "Creality K2 Plus"},
        {"creality_k2_pro", nullptr, 0, true, "Creality K2 Pro"},
        {"creality_k2_pro", "k2", 300, false, "Creality K2 Pro"},
        {"creality_k2_pro", "k2", 0, true, "Creality K2 Pro"},
    };
    for (const Row& row : rows) {
        PrinterHardwareData hardware = printer_capture(row.capture);
        if (row.hostname) {
            hardware.hostname = row.hostname;
        }
        if (row.bed > 0) {
            hardware.build_volume.declared_bed_x = row.bed;
            hardware.build_volume.declared_bed_y = row.bed;
        }
        if (!row.height) {
            hardware.build_volume.z_max = 0.0f;
        }
        const auto result = PrinterDetector::detect(hardware);
        CAPTURE(row.capture, hardware.hostname, row.bed, result.type_name, result.margin());
        CHECK(result.type_name == row.model);
        CHECK(result.margin() >= PrinterDetector::kDetectMinMargin);
        CHECK(PrinterDetector::meets_autosave_threshold(result));
    }
}

// A bed size, a chamber sensor and an MCU part number describe a class of printer. None of
// them may name a model or cross the bar of the "this is not your printer" warning.
TEST_CASE_METHOD(PrinterDetectorFixture, "PrinterDetector: class evidence alone identifies nothing",
                 "[printer][build_volume][detector]") {
    struct Row {
        float bed;
        const char* kinematics;
        const char* mcu;
        std::vector<std::string> sensors;
        const char* not_model; ///< the entry whose only possible match is the volume
    };
    std::vector<Row> rows = {
        {200, "", "", {}, "Doron Velta"},
        {500, "cartesian", "", {}, "Sovol SV08 Max"},
        {250, "corexy", "", {"chamber_temp"}, ""},
        {235, "cartesian", "stm32f103", {}, ""},
    };
    for (float bed : {180.0f, 215.0f, 220.0f, 235.0f, 256.0f, 300.0f, 350.0f, 400.0f}) {
        rows.push_back({bed, "", "", {}, ""});
    }
    for (const Row& row : rows) {
        PrinterHardwareData hardware{.heaters = {"extruder", "heater_bed"},
                                     .sensors = row.sensors,
                                     .hostname = "printer",
                                     .printer_objects = {"bed_mesh"},
                                     .steppers = {"stepper_x", "stepper_y", "stepper_z"},
                                     .kinematics = row.kinematics,
                                     .mcu = row.mcu,
                                     .build_volume = BuildVolume{0, row.bed, 0, row.bed, 0}};
        const auto result = PrinterDetector::detect(hardware);
        CAPTURE(row.bed, row.mcu, result.type_name, result.confidence);
        CHECK(result.confidence < kHeuristicClassCeiling);
        CHECK(result.type_name != row.not_model);
    }
}

// A saved printer type must still reach PrinterState. The type resolves the
// pre-print option set, the z-offset calibration strategy, the purge-line
// capability and the probe-type override, and the only other startup caller of
// set_printer_type_sync() is PrinterImageWidget — so without this, removing that
// tile from the home screen changes the calibration surface.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "auto_detect_and_save applies an already-saved type to PrinterState",
                 "[printer_detector][regression]") {
    REQUIRE(get_printer_state().profile_state().printer_type().empty());

    config.set<std::string>(config.df() + helix::wizard::PRINTER_TYPE, "Voron 2.4");

    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "quad_gantry_level"});

    // Returns false: it short-circuited rather than running detection. That is
    // the branch under test, not a failure.
    const bool detected = PrinterDetector::auto_detect_and_save(hw, &config);
    CHECK_FALSE(detected);

    CHECK(get_printer_state().profile_state().printer_type() == "Voron 2.4");
}

// A Z-Mod AD5M Pro is typed as the stock 5M Pro, but was set up from
// ad5m_pro_zmod. The boot migration has to read the preset that was installed,
// or it seeds the stock machine's fan roles onto a printer that has none of
// them (prestonbrown/helixscreen#2064).
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "auto_detect_and_save migrates a saved type from its installed variant preset",
                 "[printer_detector][preset]") {
    namespace fs = std::filesystem;
    install_presets({"ad5m_pro", "ad5m_pro_zmod"});

    const std::string df = config.df();
    config.set<std::string>(df + helix::wizard::PRINTER_TYPE, "FlashForge Adventurer 5M Pro");
    config.set<bool>(df + "wizard_completed", true);
    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan_generic fanM106"});

    // The role keys the migration seeds tell the two presets apart.
    auto role = [&](const char* key) { return config.get<std::string>(df + key, ""); };

    SECTION("The installed Z-Mod preset is the one migrated") {
        config.set_preset("ad5m_pro_zmod");
        PrinterDetector::auto_detect_and_save(hw, &config);

        CHECK(role("fans/hotend") == "heater_fan heat_fan");
        CHECK_FALSE(config.exists(df + "fans/exhaust"));
    }

    SECTION("With no recorded preset the base preset is migrated") {
        PrinterDetector::auto_detect_and_save(hw, &config);

        CHECK(role("fans/exhaust") == "fan_generic external_fan");
    }

    SECTION("An installed preset from another family falls back to the base") {
        config.set_preset("ad5x");
        PrinterDetector::auto_detect_and_save(hw, &config);

        CHECK(role("fans/exhaust") == "fan_generic external_fan");
    }

    SECTION("An installed variant whose file is gone falls back to the base") {
        fs::remove(temp_dir + "/assets/config/presets/ad5m_pro_zmod.json");
        config.set_preset("ad5m_pro_zmod");
        PrinterDetector::auto_detect_and_save(hw, &config);

        CHECK(role("fans/exhaust") == "fan_generic external_fan");
    }
}

// A printer migrated with its type as the applied mark (no preset name was saved) takes
// the provisioned path for the preset its type resolves to.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "a printer marked by its type keeps a user's choice on the next connect",
                 "[printer_detector][preset][1888]") {
    install_presets({"cc1"});
    const std::string df = config.df();
    config.set<std::string>(df + helix::wizard::PRINTER_TYPE, "Elegoo Centauri Carbon");
    config.set<std::string>(df + helix::wizard::kPresetApplied,
                            std::string(helix::wizard::kPresetAppliedForType) +
                                "Elegoo Centauri Carbon");
    config.set<std::string>(df + "fans/part", "fan_generic aux_fan");

    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan", "fan_generic aux_fan"});
    PrinterDetector::auto_detect_and_save(hw, &config);

    CHECK(config.get<std::string>(df + "fans/part", "") == "fan_generic aux_fan");
    // The roles it never held are still filled in from the preset.
    CHECK(config.get<std::string>(df + "heaters/bed", "") == "heater_bed");
}

// The mark records the type it was made for. A type picked since then is another
// printer, and its preset merges whole once.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "a printer marked by its type takes a newly picked type's preset whole",
                 "[printer_detector][preset][1888]") {
    install_presets({"cc1", "ad5m_pro"});
    const std::string df = config.df();
    config.set<std::string>(df + helix::wizard::PRINTER_TYPE, "Elegoo Centauri Carbon");
    config.set<std::string>(df + helix::wizard::kPresetApplied,
                            std::string(helix::wizard::kPresetAppliedForType) +
                                "Elegoo Centauri Carbon");
    config.set<std::string>(df + "fans/hotend", "heater_fan extruder");

    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan", "heater_fan hotend_fan"});
    PrinterDetector::apply_type_choice(&config, "FlashForge Adventurer 5M Pro", hw);

    CHECK(config.get<std::string>(df + "fans/hotend", "") == "heater_fan hotend_fan");
    CHECK(config.get<std::string>(df + helix::wizard::kPresetApplied, "") == "ad5m_pro");
}

// A Z-Mod printer's preset is its base preset's _zmod variant, which a mark recorded for
// its type covers: the variant fills in, and the mark takes the variant's name.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "a printer marked by its type takes its firmware variant without a full merge",
                 "[printer_detector][preset][1888]") {
    install_presets({"ad5m_pro", "ad5m_pro_zmod"});
    const std::string df = config.df();
    const std::string type = "FlashForge Adventurer 5M Pro";
    config.set<std::string>(df + helix::wizard::PRINTER_TYPE, type);
    config.set<std::string>(df + helix::wizard::kPresetApplied,
                            std::string(helix::wizard::kPresetAppliedForType) + type);
    config.set<std::string>(df + "fans/part", "fan_generic mine");

    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan_generic fanM106", "zmod"});
    REQUIRE(PrinterDetector::apply_type_choice(&config, type, hw) == "ad5m_pro_zmod");

    CHECK(config.get<std::string>(df + "fans/part", "") == "fan_generic mine");
    CHECK(config.get<std::string>(df + helix::wizard::kPresetApplied, "") == "ad5m_pro_zmod");
}

// A Z-Mod printer already holding its variant has nothing for a second pick of its type to
// fill. That must not read as a missing variant file and merge the stock base over it.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "picking a Z-Mod printer's type again leaves the user's choices alone",
                 "[printer_detector][preset][1888]") {
    install_presets({"ad5m_pro", "ad5m_pro_zmod"});
    const std::string df = config.df();
    const std::string type = "FlashForge Adventurer 5M Pro";
    config.set<std::string>(df + helix::wizard::PRINTER_TYPE, type);
    config.set<std::string>(df + helix::wizard::kPresetApplied, "ad5m_pro_zmod");
    config.set<std::string>(df + "fans/part", "fan_generic mine");

    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan_generic fanM106", "zmod"});
    for (int pick = 0; pick < 2; ++pick) {
        CAPTURE(pick);
        PrinterDetector::apply_type_choice(&config, type, hw);
        CHECK(config.get<std::string>(df + "fans/part", "") == "fan_generic mine");
        // The stock base names an exhaust fan the Z-Mod preset does not.
        CHECK_FALSE(config.exists(df + "fans/exhaust"));
        CHECK(config.get<std::string>(df + helix::wizard::kPresetApplied, "") == "ad5m_pro_zmod");
    }
}

// A resumed first wizard picks the type it picked before. The preset is already merged,
// so nothing is filled, yet the pick still names the preset in force: that is what lets
// the wizard collapse the hardware steps the preset answers.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "picking the type whose preset is already merged still reports that preset",
                 "[printer_detector][preset][1888]") {
    install_presets({"ad5m_pro"});
    const std::string df = config.df();
    const std::string type = "FlashForge Adventurer 5M Pro";
    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan"});
    REQUIRE(PrinterDetector::apply_type_choice(&config, type, hw) == "ad5m_pro");
    config.set<std::string>(df + "fans/part", "fan_generic mine");

    CHECK(PrinterDetector::apply_type_choice(&config, type, hw) == "ad5m_pro");
    CHECK(config.get<std::string>(df + "fans/part", "") == "fan_generic mine");
}

// A printer added from the printer list (PrinterSwitchFlow::add_printer) gets an entry
// with only its host, so it never records wizard_completed. Every reconnect to it, a
// printer switch included, runs discovery's preset migration for its saved type, and a
// choice the user made on that printer has to survive it.
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "a user's choice on a printer added without the wizard survives switching back",
                 "[printer_detector][preset][1888]") {
    install_presets({"cc1"});
    config.set<bool>(config.df() + "wizard_completed", true);

    config.add_printer("printer-2", {{"moonraker_host", "192.0.2.10"}, {"moonraker_port", 80}});
    REQUIRE(config.set_active_printer("printer-2"));
    helix::PrinterDiscovery hw;
    hw.set_printer_objects({"extruder", "heater_bed", "fan", "fan_generic aux_fan"});

    // First connection: the type is known and the preset seeds the printer's roles.
    config.set<std::string>(config.df() + helix::wizard::PRINTER_TYPE, "Elegoo Centauri Carbon");
    PrinterDetector::auto_detect_and_save(hw, &config);
    REQUIRE(config.get<std::string>(config.df() + "fans/part", "") == "fan");

    // The user assigns the part fan to another output, then switches away and back.
    config.set<std::string>(config.df() + "fans/part", "fan_generic aux_fan");
    REQUIRE(config.set_active_printer("default"));
    REQUIRE(config.set_active_printer("printer-2"));
    PrinterDetector::auto_detect_and_save(hw, &config);

    CHECK(config.get<std::string>(config.df() + "fans/part", "") == "fan_generic aux_fan");
}

// A platform package seeds its preset into settings.json and the wizard skips the hardware
// steps there, so a win too weak to auto-save still names the machine, unless the tie is
// between machines that look different (#1606).
TEST_CASE_METHOD(helix::VariantPresetFixture,
                 "auto_detect_and_save on a preset install names the machine or leaves it unset",
                 "[printer_detector][preset][1606]") {
    struct Row {
        const char* label;
        const char* preset;
        const char* capture; ///< fleet capture, or nullptr
        std::vector<std::string> objects;
        const char* hostname;
        const char* kinematics;
        float bed;        ///< stepper travel on X and Y; 0 leaves it unreported
        const char* type; ///< saved type; "" leaves it unset, nullptr the probe's winner
    };
    const std::vector<std::string> k2 = {"extruder",
                                         "heater_bed",
                                         "box",
                                         "motor_control",
                                         "fan_feedback",
                                         "load_ai",
                                         "filament_rack",
                                         "heater_generic chamber_heater",
                                         "temperature_sensor chamber_temp"};
    auto k2_and = [&k2](std::initializer_list<const char*> extra) {
        auto objects = k2;
        objects.insert(objects.end(), extra.begin(), extra.end());
        return objects;
    };
    const std::vector<std::string> k1 = {"temperature_fan chamber_fan", "box"};
    const Row rows[] = {
        {"the cc1 package",
         "cc1",
         "elegoo_centauri_carbon_objects_list",
         {},
         "",
         "",
         0,
         "Elegoo Centauri Carbon"},
        {"no preset: the wizard asks",
         "",
         "elegoo_centauri_carbon_objects_list",
         {},
         "",
         "",
         0,
         ""},
        {"K2 Plus and Pro tie", "k2", nullptr, k2, "creality-k2", "corexy", 0, ""},
        {"no evidence: the K2 family default", "k2", nullptr, {}, "", "", 0, "Creality K2"},
        {"only same-machine variants tie", "k1", nullptr, k1, "k1", "", 0, nullptr},
        // The K1 and K1 Max share every setting, so the default entry answers their tie.
        {"K1 and K1 Max tie", "k1", "creality_k1_max_generic_host", {}, "", "", 0, "Creality K1"},
        {"K1 and K1 Max tie, with CFS",
         "k1",
         "creality_k1_max_generic_host",
         {"box"},
         "",
         "",
         0,
         "Creality K1 (with CFS)"},
        // A smart_effector, hx711 and lis2dw on a 220mm cartesian also fit a Sovol SV06 ACE:
        // the installed family breaks a tie against a machine outside it.
        {"tied only outside the family", "k2", nullptr,
         k2_and({"smart_effector", "hx711", "lis2dw"}), "creality-k2plus", "cartesian", 220,
         "Creality K2 Plus"},
    };
    const Row& row = rows[GENERATE(range(0, 8))];
    INFO(row.label);

    nlohmann::json objects(row.objects);
    std::string hostname = row.hostname;
    std::string kinematics = row.kinematics;
    if (row.capture) {
        const auto cap = load_printer_capture(row.capture);
        objects = cap.at(cap.contains("objects") ? "objects" : "printer_objects");
        for (const auto& extra : row.objects) {
            objects.push_back(extra);
        }
        hostname = cap.value("hostname", std::string{});
        kinematics = cap.value("kinematics", std::string{});
    }
    helix::PrinterDiscovery discovery;
    if (!objects.empty()) {
        discovery.parse_objects(objects);
        if (!row.capture) {
            discovery.set_printer_objects(row.objects);
        }
    }
    discovery.set_hostname(hostname);
    discovery.set_kinematics(kinematics);
    if (row.bed > 0) {
        const nlohmann::json axis = {{"position_min", 0.0}, {"position_max", row.bed}};
        REQUIRE(discovery.parse_build_volume({{"stepper_x", axis}, {"stepper_y", axis}}));
    }
    const auto probe = PrinterDetector::auto_detect(discovery);
    CAPTURE(probe.type_name, probe.confidence, probe.contenders);
    REQUIRE_FALSE(PrinterDetector::meets_autosave_threshold(probe));

    if (*row.preset) {
        config.set_preset(row.preset);
    }
    const std::string type = row.type ? row.type : probe.type_name.c_str();
    CHECK(PrinterDetector::auto_detect_and_save(discovery, &config) == !type.empty());
    CHECK(config.get<std::string>(config.df() + helix::wizard::PRINTER_TYPE, "") == type);
    CHECK(get_printer_state().profile_state().printer_type() == type);
}

TEST_CASE("PrinterDetector: maintenance defaults come from the database row",
          "[printer_detector][maintenance]") {
    const auto belt = static_cast<size_t>(helix::maintenance::MeterId::BeltTension);
    SECTION("a Voron row turns the belt meter on") {
        CHECK(PrinterDetector::get_maintenance_defaults("Voron 2.4")[belt].hours == 300);
        CHECK(PrinterDetector::get_maintenance_defaults("Voron Trident")[belt].hours == 300);
    }
    SECTION("a printer without the field has no overrides") {
        for (const auto& d : PrinterDetector::get_maintenance_defaults("Creality K1C"))
            CHECK_FALSE(d.hours.has_value());
    }
    SECTION("an unknown printer has no overrides") {
        for (const auto& d : PrinterDetector::get_maintenance_defaults("Not A Real Printer"))
            CHECK_FALSE(d.hours.has_value());
    }
}

TEST_CASE("PrinterDetector: a broken extension file is reported once, not once per detection",
          "[printer][extensions]") {
    TempDatabase db(R"({
                "printers": [ { "id": "a", "name": "Alpha",
                                "heuristics": [ { "type": "hostname_match", "field": "hostname",
                                                  "pattern": "alpha", "confidence": 90,
                                                  "reason": "host" } ] } ]
            })",
                    "{ not json", "broken.json");
    LogCapture log;
    PrinterDetector::reload();
    PrinterHardwareData hw;
    hw.hostname = "alpha-1";
    REQUIRE(PrinterDetector::detect(hw).type_name == "Alpha");
    REQUIRE(PrinterDetector::detect(hw).type_name == "Alpha");
    CHECK(log.count_containing("broken.json: JSON parse error") == 1);

    // An explicit reload is the user's retry, so it reports again.
    PrinterDetector::reload();
    CHECK(log.count_containing("broken.json: JSON parse error") == 2);
}

TEST_CASE("PrinterDetector: lookups from two threads at once agree with one thread",
          "[printer][database]") {
    PrinterDetector::reload();
    // More names than the decoded-entry cache holds, so the threads evict
    // each other's entries throughout.
    const std::vector<std::string> names = {
        "Voron 2.4",        "Creality K1", "FlashForge Adventurer 5M Pro",
        "Creality K2 Plus", "Qidi Q2",     "Elegoo Centauri Carbon",
        "Snapmaker U1",     "Prusa MK4"};
    std::vector<std::string> want;
    for (const auto& name : names) {
        want.push_back(PrinterDetector::get_preset_for_name(name) + "|" +
                       PrinterDetector::get_toolhead_style(name));
    }
    REQUIRE(std::count_if(want.begin(), want.end(),
                          [](const std::string& w) { return w != "|"; }) >= 6);

    std::atomic<int> mismatches{0};
    auto hammer = [&](size_t offset) {
        for (size_t i = 0; i < 2000; ++i) {
            const size_t k = (i + offset) % names.size();
            const std::string got = PrinterDetector::get_preset_for_name(names[k]) + "|" +
                                    PrinterDetector::get_toolhead_style(names[k]);
            if (got != want[k]) {
                ++mismatches;
            }
        }
    };
    std::thread a(hammer, 0);
    std::thread b(hammer, 3);
    a.join();
    b.join();
    CHECK(mismatches == 0);
}
