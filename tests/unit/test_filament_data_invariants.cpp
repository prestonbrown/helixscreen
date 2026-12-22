// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Invariants of the two-layer filament database, both in assets/filaments.json: the material
// `types` table and the brand product catalog (FilamentCatalog).

#include "../test_helpers/afc_wire.h"
#include "../test_helpers/sample_checks.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_mock.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "helix_test_fixture.h"
#include "material_settings_manager.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::printer::FilamentCatalog;
using namespace filament;

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

std::string join(const std::set<std::string>& s) {
    std::string out;
    for (const auto& x : s)
        out += x + " ";
    return out;
}

/// Absolute envelope for an FDM hotend. Nothing real prints at 50 °C or 900 °C;
/// a value outside this band is a transposed digit, not a material.
constexpr int kNozzleFloor = 150;
constexpr int kNozzleCeil = 450;

/// Widest plausible product-vs-type disagreement. A brand may legitimately run
/// hotter or cooler than the generic type (LW-PLA foams at 260-270 under type
/// "PLA"), but a 50 °C gulf is the outer edge of "legitimate variant" and past it
/// you are looking at a units error or a wrong `type` field.
constexpr int kTypeDivergenceTolerance = 50;

} // namespace

TEST_CASE("MATERIALS - every range is ordered and physically plausible",
          "[filament][database][invariant]") {
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name);
        CHECK(mat.nozzle_min >= kNozzleFloor);
        CHECK(mat.nozzle_max <= kNozzleCeil);
        const int span = mat.nozzle_max - mat.nozzle_min;
        CHECK(span >= 10);
        CHECK(span <= 80); // PLA-AERO, the widest, foams by temperature
        CHECK(mat.nozzle_recommended() >= mat.nozzle_min);
        CHECK(mat.nozzle_recommended() <= mat.nozzle_max);

        CHECK(mat.bed_temp >= 20);
        CHECK(mat.bed_temp <= 160);
        // 0 means no chamber requirement. The bed is the chamber's heat source.
        if (mat.chamber_temp_c != 0) {
            CHECK(mat.chamber_temp_c >= 30);
            CHECK(mat.chamber_temp_c <= 120);
            CHECK(mat.chamber_temp_c <= mat.bed_temp);
        }
        CHECK(mat.needs_enclosure() == (mat.chamber_temp_c > 0));

        CHECK(mat.density_g_cm3 >= 0.80f);
        CHECK(mat.density_g_cm3 <= 2.20f);

        // A dryer near extrusion temperature welds the coil, so 100 C of headroom.
        if (mat.dry_temp_c != 0) {
            CHECK(mat.dry_temp_c <= mat.nozzle_min - 100);
            CHECK(mat.dry_temp_c >= 30);
            CHECK(mat.dry_temp_c <= 120);
            CHECK(mat.dry_time_min >= 60);
            CHECK(mat.dry_time_min <= 1440);
            CHECK(mat.needs_drying());
        }
    }
}

