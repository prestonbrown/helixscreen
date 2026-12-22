// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: data-integrity gate over shipped assets/config/*.json, not over a C++ symbol
//
// Data-integrity gate over the two shipped asset files that have to agree with
// each other: assets/config/presets/*.json and assets/config/printer_database.json.
//
// PrinterDetector reads the preset name off the matched database entry
// (printer_detector.cpp, `best_match.preset = printer["preset"]`). A preset file
// that no database entry points at is therefore unreachable by detection: it is
// only ever applied by the factory-tarball path in mk/cross.mk, so every other
// install route (manual install, network-detected printer, wizard pick) silently
// misses every setting it carries. That is how the Elegoo Centauri Carbon shipped
// with an orphaned cc1.json (#1260).

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

constexpr const char* kDbPath = "assets/config/printer_database.json";
constexpr const char* kPresetDir = "assets/config/presets";

// Runtime firmware-variant suffixes. apply_preset_with_variants() probes the
// live printer objects and appends one to the database-resolved base preset, so
// `<base>_zmod.json` is reachable without a database entry of its own — but only
// if the base itself is referenced.
constexpr const char* kVariantSuffixes[] = {"_zmod", "_opencreator"};

json load_json(const std::string& path) {
    INFO("reading " << path << " (tests must run from the repo root)");
    REQUIRE(fs::exists(path));
    std::ifstream in(path);
    REQUIRE(in.good());
    return json::parse(in);
}

// Preset names named by some printer_database.json entry.
std::set<std::string> database_preset_refs() {
    json db = load_json(kDbPath);
    REQUIRE(db.contains("printers"));
    REQUIRE(db["printers"].is_array());

    std::set<std::string> refs;
    for (const auto& printer : db["printers"]) {
        std::string preset = printer.value("preset", "");
        if (!preset.empty()) {
            refs.insert(preset);
        }
    }
    // Sanity floor: if this collapses to nothing the database was misparsed and
    // every assertion below would pass vacuously. Kept far below the real count
    // so that unlinking a single preset trips the orphan check below, not this.
    REQUIRE(refs.size() >= 5);
    return refs;
}

