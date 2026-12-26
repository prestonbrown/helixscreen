// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/printer_capture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "config.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "tuning_test_print.h"
#include "wizard_config_paths.h"

#include <algorithm>
#include <array>
#include <atomic>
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

// A hostname alone is weak evidence, so a short pattern ("sr", "u1", "sw", "q2") counts only as a
// whole word of it, and no pattern cuts a number in two. Factory names keep naming their model.
TEST_CASE_METHOD(PrinterDetectorFixture, "PrinterDetector: a hostname names a model by whole words",
                 "[printer][detector][hostname]") {
    struct Row {
        const char* hostname;
        const char* model; ///< "" when the hostname names nothing
    };
    const Row rows[] = {
        {"printsrv", ""},
        {"answer", ""},
        {"pi3", ""},
        {"myq2", ""},
        {"snapmaker-u1", "Snapmaker U1"},
        {"FlsunSR", "FLSUN Super Racer"},
        {"flsunsr", "FLSUN Super Racer"},
        {"QIDI@Q2", "Qidi Q2"},
        // A longer model name joined to a shorter one still wins ("k1" is also in it).
        {"k1cprinter", "Creality K1C"},
        {"crealityk1c", "Creality K1C"},
        {"voronv0", "Voron 0.2"},
    };
    for (const auto& row : rows) {
        PrinterHardwareData hardware;
        hardware.hostname = row.hostname;
        const auto result = PrinterDetector::detect(hardware);
        CAPTURE(row.hostname, result.type_name, result.confidence);
        CHECK(result.type_name == row.model);
    }

    // The K2's factory name contains "plus-5", which is not the Qidi Plus 5.
    PrinterHardwareData k2;
    k2.hostname = "K2Plus-50C1";
    const auto factory = PrinterDetector::detect(k2);
    CHECK(factory.type_name.find("K2 Plus") != std::string::npos);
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

namespace {
/// What the running app would detect from a capture: a capture that is only an
/// object list is read by discovery's parse, and no capture supplies stepper
/// sections, which Klipper's objects/list does not carry.
PrinterHardwareData fleet_hardware(const std::string& slug) {
    auto cap = helix::test::load_printer_capture(slug);
    if (cap.contains("objects")) {
        cap["printer_objects"] = cap.at("objects");
        cap.erase("objects");
    }
    PrinterHardwareData hardware = helix::test::hardware_from_json(cap, slug);
    if (!cap.contains("heaters")) {
        helix::PrinterDiscovery discovery;
        discovery.parse_objects(cap.at("printer_objects"));
        hardware.heaters = discovery.heaters();
        hardware.sensors = discovery.sensors();
        hardware.fans = discovery.fans();
        hardware.leds = discovery.leds();
        hardware.objects_reported = discovery.objects_reported();
    }
    hardware.steppers.clear();
    return hardware;
}
} // namespace

// Every machine capture names its own machine, with its hostname and without it. A capture
// whose evidence cannot separate look-alikes is listed with the tie it gives. The list only
// shrinks: a capture that starts naming its machine has to come off it.
TEST_CASE("PrinterDetector: every machine capture names its own machine",
          "[printer][detector][fleet][2351][slow]") {
    const std::map<std::string, std::string> machines = {
        {"anycubic_kobra_x_kobrian", "Anycubic Kobra X"},
        {"creality_ender3_pro_nebula_pad", "Creality Ender 3"},
        {"creality_ender3_v3_generic_host", "Creality Ender-3 V3"},
        {"creality_k1_max_generic_host", "Creality K1 Max"},
        {"creality_k1c_generic_host", "Creality K1C"},
        {"creality_k2_plus", "Creality K2 Plus"},
        {"creality_k2_plus_jacobean", "Creality K2 Plus (Jacobean firmware)"},
        {"creality_k2_plus_jacobean_cartographer", "Creality K2 Plus (Jacobean firmware)"},
        {"creality_k2_plus_k2improvements_generic_host", "Creality K2 Plus (k2-improvements)"},
        {"creality_k2_plus_stock_generic_host", "Creality K2 Plus"},
        {"creality_k2_pro", "Creality K2 Pro"},
        {"elegoo_centauri_carbon", "Elegoo Centauri Carbon"},
        {"elegoo_centauri_carbon_objects_list", "Elegoo Centauri Carbon"},
        {"flashforge_ad5m_pro", "FlashForge Adventurer 5M Pro"},
        {"flashforge_ad5m_pro_extended", "FlashForge Adventurer 5M Pro"},
        {"flashforge_ad5x_afclite", "FlashForge Adventurer 5X"},
        {"flashforge_creator5_pro_zmod", "FlashForge Creator 5 Pro"},
        {"flsun_s1_generic_host", "FLSUN S1 / S1 Pro"},
        {"flsun_t1_pro", "FLSUN T1 Pro"},
        {"qidi_max4", "Qidi Max 4"},
        {"qidi_plus5", "Qidi Plus 5"},
        {"qidi_plus_4_stock", "Qidi Plus 4"},
        {"qidi_q2", "Qidi Q2"},
        {"qidi_q2_fleet", "Qidi Q2"},
        {"qidi_q2_load_cell", "Qidi Q2"},
        {"qidi_q2_stock", "Qidi Q2"},
        {"snapmaker_u1", "Snapmaker U1"},
        {"sovol_sv08_generic_host", "Sovol SV08"},
        {"voron_2_4_qs846gmm", "Voron 2.4"},
        {"voron_trident_tzt85mq3", "Voron Trident"},
    };
    /// capture, whether its hostname is withheld -> the machines left tied, sorted
    const std::map<std::pair<std::string, bool>, std::vector<std::string>> known_ties = {
        {{"creality_ender3_pro_nebula_pad", false}, {"Creality Ender 3", "Creality Ender-3 V3 KE"}},
        // The one tie that leaves its own machine out: a pad names no printer.
        {{"creality_ender3_pro_nebula_pad", true}, {"Creality Hi", "RatRig V-Minion"}},
        {{"creality_ender3_v3_generic_host", false},
         {"Creality Ender-3 V3", "PrusaWire", "Voron Switchwire"}},
        {{"creality_ender3_v3_generic_host", true},
         {"Creality Ender-3 V3", "PrusaWire", "Voron Switchwire"}},
        {{"creality_k1c_generic_host", false}, {"Creality K1", "Creality K1C"}},
        {{"creality_k1c_generic_host", true}, {"Creality K1", "Creality K1C"}},
        {{"voron_trident_tzt85mq3", false}, {"Voron 2.4", "Voron Trident"}},
        {{"voron_trident_tzt85mq3", true}, {"Voron 2.4", "Voron Trident"}},
    };

    // The corpus of rows is not a capture; every other file in the folder is.
    const auto folder =
        std::filesystem::path(helix::test::printers_fixture_path("detection_cases")).parent_path();
    std::set<std::string> on_disk;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        if (entry.path().extension() == ".json" && entry.path().stem() != "detection_cases") {
            on_disk.insert(entry.path().stem().string());
        }
    }
    std::set<std::string> listed;
    for (const auto& [slug, model] : machines) {
        listed.insert(slug);
    }
    REQUIRE(on_disk == listed);

    std::size_t ties_seen = 0;
    for (const auto& [slug, model] : machines) {
        for (const bool blank : {false, true}) {
            PrinterHardwareData hardware = fleet_hardware(slug);
            if (blank) {
                if (hardware.hostname.empty()) {
                    continue;
                }
                hardware.hostname.clear();
            }
            const auto result = PrinterDetector::detect(hardware);
            auto contenders = result.contenders;
            std::sort(contenders.begin(), contenders.end());
            INFO(slug << (blank ? " without hostname" : "") << ": " << result.type_name << " "
                      << result.confidence << " over " << result.runner_up_type_name << " "
                      << result.runner_up_confidence << ", tied: " << nlohmann::json(contenders));
            const auto tie = known_ties.find({slug, blank});
            if (tie == known_ties.end()) {
                CHECK(result.type_name == model);
                CHECK(result.margin() >= PrinterDetector::kDetectMinMargin);
            } else {
                ++ties_seen;
                CHECK(result.ambiguous());
                CHECK(contenders == tie->second);
            }
        }
    }
    CHECK(ties_seen == known_ties.size());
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

    // A printer saved with no model is offered the detected one, once: an answer for the
    // pair is remembered, and an empty type stays the wizard's.
    for (const char* unspecific : {"Custom/Other", "Unknown"}) {
        CHECK(PrinterDetector::classify_type_mismatch(unspecific, identified, {}) ==
              PrinterDetector::MismatchDecision::Warn);
        CHECK(PrinterDetector::classify_type_mismatch(unspecific, identified,
                                                      {unspecific, identified.type_name}) ==
              PrinterDetector::MismatchDecision::AlreadyDismissed);
    }
    CHECK(PrinterDetector::classify_type_mismatch("", identified, {}) ==
          PrinterDetector::MismatchDecision::SavedTypeNotSpecific);

    // A pass that identified nothing is not a contradiction of anything.
    PrinterDetectionResult undetected;
    CHECK(PrinterDetector::classify_type_mismatch("Qidi Max 4", undetected, {}) ==
          PrinterDetector::MismatchDecision::NoDetection);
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

    const std::string path =
        GENERATE("assets/config/presets/cc1.json", "assets/config/presets/cc2.json");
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
    for (const Row& row : {Row{"AD5X", "FlashForge Adventurer 5X"}, Row{"k2", "Creality K2"},
                           Row{"k1", "Creality K1"}, Row{"k1c", "Creality K1C"},
                           Row{"anycubic_kobra_3", "Anycubic Kobra 3"}, Row{"qidi_q2", "Qidi Q2"},
                           Row{"qidi_max4", "Qidi Max 4"}, Row{"cc2", "Elegoo Centauri Carbon 2"},
                           Row{"not_a_real_preset_xyz", ""}, Row{"", ""}}) {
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
                        "test_print": { "start": "GO T={tool}", "confirm": false },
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
                    },
                    {
                        "id": "misspelled_printer",
                        "name": "Misspelled Printer",
                        "manufacturer": "TestCorp",
                        "test_print": { "start": "GO T={tol}", "end": "BYE", "confirm": false },
                        "heuristics": []
                    }
                ]
            })");
    REQUIRE(PrinterDetector::get_load_status().total_printers == 2);

    // Names match case-insensitively, the same way for every field.
    REQUIRE(PrinterDetector::get_print_start_profile("PREPRINT TEST PRINTER") ==
            "preprint_profile");
    const auto test_print = PrinterDetector::get_test_print("preprint test printer");
    CHECK(test_print.commands.start == "GO T={tool}");
    CHECK(test_print.confirm == false);
    // A placeholder nothing fills refuses the whole entry.
    const auto misspelled = PrinterDetector::get_test_print("misspelled printer");
    CHECK(misspelled.commands.end.empty());
    CHECK_FALSE(misspelled.confirm.has_value());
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