// The `types` table is the one source of drying data. get_drying_presets_by_group() takes the
// group max (under-drying is the harm), and get_comfort_range() reports that preset.
TEST_CASE("MATERIALS - each compat group has one drying preset, safe for every member",
          "[filament][database][invariant][drying]") {
    // Non-hygroscopic groups have no preset; a new one must be added here deliberately.
    const std::set<std::string> kNoPreset = {"PE", "EVA"};

    struct Group {
        int temp = 0, time = 0, min_nozzle = 10000;
    };
    std::map<std::string, Group> groups;
    for (const auto& mat : *shipped_materials()) {
        REQUIRE(mat.compat_group != nullptr);
        Group& g = groups[mat.compat_group];
        g.min_nozzle = std::min(g.min_nozzle, mat.nozzle_min);
        if (mat.dry_temp_c > 0) {
            g.temp = std::max(g.temp, mat.dry_temp_c);
            g.time = std::max(g.time, mat.dry_time_min);
        }
    }
    // filament::DryingPreset: ams_types.h declares an unrelated one.
    std::map<std::string, filament::DryingPreset> presets;
    for (const auto& p : get_drying_presets_by_group()) {
        INFO("preset group: " << p.name);
        CHECK(groups.count(p.name) == 1);
        presets.emplace(p.name, p);
    }

    for (const auto& [name, g] : groups) {
        INFO("compat group: " << name);
        if (g.temp == 0) {
            CHECK(presets.count(name) == 0);
            CHECK(kNoPreset.count(name) == 1);
            continue;
        }
        REQUIRE(presets.count(name) == 1);
        CHECK(presets.at(name).temp_c == g.temp);
        CHECK(presets.at(name).time_min == g.time);
        CHECK(presets.at(name).temp_c <= g.min_nozzle - 100);
    }

    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name);
        const auto comfort = get_comfort_range(mat.name);
        REQUIRE(comfort.has_value());
        const auto it = presets.find(mat.compat_group);
        CHECK(comfort->dry_temp_c == (it == presets.end() ? 0 : it->second.temp_c));
        CHECK(comfort->dry_time_hours == (it == presets.end() ? 0 : it->second.time_min / 60));
    }
    for (const auto& alias : kMaterialAliases) {
        INFO("alias: " << alias.alias);
        const auto via_alias = get_comfort_range(alias.alias);
        const auto via_canonical = get_comfort_range(alias.canonical);
        REQUIRE((via_alias && via_canonical));
        CHECK(via_alias->dry_temp_c == via_canonical->dry_temp_c);
        CHECK(via_alias->dry_time_hours == via_canonical->dry_time_hours);
        CHECK(via_alias->max_humidity_good == via_canonical->max_humidity_good);
    }
}

// Catalog `type` strings arrive in whatever case their source used.
TEST_CASE("every material name and alias resolves to its row in any case",
          "[filament][database][invariant][alias]") {
    std::vector<std::pair<std::string, std::string>> names; // spelling -> row
    for (const auto& mat : *shipped_materials()) {
        names.emplace_back(mat.name, mat.name);
    }
    for (const auto& alias : kMaterialAliases) {
        names.emplace_back(alias.alias, alias.canonical);
    }
    for (const auto& [spelling, row] : names) {
        std::string up = spelling;
        std::transform(up.begin(), up.end(), up.begin(), ::toupper);
        for (const auto& variant : {spelling, up, lower(spelling)}) {
            INFO(spelling << " as " << variant);
            const auto found = find_material(variant);
            REQUIRE(found.has_value());
            CHECK(std::string_view(found->name) == row);
        }
        // Resolving twice changes nothing, so an alias chain cannot exist.
        const auto once = resolve_alias(spelling);
        CHECK(once == std::string_view(row));
        CHECK(resolve_alias(once) == once);
    }
}

TEST_CASE("are_materials_compatible is reflexive and symmetric",
          "[filament][database][invariant][compat]") {
    // Endless spool asks this question in an arbitrary argument order. An
    // asymmetric answer means a swap is allowed in one direction and refused in
    // the other, which surfaces as an intermittent, unreproducible bug.
    helix::test::SampleChecks samples;
    const std::size_t count = shipped_materials()->size();
    for (const auto& a : *shipped_materials()) {
        SAMPLE_CHECK(samples, are_materials_compatible(a.name, a.name), a.name);
        for (const auto& b : *shipped_materials()) {
            const bool ab = are_materials_compatible(a.name, b.name);
            const bool ba = are_materials_compatible(b.name, a.name);
            const bool same_group =
                std::string_view(a.compat_group) == std::string_view(b.compat_group);
            const bool support = std::string_view(a.category) == "Support" ||
                                 std::string_view(b.category) == "Support";
            const bool expected =
                support ? std::string_view(a.name) == std::string_view(b.name) : same_group;
            const std::string pair = std::string(a.name) + " vs " + b.name + " (" + a.compat_group +
                                     " / " + b.compat_group + ")";
            SAMPLE_CHECK(samples, ab == ba, pair);
            // Both names are known here: same group <=> compatible, except that a
            // support material is compatible only with itself.
            SAMPLE_CHECK(samples, ab == expected, pair);
        }
    }
    samples.done(count + count * count * 2);
}