// Basenames (without ".json") of every shipped preset file.
std::vector<std::string> preset_file_stems() {
    INFO("scanning " << kPresetDir << " (tests must run from the repo root)");
    REQUIRE(fs::is_directory(kPresetDir));

    std::vector<std::string> stems;
    for (const auto& entry : fs::directory_iterator(kPresetDir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".json") {
            stems.push_back(entry.path().stem().string());
        }
    }
    REQUIRE(stems.size() >= 5);
    return stems;
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() > suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

TEST_CASE("shipped presets and printer_database.json name each other",
          "[printer_detector][presets][assets]") {
    const std::set<std::string> refs = database_preset_refs();

    // A referenced file must identify itself as that preset, or the baked-tarball
    // copy lands in settings.json under the wrong name.
    for (const std::string& ref : refs) {
        CAPTURE(ref);
        const json preset = load_json(std::string(kPresetDir) + "/" + ref + ".json");
        REQUIRE(preset.contains("preset"));
        CHECK(preset["preset"].get<std::string>() == ref);
    }

    for (const std::string& stem : preset_file_stems()) {
        CAPTURE(stem);
        json preset = load_json(std::string(kPresetDir) + "/" + stem + ".json");

        // A file with no top-level "preset" key is a reference config, not a
        // platform preset (presets/README.md). Nothing to link.
        if (!preset.contains("preset") || !preset["preset"].is_string()) {
            continue;
        }

        // The file's own marker is what get_name_for_preset() matches against.
        CHECK(preset["preset"].get<std::string>() == stem);

        if (refs.count(stem) > 0) {
            continue;
        }

        // The only other reachable shape is a runtime firmware variant whose
        // base preset is named.
        bool is_variant = false;
        for (const std::string suffix : kVariantSuffixes) {
            if (ends_with(stem, suffix)) {
                std::string base = stem.substr(0, stem.size() - suffix.size());
                CAPTURE(base);
                INFO("'" << stem
                         << "' is a firmware variant, so its base preset must be in the DB");
                CHECK(refs.count(base) > 0);
                is_variant = true;
                break;
            }
        }
        if (is_variant) {
            continue;
        }

        FAIL_CHECK("orphaned preset '"
                   << stem << "': no printer_database.json entry has \"preset\": \"" << stem
                   << "\", so only the mk/cross.mk factory tarball can ever apply it");
    }
}

// Entries that share one preset are one family, and a preset install that
// identifies no machine of it persists the family's "preset_default". Without
// exactly one, get_name_for_preset()'s answer floats with array order.
TEST_CASE("a preset family names exactly one default once it has two entries",
          "[printer_detector][presets][assets]") {
    json db = load_json(kDbPath);
    std::map<std::string, std::vector<std::string>> ids_by_preset;
    std::map<std::string, int> defaults_by_preset;
    for (const auto& printer : db["printers"]) {
        const std::string preset = printer.value("preset", "");
        if (printer.value("preset_default", false)) {
            INFO("'" << printer.value("name", "") << "' is a preset_default with no preset");
            CHECK_FALSE(preset.empty());
            ++defaults_by_preset[preset];
        }
        if (!preset.empty()) {
            ids_by_preset[preset].push_back(printer.value("id", ""));
        }
    }
    REQUIRE_FALSE(defaults_by_preset.empty());
    for (const auto& [preset, ids] : ids_by_preset) {
        CAPTURE(preset, ids);
        const int marked = defaults_by_preset[preset];
        CHECK(marked <= 1);
        if (ids.size() > 1) {
            CHECK(marked == 1);
        }
    }
}

// OpenCreator's runout switches are AFC's tool_start sensors (one per
// [AFC_extruder extruder<N>], opencreator-fs printer.afc-standalone.cfg), which
// AFC owns and handles itself (AmsBackendAfc::owns_filament_sensor); its
// fm_ex<N> wheel sensors are clog-only (printer.filament.cfg), its chamber
// heater fan is a Kalico heater_fan_throttled (printer.pro.cfg) and its dock
// macro DOCK_EXISTING_TOOL (printer.macro.cfg). The stock firmware's fd_ex<N>
// switches, heater_fan chamber_heat_fan and TOOLCHANGE_PARK do not exist
// there, and naming them raises missing-hardware warnings.
TEST_CASE("the OpenCreator Creator 5 presets name the hardware OpenCreator has",
          "[printer_detector][presets][assets]") {
    auto ends_with_any = [](const std::string& name) {
        return ends_with(name, "_tool_start") || ends_with(name, "_tool_end");
    };
    for (const char* stem : {"creator5_opencreator", "creator5_pro_opencreator"}) {
        CAPTURE(stem);
        const json preset = load_json(std::string(kPresetDir) + "/" + stem + ".json");
        const std::string text = preset.dump();
        CHECK(text.find("fd_ex") == std::string::npos);
        CHECK(text.find("\"heater_fan chamber_heat_fan\"") == std::string::npos);
        CHECK(text.find("TOOLCHANGE_PARK") == std::string::npos);

        // AFC raises its own runout; a runout role on its switches stacks
        // HelixScreen's handling on top and hides them from Settings.
        const json* sensors = nullptr;
        if (preset["printer"].contains("filament_sensors")) {
            sensors = &preset["printer"]["filament_sensors"]["sensors"];
        }
        if (sensors != nullptr && sensors->is_array()) {
            for (const auto& s : *sensors) {
                const std::string name = s.value("klipper_name", "");
                CAPTURE(name);
                CHECK_FALSE((ends_with_any(name) && s.value("role", "") == "runout"));
            }
        }
    }
}
