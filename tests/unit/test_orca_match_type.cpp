// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Orca resolves an unmatched filament_type to the first library preset whose name contains
// "PLA", so an unmatchable string becomes PLA temperatures; the match must be right or blank.

#include "filament_catalog.h"
#include "filament_variants.h"

#include <filesystem>
#include <map>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// Mirrors the shipped orca_library_types for deterministic tests.
const std::set<std::string> kLib = {
    "ABS",    "ABS-GF", "ASA",     "ASA-AERO", "ASA-CF", "BVOH",     "CoPE",   "EVA",
    "HIPS",   "PA",     "PA-CF",   "PA-GF",    "PA6-CF", "PC",       "PCTG",   "PE",
    "PET-CF", "PETG",   "PETG-CF", "PHA",      "PLA",    "PLA-AERO", "PLA-CF", "PP",
    "PP-CF",  "PP-GF",  "PPA-CF",  "PPA-GF",   "PVA",    "SBS",      "TPU"};

const std::map<std::string, std::string> kOverrides = {
    {"rPLA", "PLA"},    {"rPETG", "PETG"}, {"TPE", "TPU"},          {"TPU-95A", "TPU"},
    {"TPU-85A", "TPU"}, {"SILK", "PLA"},   {"Color-Change", "PLA"}, {"PLA+", "PLA"},
    {"ASA+", "ASA"},    {"ABS+", "ABS"}};

struct TableFixture {
    TableFixture() {
        filament::FilamentVariantsTestAccess::set_orca_tables(kLib, kOverrides);
    }
    ~TableFixture() {
        filament::FilamentVariantsTestAccess::set_orca_tables({}, {});
    }
};

} // namespace

TEST_CASE_METHOD(TableFixture, "orca_match_type maps a type to a library type or to nothing",
                 "[orca_match][safety]") {
    struct Row {
        const char* in;
        const char* out;
    };
    const Row rows[] = {
        {"PLA", "PLA"},
        {"PLA-CF", "PLA-CF"},
        {"ASA-CF", "ASA-CF"},
        {"TPU", "TPU"},
        {"ABS", "ABS"},
        // Unmatchable variants degrade to the base material.
        {"ASA-GF", "ASA"},
        {"PLA-GF", "PLA"},
        {"PETG-GF", "PETG"},
        {"PC-GF", "PC"},
        // Explicit overrides.
        {"rPLA", "PLA"},
        {"TPE", "TPU"},
        {"TPU-95A", "TPU"},
        {"PLA+", "PLA"},
        {"ASA+", "ASA"},
        // Firmware strings and typed text.
        {"  PLA  ", "PLA"},
        {"pla", "PLA"},
        {"Silk PLA", "PLA"},
        // PET is not PETG, and these have no library equivalent: a guess gives wrong temperatures.
        {"PET", ""},
        {"PET-GF", ""},
        {"PPS", ""},
        {"PPS-CF", ""},
        {"PPA", ""},
        {"", ""},
        {"NotAMaterial", ""},
    };
    for (const Row& row : rows) {
        INFO("'" << row.in << "'");
        CHECK(filament::orca_match_type(row.in) == row.out);
    }
}

// Every catalog type must resolve to a library type, or be on the explicit
// must-not-guess list. A new catalog type that silently resolves to "" would
// otherwise ship as a lane Orca shows empty, with nobody noticing. This case
// deliberately skips TableFixture — it exercises the real shipped tables
// loaded from assets/filaments.json, not the hand-mirrored copy above.
TEST_CASE("every catalog type resolves or is deliberately blank", "[orca_match][catalog]") {
    // Deliberately unmatchable — see the spec's safety rationale. PET is not
    // PETG; PPS/PPA have no library equivalent and a wrong guess is unsafe. PEBA is
    // not in Orca's library either, and TPU would load a different polymer's profile.
    const std::set<std::string> kMustNotGuess = {"PET", "PET-GF", "PPS", "PPS-CF", "PPA", "PEBA"};

    auto catalog = helix::printer::FilamentCatalog::load_full();
    auto products = catalog.all_products();
    REQUIRE(products.size() > 300); // sanity: the asset actually loaded

    std::set<std::string> unresolved;
    for (const auto* p : products) {
        if (p->type.empty())
            continue;
        if (filament::orca_match_type(p->type).empty() && !kMustNotGuess.count(p->type))
            unresolved.insert(p->type);
    }

    INFO("Types resolving to nothing. Either add an entry to ORCA_TYPE_OVERRIDES "
         "in scripts/import_orca_filaments.py and regenerate, or add it to "
         "MUST_NOT_GUESS above with a comment explaining why guessing is unsafe.");
    for (const auto& t : unresolved) {
        UNSCOPED_INFO("  unresolved type: " << t);
    }
    CHECK(unresolved.empty());
}