TEST_CASE("are_materials_compatible is DELIBERATELY permissive for unknown materials",
          "[filament][database][invariant][compat]") {
    // Pinning intent, not just behaviour. An unknown material name returns a null
    // compat group, and the function then returns TRUE — it permits the swap.
    //
    // This is the chosen tradeoff: a user-typed or vendor-specific material we do
    // not recognise must not be blocked from endless spool just because we lack a
    // row for it. Flipping this to a fail-closed default would silently disable
    // endless spool for every custom filament in the field, so any such change
    // must be a conscious decision that breaks this test first.
    CHECK(are_materials_compatible("NotAMaterial", "PLA"));
    CHECK(are_materials_compatible("PLA", "NotAMaterial"));
    CHECK(are_materials_compatible("NotAMaterial", "AlsoNotAMaterial"));
    CHECK(are_materials_compatible("", "PLA"));
    CHECK(are_materials_compatible("PLA", ""));
    // And the underlying reason: unknown => null group.
    CHECK(get_compatibility_group("NotAMaterial") == nullptr);
    // Contrast — two KNOWN materials in different groups are still refused, so
    // permissiveness is scoped to ignorance and does not leak into known data.
    CHECK_FALSE(are_materials_compatible("PLA", "ABS"));
}

#if HELIX_HAS_IFS
TEST_CASE("AD5X firmware material whitelist all resolves", "[filament][database][invariant]") {
    // Derived from AmsBackendAd5xIfs::kStockWhitelist — the same array
    // get_supported_materials() seeds from, so this cannot drift from the thing it
    // guards. The stock AD5X firmware rejects anything outside the list, so these
    // are the only types that printer's picker can offer. If one stops resolving in
    // Layer A it inherits a 0 °C bed and no drying data, and the picker breaks.
    for (const auto* type : helix::AmsBackendAd5xIfs::kStockWhitelist) {
        INFO("AD5X whitelist type: " << type);
        auto mat = find_material(type);
        REQUIRE(mat.has_value());
        CHECK(mat->nozzle_min > 0);
        CHECK(mat->bed_temp > 0);
        CHECK(mat->density_g_cm3 > 0.0f);
        CHECK(std::string_view(mat->compat_group) != "");
    }
}
#endif // HELIX_HAS_IFS

// A compat group without a humidity row would drop its materials off the AMS indicator.
TEST_CASE("every material has ordered humidity limits", "[filament][database][invariant]") {
    std::set<std::string> groups, rows;
    for (const auto& gr : kGroupHumidityRanges) {
        INFO("humidity row: " << gr.group);
        CHECK(gr.max_humidity_good < gr.max_humidity_warn);
        CHECK(gr.max_humidity_warn <= 100.0f);
        CHECK(rows.insert(gr.group).second);
    }
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name);
        groups.insert(mat.compat_group);
        const auto range = get_comfort_range(mat.name);
        REQUIRE(range.has_value());
        CHECK(std::string_view(range->material) == std::string_view(mat.name));
        CHECK(range->max_humidity_good > 0.0f);
        CHECK(range->max_humidity_good < range->max_humidity_warn);
    }
    CHECK(rows == groups);
    CHECK_FALSE(get_comfort_range("NoSuchMaterial").has_value());
    CHECK_FALSE(get_comfort_range("").has_value());

    // The thresholds the AMS indicator colors against.
    const std::pair<const char*, float> shown[] = {
        {"PLA", 50.0f}, {"PETG", 40.0f}, {"ABS", 35.0f}, {"PA", 20.0f}, {"Nylon", 20.0f}};
    for (const auto& [name, good] : shown) {
        INFO(name);
        CHECK(get_comfort_range(name)->max_humidity_good == Catch::Approx(good));
    }
}

TEST_CASE_METHOD(HelixTestFixture, "catalog - shipped file loads a substantial catalog",
                 "[filament_data][invariant]") {
    // read_products() swallows parse errors and returns {} — a truncated or
    // corrupted assets/filaments.json therefore yields an EMPTY catalog with only
    // a spdlog warning. These floors turn that silent degradation into a test
    // failure. They are deliberately well below the shipped counts (344 products,
    // 42 types, 21 brands) so ordinary curation does not trip them.
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    INFO("product count: " << all.size());
    CHECK(all.size() >= 300);
    CHECK(cat.all_brands().size() >= 15);

    std::set<std::string> types;
    for (const auto* p : all)
        types.insert(p->type);
    INFO("distinct type count: " << types.size());
    CHECK(types.size() >= 35);
}

