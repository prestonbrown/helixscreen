// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../test_helpers/scoped_env.h"
#include "printer_database_merge.h"
#include "printer_detector.h"
#include "printer_image_variants.h"
#include "test_helpers/sample_checks.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace db = helix::printer_db;

namespace {

nlohmann::json load_database() {
    const std::filesystem::path db =
        std::filesystem::current_path() / "assets" / "config" / "printer_database.json";
    REQUIRE(std::filesystem::exists(db));
    std::ifstream in(db);
    REQUIRE(in.good());
    return nlohmann::json::parse(in);
}

} // namespace

// The loader checks only that an extension file's new printers carry a name;
// nothing checks the bundled file, so a bad entry there ships silently. Image
// existence is scripts/check_printer_images.py's job.
TEST_CASE("every bundled printer entry is well-formed and uniquely named",
          "[printer_database][schema]") {
    const nlohmann::json db = load_database();
    REQUIRE(db.contains("printers"));
    REQUIRE(db["printers"].is_array());
    REQUIRE_FALSE(db["printers"].empty());

    auto lower = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return s;
    };

    const std::regex slug("[a-z0-9]+([_-][a-z0-9]+)*");
    std::set<std::string> ids;
    std::set<std::string> names; // lookups by name are case-insensitive
    helix::test::SampleChecks samples;
    for (const auto& printer : db["printers"]) {
        const std::string id = printer.value("id", "");
        const std::string label = "printer id: '" + id + "'";
        for (const char* field : {"id", "name", "manufacturer", "image"}) {
            const std::string field_label = label + " field: " + field;
            SAMPLE_REQUIRE(samples, printer.contains(field), field_label);
            SAMPLE_REQUIRE(samples, printer[field].is_string(), field_label);
            SAMPLE_CHECK_FALSE(samples, printer[field].get<std::string>().empty(), field_label);
        }
        SAMPLE_CHECK(samples, printer.contains("heuristics"), label);
        SAMPLE_CHECK(samples, printer.value("heuristics", nlohmann::json()).is_array(), label);

        SAMPLE_CHECK(samples, std::regex_match(id, slug), label);
        SAMPLE_CHECK(samples, ids.insert(id).second, label);
        SAMPLE_CHECK(samples, names.insert(lower(printer["name"].get<std::string>())).second,
                     label);
    }
    samples.done(db["printers"].size() * 17);
}

// `heater_power` pre-fills the MPC wattage prompt, so a wrong shape or a wattage outside what a
// printer heater cartridge can be is worse than no value. Only "high" confidence values pre-fill.
TEST_CASE("every bundled heater_power entry is well-formed and sourced",
          "[printer_database][heater_power]") {
    const nlohmann::json db = load_database();
    constexpr int kMinWatts = 20;
    constexpr int kMaxWatts = 200;
    const std::set<std::string> confidences = {"high", "medium"};

    int with_power = 0;
    for (const auto& printer : db["printers"]) {
        if (!printer.contains("heater_power"))
            continue;
        ++with_power;
        INFO("printer id: '" << printer.value("id", "") << "'");
        const auto& hp = printer["heater_power"];
        REQUIRE(hp.is_object());
        REQUIRE_FALSE(hp.empty());
        for (const auto& [heater, entry] : hp.items()) {
            INFO("heater: " << heater);
            CHECK((heater == "extruder" || heater == "heater_bed"));
            REQUIRE(entry.is_object());
            REQUIRE(entry.contains("watts"));
            REQUIRE(entry["watts"].is_number_integer());
            CHECK(entry["watts"].get<int>() >= kMinWatts);
            CHECK(entry["watts"].get<int>() <= kMaxWatts);
            REQUIRE(entry.contains("source"));
            REQUIRE(entry["source"].is_string());
            CHECK(entry["source"].get<std::string>().rfind("https://", 0) == 0);
            REQUIRE(entry.contains("confidence"));
            REQUIRE(entry["confidence"].is_string());
            CHECK(confidences.count(entry["confidence"].get<std::string>()) == 1);
        }
    }
    CHECK(with_power > 0);
}

// An image variant whose condition this build does not know never matches, so a
// misspelt key would ship a variant that silently never shows. That its image
// exists is scripts/check_printer_images.py's job.
TEST_CASE("every bundled image variant names a known condition and an image",
          "[printer_database][schema][printer_image_variants]") {
    const nlohmann::json db = load_database();
    int variants_seen = 0;
    for (const auto& printer : db["printers"]) {
        if (!printer.contains("image_variants"))
            continue;
        INFO("printer id: '" << printer.value("id", "") << "'");
        const auto& variants = printer["image_variants"];
        REQUIRE(variants.is_array());
        for (const auto& variant : variants) {
            ++variants_seen;
            INFO("variant: " << variant.dump());
            REQUIRE(variant.is_object());
            REQUIRE(variant.contains("image"));
            REQUIRE(variant["image"].is_string());
            CHECK_FALSE(variant["image"].get<std::string>().empty());
            REQUIRE(variant.contains("when"));
            REQUIRE(variant["when"].is_object());
            CHECK_FALSE(variant["when"].empty());
            for (auto it = variant["when"].begin(); it != variant["when"].end(); ++it) {
                INFO("condition: " << it.key());
                CHECK(helix::printer_images::is_known_variant_condition(it.key()));
                CHECK(
                    helix::printer_images::is_valid_variant_condition_value(it.key(), it.value()));
            }
        }
    }
    // The bundled K2 entry carries one, so a walk that finds none is reading the wrong file.
    CHECK(variants_seen > 0);
}