// orca_tables_available() loads lazily too, so the check runs from a cwd where that first
// load would fail: only tables that warm_orca_tables() already loaded pass it.
TEST_CASE("warm_orca_tables loads the real asset without a prior match call",
          "[orca_match][warm]") {
    // Some earlier TEST_CASE in this binary may have already loaded or
    // injected tables; force back to fresh lazy mode first.
    filament::FilamentVariantsTestAccess::set_orca_tables({}, {});

    filament::warm_orca_tables();

    const std::filesystem::path original_cwd = std::filesystem::current_path();
    std::filesystem::current_path(std::filesystem::temp_directory_path());
    bool available = false;
    try {
        available = filament::orca_tables_available();
    } catch (...) {
        std::filesystem::current_path(original_cwd);
        throw;
    }
    std::filesystem::current_path(original_cwd);

    CHECK(available);

    // Restore lazy mode so later TEST_CASEs aren't left with the (possibly
    // now-latched-empty) state from this test.
    filament::FilamentVariantsTestAccess::set_orca_tables({}, {});
}

TEST_CASE_METHOD(TableFixture, "merge_user_orca_overrides lets the user win",
                 "[orca_match][user_override]") {
    CHECK(filament::orca_match_type("Unobtainium-Plus") == "");
    CHECK(filament::orca_match_type("PLA-Silk") == "PLA");
    CHECK(filament::orca_match_type("Silk") == "PLA"); // shipped as "SILK"

    std::map<std::string, std::string> user_map = {
        {"Unobtainium-Plus", "PLA"}, // a new match
        {"PLA-Silk", ""},            // "" suppresses a match
        {"rPLA", "PETG"},            // replaces a shipped override
        {"Silk", ""},                // the same, under another letter case
    };
    for (int pass = 0; pass < 2; ++pass) { // merging twice changes nothing
        CAPTURE(pass);
        filament::merge_user_orca_overrides(user_map);
        CHECK(filament::orca_match_type("Unobtainium-Plus") == "PLA");
        CHECK(filament::orca_match_type("PLA-Silk") == "");
        CHECK(filament::orca_match_type("rPLA") == "PETG");
        for (const char* silk : {"Silk", "SILK", "silk"}) {
            CHECK(filament::orca_match_type(silk) == "");
        }
        CHECK(filament::orca_match_type("TPU-95A") == "TPU");
        CHECK(filament::orca_match_type("ASA-CF") == "ASA-CF");
    }

    user_map["rPLA"] = "ABS"; // the last write wins
    filament::merge_user_orca_overrides(user_map);
    CHECK(filament::orca_match_type("rPLA") == "ABS");
}

// The reader is a SAX walk that skips the large `filaments` array.
namespace {
using filament::FilamentVariantsTestAccess;

struct ParsedTables {
    bool ok;
    std::set<std::string> types;
    std::map<std::string, std::string> overrides;
    std::string error;
};

ParsedTables parse(const std::string& doc) {
    ParsedTables r;
    r.ok = FilamentVariantsTestAccess::parse_orca_tables(doc, r.types, r.overrides, r.error);
    return r;
}
} // namespace

TEST_CASE("orca table reader takes only string entries of the two top-level tables",
          "[orca_match][orca_tables]") {
    // Same-named keys inside `filaments`, and non-string values, must not land in a table.
    auto r = parse(R"({
        "orca_library_types": ["PLA", 42, null, ["PETG"], "ABS"],
        "filaments": [
            {"name": "Some PLA", "type": "PETG", "colors": ["#fff", "#000"]},
            {"orca_library_types": ["NOT-A-TYPE"], "orca_type_overrides": {"BOGUS": "PLA"}}
        ],
        "orca_type_overrides": {"PLA+": "PLA", "Bad": 7, "Worse": {"x": "PLA"}}
    })");
    REQUIRE(r.ok);
    CHECK(r.types == std::set<std::string>{"PLA", "ABS"});
    CHECK(r.overrides == std::map<std::string, std::string>{{"PLA+", "PLA"}});

    auto none = parse(R"({"_attribution": {"source": "OrcaSlicer"}, "filaments": []})");
    REQUIRE(none.ok);
    CHECK(none.types.empty());
    CHECK(none.overrides.empty());
}

TEST_CASE("orca table reader reports a malformed document, not a wrong root",
          "[orca_match][orca_tables]") {
    auto bad = parse(R"({"orca_library_types": ["PLA",})");
    CHECK_FALSE(bad.ok);
    CHECK_FALSE(bad.error.empty()); // a non-empty error is what makes the caller warn

    // A wrong root is skipped quietly, on to the next search path.
    auto array = parse(R"(["PLA", "ABS"])");
    CHECK_FALSE(array.ok);
    CHECK(array.error.empty());
}