TEST_CASE_METHOD(HelixTestFixture, "catalog - malformed input yields an empty catalog, not garbage",
                 "[filament_data][invariant]") {
    // Pins the loader's failure mode so it stays a clean empty rather than a
    // partially-populated catalog. Paired with the floors above, an empty result
    // for the SHIPPED file is what fails the suite.
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "helix_filament_invariants";
    fs::create_directories(dir);

    struct Case {
        const char* label;
        const char* body;
    };
    const Case cases[] = {
        {"truncated", "{\"filaments\": [{\"id\": \"a\", \"brand\": \"B\""},
        {"not json", "this is not json at all"},
        {"empty file", ""},
        // Valid JSON, wrong schema: "filaments" is an object, not an array.
        {"filaments not an array", "{\"filaments\": {\"id\": \"a\"}}"},
        // Valid JSON, key missing entirely.
        {"no filaments key", "{\"something_else\": []}"},
        // nlohmann gotcha (L087): a JSON null must not reach .value() unguarded.
        {"null document", "null"},
    };

    for (const auto& c : cases) {
        const auto path = dir / (std::string(c.label) + ".json");
        {
            std::ofstream out(path);
            out << c.body;
        }
        INFO("case: " << c.label << " path: " << path.string());
        auto cat = FilamentCatalog::load_from_file(path.string(), false, "");
        CHECK(cat.all_products().empty());
        CHECK(cat.resolve_id("a") == nullptr);
        fs::remove(path);
    }

    // A path that does not exist behaves the same way.
    auto missing =
        FilamentCatalog::load_from_file((dir / "does_not_exist.json").string(), false, "");
    CHECK(missing.all_products().empty());

    fs::remove_all(dir);
}

TEST_CASE_METHOD(HelixTestFixture, "catalog - identity fields are present and unique",
                 "[filament_data][invariant]") {
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    REQUIRE(!all.empty());

    std::map<std::pair<std::string, std::string>, int> pair_counts;
    std::set<std::string> ids;
    std::set<std::string> cfs_codes;

    helix::test::SampleChecks samples;
    std::size_t cfs_checked = 0;
    for (const auto* p : all) {
        INFO("product: " << p->id);
        SAMPLE_REQUIRE(samples, !p->id.empty(), p->id);
        SAMPLE_REQUIRE(samples, !p->brand.empty(), p->id);
        SAMPLE_REQUIRE(samples, !p->name.empty(), p->id);
        SAMPLE_REQUIRE(samples, !p->type.empty(), p->id);
        SAMPLE_CHECK(samples, p->id.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->id.back() != ' ', p->id);
        SAMPLE_CHECK(samples, p->brand.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->brand.back() != ' ', p->id);
        SAMPLE_CHECK(samples, p->name.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->name.back() != ' ', p->id);
        SAMPLE_CHECK(samples, p->type.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->type.back() != ' ', p->id);
        SAMPLE_CHECK(samples, ids.insert(p->id).second, p->id);
        pair_counts[{p->brand, p->name}]++;
        auto cfs = p->codes.find("cfs");
        if (cfs != p->codes.end()) {
            SAMPLE_CHECK(samples, cfs_codes.insert(cfs->second).second, p->id);
            cfs_checked++;
        }
    }

    for (const auto& [key, count] : pair_counts) {
        INFO("duplicate {brand, name}: " << key.first << " / " << key.second << " x" << count);
        SAMPLE_CHECK(samples, count == 1, key.second);
    }
    samples.done(all.size() * 13 + cfs_checked + pair_counts.size());
}