// A variant link that does not resolve, or a variant with no label, falls back
// to the two-printers wording that names one machine twice.
TEST_CASE("every bundled printer variant names an existing base entry and a label",
          "[printer_database][schema][type-mismatch]") {
    const nlohmann::json db = load_database();
    std::map<std::string, const nlohmann::json*> by_id;
    for (const auto& printer : db["printers"]) {
        by_id[printer.value("id", "")] = &printer;
    }
    int variants_seen = 0;
    for (const auto& printer : db["printers"]) {
        INFO("printer id: '" << printer.value("id", "") << "'");
        if (!printer.contains("variant_of")) {
            CHECK_FALSE(printer.contains("variant_label"));
            continue;
        }
        ++variants_seen;
        REQUIRE(printer["variant_of"].is_string());
        REQUIRE(printer.contains("variant_label"));
        REQUIRE(printer["variant_label"].is_string());
        CHECK_FALSE(printer["variant_label"].get<std::string>().empty());

        const std::string base_id = printer["variant_of"].get<std::string>();
        INFO("variant_of: '" << base_id << "'");
        const auto base = by_id.find(base_id);
        REQUIRE(base != by_id.end());
        CHECK(base_id != printer.value("id", ""));
        // One level only: a variant's base is the plain machine.
        CHECK_FALSE(base->second->contains("variant_of"));
    }
    CHECK(variants_seen > 0);
}

TEST_CASE("An extension under one of a bundled entry's id_aliases is superseded",
          "[printer][db_shape][id_aliases]") {
    // A firmware that ships its own printer_database.d entry for a machine the
    // bundled database already knows, under its own spelling of the id (Reforge's
    // flashforge_creator5_pro beside our flashforge_creator_5_pro), would load as
    // a second entry of the same name and compete with ours on detection.
    json printers = json::parse(R"([
        { "id": "acme_x_1", "name": "Acme X1", "id_aliases": ["acme_x1", "acme_x_2"],
          "probe_type": "eddy" },
        { "id": "acme_x_2", "name": "Acme X2", "probe_type": "bltouch" }
    ])");
    const json extension = json::parse(R"([
        { "id": "acme_x1", "name": "Acme X1", "probe_type": "klicky" },
        { "id": "acme_x_2", "name": "Acme X2", "probe_type": "tap" },
        { "id": "acme_x_3", "name": "Acme X3" }
    ])");
    db::BundledIds ids = db::index_bundled(printers);
    // A bundled id is never an alias: acme_x_2 stays its own entry's.
    CHECK(ids.superseding == std::map<std::string, std::string>{{"acme_x1", "acme_x_1"}});

    db::MergeCounts counts;
    std::vector<std::string> errors;
    db::merge_extension_printers(printers, extension, ids, "vendor.json", counts, errors);

    CHECK(errors.empty());
    CHECK(counts.overrides == 1);
    CHECK(counts.additions == 1);
    REQUIRE(printers.size() == 3);
    CHECK(printers[0]["probe_type"] == "eddy");
    CHECK(printers[1]["probe_type"] == "tap");
    CHECK(printers[2]["id"] == "acme_x_3");
}

TEST_CASE("PrinterDetector: the bundled Creator 5 entries supersede Reforge's own ids",
          "[printer][db_shape][id_aliases][creator5]") {
    // Reforge (Klipper4FlashForge/firmware eda86c1) installs
    // printer_database.d/flashforge_creator5.json with these two ids.
    namespace fs = std::filesystem;
    auto temp_root = fs::temp_directory_path() /
                     ("test_printer_detector_reforge_ids_" + std::to_string(getpid()));
    struct RestoreDatabase {
        fs::path root;
        ~RestoreDatabase() {
            PrinterDetector::reload();
            fs::remove_all(root);
        }
    } restore{temp_root};
    {
        helix::ScopedEnv config_g("HELIX_CONFIG_DIR", nullptr);
        fs::remove_all(temp_root);
        fs::create_directories(temp_root / "printer_database.d");
        std::ofstream(temp_root / "printer_database.d" / "flashforge_creator5.json") << R"({
                "printers": [
                    { "id": "flashforge_creator5_pro", "name": "FlashForge Creator 5 Pro",
                      "image": "generic-corexy.png", "heuristics": [] },
                    { "id": "flashforge_creator5", "name": "FlashForge Creator 5",
                      "image": "generic-corexy.png", "heuristics": [] }
                ]
            })";
        setenv("HELIX_CONFIG_DIR", temp_root.c_str(), 1);
        PrinterDetector::reload();

        REQUIRE(PrinterDetector::get_load_status().loaded);
        CHECK(PrinterDetector::get_load_status().user_additions == 0);
        const auto& names = PrinterDetector::get_list_names();
        CHECK(std::count(names.begin(), names.end(), "FlashForge Creator 5 Pro") == 1);
        CHECK(std::count(names.begin(), names.end(), "FlashForge Creator 5") == 1);
        CHECK(PrinterDetector::get_image_for_printer("FlashForge Creator 5 Pro") ==
              "flashforge-creator-5-pro.png");
    }
}