// An unresolved type leaves every inherited field 0. The type-divergence envelope is wide
// enough for real variants (LW-PLA, Fiberon nylons) and catches units errors.
TEST_CASE_METHOD(HelixTestFixture, "catalog - every effective field is resolved and plausible",
                 "[filament_data][invariant]") {
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    REQUIRE(!all.empty());

    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    for (const auto* p : all) {
        const std::string label = p->id + " (type " + p->type + ")";
        const auto base = find_material(p->type);
        SAMPLE_REQUIRE(samples, base.has_value(), label);

        SAMPLE_CHECK(samples, p->nozzle_min < p->nozzle_max, label);
        SAMPLE_CHECK(samples, p->nozzle_min <= p->nozzle_recommended, label);
        SAMPLE_CHECK(samples, p->nozzle_recommended <= p->nozzle_max, label);
        SAMPLE_CHECK(samples, p->nozzle_min >= kNozzleFloor, label);
        SAMPLE_CHECK(samples, p->nozzle_max <= kNozzleCeil, label);
        SAMPLE_CHECK(samples, p->nozzle_min >= base->nozzle_min - kTypeDivergenceTolerance, label);
        SAMPLE_CHECK(samples, p->nozzle_max <= base->nozzle_max + kTypeDivergenceTolerance, label);
        SAMPLE_CHECK(samples, p->bed_temp >= 20, label);
        SAMPLE_CHECK(samples, p->bed_temp <= 160, label);
        SAMPLE_CHECK(samples, std::abs(p->bed_temp - base->bed_temp) <= kTypeDivergenceTolerance,
                     label);
        SAMPLE_CHECK(samples, p->density_g_cm3 >= 0.80f, label);
        SAMPLE_CHECK(samples, p->density_g_cm3 <= 2.20f, label);

        // Chamber, drying and group are inherited wholesale from the type.
        SAMPLE_CHECK(samples, p->chamber_temp_c == base->chamber_temp_c, label);
        SAMPLE_CHECK(samples, p->dry_temp_c == base->dry_temp_c, label);
        SAMPLE_CHECK(samples, p->dry_time_min == base->dry_time_min, label);
        SAMPLE_CHECK(samples, p->compat_group == std::string(base->compat_group), label);
        SAMPLE_CHECK(samples, (p->dry_temp_c == 0) == (p->dry_time_min == 0), label);
        expected += 18 + 2 * p->codes.size();

        // An empty code would make resolve_code() index on "".
        for (const auto& [scheme, code] : p->codes) {
            SAMPLE_CHECK_FALSE(samples, scheme.empty(), label);
            SAMPLE_CHECK_FALSE(samples, code.empty(), label);
        }
    }
    samples.done(expected);
}

TEST_CASE_METHOD(HelixTestFixture, "two-layer closure - every material type is reachable or is",
                 "[filament_data][invariant][closure]") {
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    REQUIRE(!all.empty());

    std::set<std::string> reachable;
    for (const auto* p : all) {
        auto base = find_material(p->type);
        INFO("catalog product " << p->id << " has type " << p->type);
        REQUIRE(base.has_value()); // no orphan types in Layer B
        reachable.insert(base->name);
    }

    std::set<std::string> unreachable;
    for (const auto& mat : *shipped_materials()) {
        if (reachable.count(mat.name) == 0)
            unreachable.insert(mat.name);
    }

    std::set<std::string> declared;
    for (const auto* m : kResolutionOnlyMaterials) {
        INFO("RESOLUTION_ONLY entry: " << m);
        auto mat = find_material(m);
        REQUIRE(mat.has_value());
        CHECK(std::string_view(mat->name) == std::string_view(m));
        CHECK(declared.insert(m).second); // no duplicate declarations
    }

    INFO("unreachable: " << join(unreachable));
    INFO("declared resolution-only: " << join(declared));

    for (const auto& name : unreachable) {
        INFO("material with no catalog product: " << name);
        CHECK(is_resolution_only(name));
    }
    for (const auto& name : declared) {
        INFO("resolution-only material: " << name);
        CHECK(unreachable.count(name) == 1);
    }
    CHECK(unreachable == declared);
    CHECK(declared.size() == kResolutionOnlyCount);
    CHECK(reachable.size() + declared.size() == shipped_materials()->size());
}
