// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Sanity / invariant tests for the two-layer filament material database.
//
//   Layer A — material TYPE table: `types` in assets/filaments.json
//   Layer B — brand PRODUCT catalog: assets/filaments.json via FilamentCatalog
//
// These tests exist because the *previous* guard here was a disjunction —
// `find_material(type) || (nozzle_min > 0 && nozzle_max > 0)` — whose right side
// was always satisfied by the Orca importer's explicit nozzle temps, so the left
// side was never actually exercised. Meanwhile the fields that really fell
// through to zero (bed_temp, density, dry_temp/dry_time, compat_group) had no
// guard at all, and `generic-pet` shipped with a 0 °C bed.
//
// Every test here must FAIL if the invariant it names is violated.
//
// An earlier revision pinned three then-live violations behind narrow allowlists
// (duplicate Generic/PETG-CF, generic-eva's 200-200 nozzle range, and the PETG/PA
// groups' divergent drying values). All three have since been fixed at their
// source in the importer and the material table, so the allowlists are GONE and
// those predicates are now unconditional. Prefer fixing the data over adding an
// allowlist back; an allowlist that outlives its fix is just a slower drift.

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

// Layer A — physical plausibility
//
// These catch data-entry typos: a transposed digit, a dropped decimal point, a
// value pasted into the wrong column. Every one of them would ship silently.

TEST_CASE("MATERIALS - nozzle range is ordered and physically plausible",
          "[filament][database][invariant]") {
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name << " nozzle " << mat.nozzle_min << "-" << mat.nozzle_max);
        // Strict: a zero-width range means the "range" carries no information and
        // nozzle_recommended() degenerates to a single point.
        CHECK(mat.nozzle_min < mat.nozzle_max);
        CHECK(mat.nozzle_min >= kNozzleFloor);
        CHECK(mat.nozzle_max <= kNozzleCeil);
        // A range wider than 80 °C is not a recommendation, it is a guess. The
        // widest legitimate entry today is PLA-AERO at 60 (foaming grades use
        // temperature as the foaming knob).
        const int span = mat.nozzle_max - mat.nozzle_min;
        CHECK(span >= 10);
        CHECK(span <= 80);
        // nozzle_recommended() is the midpoint; it must land inside the range.
        CHECK(mat.nozzle_recommended() >= mat.nozzle_min);
        CHECK(mat.nozzle_recommended() <= mat.nozzle_max);
    }
}

TEST_CASE("MATERIALS - bed and chamber temps are physically plausible",
          "[filament][database][invariant]") {
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name << " bed " << mat.bed_temp << " chamber "
                          << mat.chamber_temp_c);
        // A 0 °C bed is the exact bug that shipped in generic-pet. No FDM
        // material prints on an unheated-and-below-ambient bed.
        CHECK(mat.bed_temp >= 20);
        CHECK(mat.bed_temp <= 160);
        // chamber_temp_c == 0 means "open frame, no chamber requirement".
        if (mat.chamber_temp_c != 0) {
            CHECK(mat.chamber_temp_c >= 30);
            CHECK(mat.chamber_temp_c <= 120);
            // A chamber hotter than the bed is thermodynamically backwards: the
            // bed is the chamber's heat source on every printer we support.
            CHECK(mat.chamber_temp_c <= mat.bed_temp);
        }
        // needs_enclosure() must agree with the raw field it reads.
        CHECK(mat.needs_enclosure() == (mat.chamber_temp_c > 0));
    }
}

TEST_CASE("MATERIALS - density is in the thermoplastic band", "[filament][database][invariant]") {
    // Unfilled thermoplastics run ~0.90 (PP) to ~1.45 (PPS-CF). Heavily filled
    // decorative grades can reach ~2.0. A 0.0 is the inheritance bug; a 12.0 is a
    // misplaced decimal. Either poisons weight_to_length_m() and every remaining
    // -filament estimate derived from it.
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name << " density " << mat.density_g_cm3);
        CHECK(mat.density_g_cm3 >= 0.80f);
        CHECK(mat.density_g_cm3 <= 2.20f);
    }
}

TEST_CASE("MATERIALS - drying temp is safely below the material's softening point",
          "[filament][database][invariant]") {
    // A dryer set at or near the extrusion temperature deforms the spool and
    // welds the coil. Every hygroscopic row today clears nozzle_min by at least
    // 135 °C (tightest: CoPE 55 vs 190, PVA 45 vs 180), so a 100 °C margin is a
    // real constraint with headroom, not a rubber stamp.
    for (const auto& mat : *shipped_materials()) {
        if (mat.dry_temp_c == 0)
            continue;
        INFO("material: " << mat.name << " dry " << mat.dry_temp_c << " nozzle_min "
                          << mat.nozzle_min);
        CHECK(mat.dry_temp_c <= mat.nozzle_min - 100);
        // Absolute band: consumer filament dryers top out around 90 °C; the
        // 100 °C HIGH_TEMP rows assume an industrial oven.
        CHECK(mat.dry_temp_c >= 30);
        CHECK(mat.dry_temp_c <= 120);
        // Magnitude, not just presence: under an hour dries nothing, and over
        // 24 h is a typo (720 min / 12 h is the current maximum, for HIGH_TEMP).
        CHECK(mat.dry_time_min >= 60);
        CHECK(mat.dry_time_min <= 1440);
        CHECK(mat.needs_drying());
    }
}

// Layer A — structural / relational

TEST_CASE("MATERIALS - every compat group is served by a drying preset or is wholly dry",
          "[filament][database][invariant][drying]") {
    // get_drying_presets_by_group() SKIPS materials with dry_temp_c == 0. A group
    // whose members are all non-hygroscopic therefore has no preset at all — that
    // is correct, not a bug, but it must stay a deliberate short list. A group
    // silently dropping out of the dryer UI because someone zeroed its last
    // dry_temp_c is exactly the failure this pins.
    static const std::set<std::string> kIntentionallyNoPreset = {
        "PE",  // polyethylene: negligible moisture uptake
        "EVA", // low Vicat point, drying would deform it
    };

    std::map<std::string, bool> group_has_hygroscopic;
    for (const auto& mat : *shipped_materials()) {
        REQUIRE(mat.compat_group != nullptr);
        auto& flag = group_has_hygroscopic[mat.compat_group];
        flag = flag || (mat.dry_temp_c > 0);
    }

    std::set<std::string> preset_names;
    for (const auto& p : get_drying_presets_by_group())
        preset_names.insert(p.name);

    for (const auto& [group, hygroscopic] : group_has_hygroscopic) {
        INFO("compat group: " << group);
        if (hygroscopic) {
            CHECK(preset_names.count(group) == 1);
        } else {
            // Not servable — assert it is one of the known-dry groups so a new
            // all-dry group cannot appear unnoticed.
            CHECK(kIntentionallyNoPreset.count(group) == 1);
        }
    }

    // ...and no preset may reference a group that has no members at all.
    for (const auto& name : preset_names) {
        INFO("preset group: " << name);
        CHECK(group_has_hygroscopic.count(name) == 1);
    }
}

TEST_CASE("MATERIALS - a group's drying preset never under-dries any of its members",
          "[filament][database][invariant][drying]") {
    // get_drying_presets_by_group() emits ONE preset per compat group, taking the
    // group MAX. The FIRST hygroscopic row's values would silently under-dry 8
    // materials (PET/PET-CF/PET-GF want 65 °C, not PETG's 55; PA66/PA6-CF/
    // PPA/PPA-CF/PPA-GF want 80 °C, not PA's 70).
    //
    // Under-drying is the harm; over-drying inside a compat group is not, because
    // group members are chemically interchangeable by construction. So this
    // asserts the preset is >= every member (never under-dries) AND is exactly the
    // max (never over-dries beyond what some member actually asked for — which
    // would mean someone hardcoded a value instead of deriving it).
    std::map<std::string, std::pair<int, int>> group_max; // group -> {temp, time}
    for (const auto& mat : *shipped_materials()) {
        if (mat.dry_temp_c == 0)
            continue;
        auto& mx = group_max[mat.compat_group];
        mx.first = std::max(mx.first, mat.dry_temp_c);
        mx.second = std::max(mx.second, mat.dry_time_min);
    }

    // Qualify: ams_types.h declares an unrelated ::DryingPreset (the AMS dryer UI
    // struct), which this file now sees via the ams_backend_* includes.
    std::map<std::string, filament::DryingPreset> presets;
    for (const auto& p : get_drying_presets_by_group())
        presets.emplace(p.name, p);

    for (const auto& mat : *shipped_materials()) {
        if (mat.dry_temp_c == 0)
            continue;
        INFO("material: " << mat.name << " (group " << mat.compat_group << ")");
        auto it = presets.find(mat.compat_group);
        REQUIRE(it != presets.end());
        // Never under-dry a member.
        CHECK(it->second.temp_c >= mat.dry_temp_c);
        CHECK(it->second.time_min >= mat.dry_time_min);
    }

    for (const auto& [group, mx] : group_max) {
        INFO("compat group: " << group);
        auto it = presets.find(group);
        REQUIRE(it != presets.end());
        // ...and never invent a value no member asked for.
        CHECK(it->second.temp_c == mx.first);
        CHECK(it->second.time_min == mx.second);
    }
}

TEST_CASE("MATERIALS - a group's drying preset is safe for the LOWEST-melting member",
          "[filament][database][invariant][drying]") {
    // The counterweight to taking the group max. Raising a group's preset to cover
    // its most demanding member is only safe if the result still clears the
    // softening point of the group's most delicate member — otherwise the dryer
    // deforms the spool and welds the coil.
    //
    // The per-material version of this check (dry_temp_c <= nozzle_min - 100) is
    // above; this is the group-wide version, and it is what makes the max-taking
    // in get_drying_presets_by_group() defensible rather than merely convenient.
    //
    // Tightest margins today are CoPE (preset 55 °C vs group-lowest nozzle_min
    // 190 -> 35 °C of slack) and PLA (45 °C vs PVA's 180 -> 35 °C). Raising any
    // member's dry_temp_c enough to eat that slack fails here, naming the group.
    std::map<std::string, int> group_min_nozzle;
    for (const auto& mat : *shipped_materials()) {
        auto it = group_min_nozzle.find(mat.compat_group);
        if (it == group_min_nozzle.end())
            group_min_nozzle[mat.compat_group] = mat.nozzle_min;
        else
            it->second = std::min(it->second, mat.nozzle_min);
    }

    for (const auto& preset : get_drying_presets_by_group()) {
        INFO("preset: " << preset.name << " at " << preset.temp_c
                        << " C, group's lowest nozzle_min " << group_min_nozzle[preset.name]);
        REQUIRE(group_min_nozzle.count(preset.name) == 1);
        CHECK(preset.temp_c <= group_min_nozzle[preset.name] - 100);
    }
}

TEST_CASE("drying data has exactly ONE source, and every consumer derives from it",
          "[filament][database][invariant][drying]") {
    // THE anti-regression gate for this whole file.
    //
    // Three places report a drying temperature and time, and only one owns it:
    //   (a) `types` dry_temp / dry_time   <- the source
    //   (b) get_drying_presets_by_group() <- derived from (a): the group MAX
    //   (c) get_comfort_range()           <- reports (b)'s preset for the material
    // This test fails if anyone gives (b) or (c) an independent opinion, because
    // the moment a hardcoded number appears it stops matching the derivation below.
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name << " (group " << mat.compat_group << ")");
        const auto comfort = get_comfort_range(mat.name);
        REQUIRE(comfort.has_value());

        const auto preset = get_drying_preset_for_material(mat.name);
        if (preset.has_value()) {
            // (c) must report exactly what (b) offers, which is exactly what (a) says.
            CHECK(comfort->dry_temp_c == preset->temp_c);
            CHECK(comfort->dry_time_hours == preset->time_min / 60);
            // ...and (b) must cover this material's own (a) values.
            CHECK(preset->temp_c >= mat.dry_temp_c);
            CHECK(preset->time_min >= mat.dry_time_min);
        } else {
            // No preset only happens when the whole group is non-hygroscopic.
            CHECK(mat.dry_temp_c == 0);
            CHECK(comfort->dry_temp_c == 0);
            CHECK(comfort->dry_time_hours == 0);
        }
    }

    // Aliases must not open a side door to different drying numbers.
    for (const auto& alias : kMaterialAliases) {
        INFO("alias: " << alias.alias << " -> " << alias.canonical);
        const auto via_alias = get_comfort_range(alias.alias);
        const auto via_canonical = get_comfort_range(alias.canonical);
        REQUIRE(via_alias.has_value());
        REQUIRE(via_canonical.has_value());
        CHECK(via_alias->dry_temp_c == via_canonical->dry_temp_c);
        CHECK(via_alias->dry_time_hours == via_canonical->dry_time_hours);
        CHECK(via_alias->max_humidity_good == via_canonical->max_humidity_good);
    }
}

TEST_CASE("get_categories returns exactly the distinct categories in MATERIALS",
          "[filament][database][invariant]") {
    // NOTE: get_categories() / get_materials_by_category() are currently DEAD
    // CODE — nothing in src/ calls them. They are a documented seam for future
    // grouped picker headings, so they are tested to stay correct rather than
    // left to rot silently.
    std::set<std::string> expected;
    for (const auto& mat : *shipped_materials()) {
        REQUIRE(mat.category != nullptr);
        CHECK(std::string_view(mat.category) != "");
        expected.insert(mat.category);
    }

    auto actual_vec = get_categories();
    std::set<std::string> actual(actual_vec.begin(), actual_vec.end());

    INFO("expected: " << join(expected));
    INFO("actual:   " << join(actual));
    CHECK(actual == expected);
    // No duplicates: the vector and the deduped set must be the same size.
    CHECK(actual_vec.size() == actual.size());
}

TEST_CASE("get_materials_by_category partitions MATERIALS exactly",
          "[filament][database][invariant]") {
    // Every material lands in exactly one bucket: none dropped, none counted
    // twice. A stray whitespace or case difference in a category string would
    // orphan a material from a grouped picker without any other symptom.
    std::map<std::string, int> seen;
    size_t total = 0;

    for (const auto* cat : get_categories()) {
        auto bucket = get_materials_by_category(cat);
        INFO("category: " << cat);
        CHECK_FALSE(bucket.empty());
        total += bucket.size();
        for (const auto& mat : bucket) {
            CHECK(std::string_view(mat.category) == std::string_view(cat));
            seen[mat.name]++;
        }
    }

    CHECK(total == shipped_materials()->size());
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name);
        CHECK(seen[mat.name] == 1);
    }

    // An unknown category yields nothing rather than everything.
    CHECK(get_materials_by_category("NoSuchCategory").empty());
    CHECK(get_materials_by_category("").empty());
}

TEST_CASE("resolve_alias is idempotent", "[filament][database][invariant][alias]") {
    // Resolving an already-resolved name must be a no-op, otherwise an alias
    // chain (A -> B where B is itself an alias) would resolve differently
    // depending on how many times it was passed through.
    for (const auto& alias : kMaterialAliases) {
        INFO("alias: " << alias.alias << " -> " << alias.canonical);
        auto once = resolve_alias(alias.alias);
        auto twice = resolve_alias(once);
        CHECK(once == twice);
        CHECK(once == std::string_view(alias.canonical));
    }
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name);
        CHECK(resolve_alias(mat.name) == std::string_view(mat.name));
    }
}

TEST_CASE("find_material is case-insensitive for every material and alias",
          "[filament][database][invariant]") {
    // Catalog `type` strings arrive in whatever case the source used ("SILK" from
    // the AD5X firmware whitelist, "PLA" from Orca). A row that only matches in
    // its declared case would strand every product that spells it differently.
    for (const auto& mat : *shipped_materials()) {
        const std::string name = mat.name;
        std::string up = name, lo = name;
        std::transform(up.begin(), up.end(), up.begin(), ::toupper);
        std::transform(lo.begin(), lo.end(), lo.begin(), ::tolower);

        INFO("material: " << name);
        for (const auto& variant : {name, up, lo}) {
            INFO("  variant: " << variant);
            auto found = find_material(variant);
            REQUIRE(found.has_value());
            CHECK(std::string_view(found->name) == std::string_view(mat.name));
        }
    }

    for (const auto& alias : kMaterialAliases) {
        std::string up = alias.alias, lo = lower(alias.alias);
        std::transform(up.begin(), up.end(), up.begin(), ::toupper);

        INFO("alias: " << alias.alias);
        for (const auto& variant : {std::string(alias.alias), up, lo}) {
            INFO("  variant: " << variant);
            auto found = find_material(variant);
            REQUIRE(found.has_value());
            CHECK(std::string_view(found->name) == std::string_view(alias.canonical));
        }
    }
}

TEST_CASE("find_material agrees with resolve_alias", "[filament][database][invariant][alias]") {
    // find_material() runs resolve_alias() first. The two must never disagree, or
    // a caller that pre-resolves gets a different material than one that does not.
    for (const auto& alias : kMaterialAliases) {
        INFO("alias: " << alias.alias);
        auto via_alias = find_material(alias.alias);
        auto via_canonical = find_material(resolve_alias(alias.alias));
        REQUIRE(via_alias.has_value());
        REQUIRE(via_canonical.has_value());
        CHECK(std::string_view(via_alias->name) == std::string_view(via_canonical->name));
        CHECK(via_alias->nozzle_min == via_canonical->nozzle_min);
        CHECK(via_alias->nozzle_max == via_canonical->nozzle_max);
        CHECK(via_alias->bed_temp == via_canonical->bed_temp);
        CHECK(std::string_view(via_alias->compat_group) ==
              std::string_view(via_canonical->compat_group));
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

TEST_CASE("MATERIALS - names survive JSON and Orca string matching",
          "[filament][database][invariant]") {
    // Material names are written into settings.json, matched against Orca's
    // filament type strings, and compared verbatim by AMS backends. A quote,
    // backslash, control character or stray edge whitespace breaks one of those
    // paths without breaking the build.
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    for (const auto& mat : *shipped_materials()) {
        const std::string name = mat.name;
        const std::string label = "material: [" + name + "]";
        SAMPLE_REQUIRE(samples, !name.empty(),
                       label); // front()/back() below need a non-empty string
        SAMPLE_CHECK(samples, name.find('"') == std::string::npos, label);
        SAMPLE_CHECK(samples, name.find('\\') == std::string::npos, label);
        SAMPLE_CHECK(samples, name.find(',') == std::string::npos, label); // breaks CSV-ish params
        SAMPLE_CHECK(samples, name.front() != ' ', label);
        SAMPLE_CHECK(samples, name.back() != ' ', label);
        for (unsigned char c : name) {
            const std::string char_label = label + " char: " + std::to_string(c);
            SAMPLE_CHECK(samples, c >= 0x20, char_label); // no control chars
            SAMPLE_CHECK(samples, c < 0x7F, char_label);  // pure ASCII; non-ASCII breaks matching
        }
        // Double spaces are almost always an accidental paste artifact.
        SAMPLE_CHECK(samples, name.find("  ") == std::string::npos, label);
        expected += 7 + 2 * name.size();
    }
    samples.done(expected);
}

// Cross-consumer guards — independent hardcoded lists that drift apart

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

TEST_CASE("DEFAULT_PRESET_MATERIALS all resolve", "[filament][database][invariant]") {
    // include/material_settings_manager.h — the four types the settings UI seeds
    // temperature-override presets for.
    for (const auto* name : helix::kDefaultPresetMaterials) {
        INFO("preset material: " << name);
        auto mat = find_material(name);
        REQUIRE(mat.has_value());
        CHECK(mat->nozzle_min > 0);
        CHECK(mat->nozzle_max > mat->nozzle_min);
        CHECK(mat->bed_temp > 0);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "every mock-backend fixture material resolves",
                 "[filament][database][invariant][mock]") {
    // ~100 material strings live as fixture CONTENT inside the mock backends
    // (ams_backend_mock.cpp and friends). We deliberately do NOT consolidate them —
    // varied fixtures are the point. But a typo there ("PTEG", "PLA_CF") produces a
    // slot that silently inherits a 0 °C bed and no drying data, and every screenshot
    // and demo built on that fixture is quietly wrong. This walks each scripted
    // configuration the mock can be put into and asserts the database resolves what
    // the mock emits, aliases included.
    //
    // If a fixture string legitimately should not resolve, name it in
    // kNonResolvingFixtureMaterials below with a reason — do not weaken the check.
    static const std::set<std::string> kNonResolvingFixtureMaterials = {
        // (empty) — every mock fixture material currently resolves.
    };

    // Each entry drives the mock into one scripted configuration. Adding a new
    // mock mode? Add it here so its fixture strings are covered too.
    using ModeSetter = std::function<void(helix::AmsBackendMock&)>;
    const std::vector<std::pair<const char*, ModeSetter>> kModes = {
        {"default", [](helix::AmsBackendMock&) {}},
    };

    size_t checked = 0;
    std::string silent_modes; // modes that produced no material to check
    for (const auto& [mode_name, apply_mode] : kModes) {
        const size_t before = checked;
        helix::AmsBackendMock backend;
        apply_mode(backend);
        backend.start();

        const auto info = backend.get_system_info();
        for (int i = 0; i < info.total_slots; ++i) {
            const auto slot = backend.get_slot_info(i);
            if (slot.material.empty()) {
                continue; // empty slot — nothing to resolve
            }
            if (kNonResolvingFixtureMaterials.count(slot.material) > 0) {
                continue;
            }
            INFO("mock mode: " << mode_name << " slot " << i << " material: " << slot.material);
            CHECK(find_material(slot.material).has_value());
            ++checked;
        }
        if (checked == before) {
            silent_modes += std::string(silent_modes.empty() ? "" : ", ") + mode_name;
        }
    }

    // The AFC rigs the --test printer publishes carry their lanes' materials in AFC's own
    // status objects.
    constexpr const char* kAfcRigs[] = {"afc",     "multi",   "mixed",    "vivid",
                                        "htlf",    "torture", "stealth",  "afc_direct",
                                        "afc_ace", "afc_cfs", "afc_bmcu", "quattro_box"};
    for (const char* rig : kAfcRigs) {
        const size_t before = checked;
        const auto status = helix::test::afc_rig(rig).status;
        for (auto it = status.begin(); it != status.end(); ++it) {
            const std::string& key = it.key();
            if (key.rfind("AFC_lane ", 0) != 0 && key.rfind("AFC_stepper ", 0) != 0) {
                continue;
            }
            const auto field = it.value().find("material");
            if (field == it.value().end() || !field->is_string()) {
                continue;
            }
            const std::string material = field->get<std::string>();
            if (material.empty() || kNonResolvingFixtureMaterials.count(material) > 0) {
                continue;
            }
            INFO("AFC rig: " << rig << " " << key << " material: " << material);
            CHECK(find_material(material).has_value());
            ++checked;
        }
        if (checked == before) {
            silent_modes += std::string(silent_modes.empty() ? "" : ", ") + rig;
        }
    }

    // Guard the guard: if the mock stops producing slots (API drift, start() failing
    // silently), the loop above would vacuously pass while checking nothing.
    INFO("materials checked across " << kModes.size() + std::size(kAfcRigs)
                                     << " mock configurations");
    CHECK(checked >= 20);
    // And every configuration in the table took part, or its fixture goes unchecked.
    INFO("modes with no material checked: " << silent_modes);
    CHECK(silent_modes.empty());
}

TEST_CASE("get_comfort_range covers EVERY material, and only real materials",
          "[filament][database][invariant]") {
    // get_comfort_range() is derived (a hardcoded name list would cover only a
    // fraction of the materials and disagree with MATERIALS on drying temps):
    // humidity from the material's compat group, drying from
    // get_drying_presets_by_group(). Coverage is therefore total by construction,
    // and this asserts that construction actually holds — a compat group with no
    // kGroupHumidityRanges row would fall into the fail-closed nullopt branch and
    // silently drop that material off the AMS humidity indicator.
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name << " (group " << mat.compat_group << ")");
        const auto range = get_comfort_range(mat.name);
        REQUIRE(range.has_value());
        CHECK(std::string_view(range->material) == std::string_view(mat.name));
        CHECK(range->max_humidity_good > 0.0f);
        CHECK(range->max_humidity_good < range->max_humidity_warn);
        CHECK(range->max_humidity_warn <= 100.0f);
        // Drying is 0/0 exactly when the material is non-hygroscopic.
        if (mat.dry_temp_c == 0 && !get_drying_preset_for_material(mat.name).has_value()) {
            CHECK(range->dry_temp_c == 0);
        } else {
            CHECK(range->dry_temp_c > 0);
            CHECK(range->dry_time_hours > 0);
        }
    }

    // Aliases resolve; unknown names do not.
    for (const auto& alias : kMaterialAliases) {
        INFO("alias: " << alias.alias);
        CHECK(get_comfort_range(alias.alias).has_value());
    }
    CHECK_FALSE(get_comfort_range("NoSuchMaterial").has_value());
    CHECK_FALSE(get_comfort_range("").has_value());

    // Pin the user-visible thresholds that the AMS indicator colour-codes against,
    // so a careless edit to kGroupHumidityRanges shows up as a test failure rather
    // than as a green badge on a wet spool.
    CHECK(get_comfort_range("PLA")->max_humidity_good == Catch::Approx(50.0f));
    CHECK(get_comfort_range("PETG")->max_humidity_good == Catch::Approx(40.0f));
    CHECK(get_comfort_range("ABS")->max_humidity_good == Catch::Approx(35.0f));
    CHECK(get_comfort_range("PA")->max_humidity_good == Catch::Approx(20.0f));
    CHECK(get_comfort_range("Nylon")->max_humidity_good == Catch::Approx(20.0f)); // via alias
}

TEST_CASE("MATERIAL_HUMIDITY_OVERRIDES stay small, real, and earned",
          "[filament][database][invariant]") {
    // The override table exists because a few materials are genuinely unlike their
    // compat group in moisture sensitivity (PVA/BVOH dissolve in humid air but
    // group with PLA; HIPS is styrenic but groups with ABS/ASA). That is a narrow
    // licence, and this keeps it narrow: every override must name a real material
    // AND actually differ from its group, so an entry that merely restates the
    // group value — or one whose group later moved to match it — gets deleted
    // instead of accumulating into the parallel list this replaced.
    CHECK(std::size(kMaterialHumidityOverrides) <= 6);

    for (const auto& ovr : kMaterialHumidityOverrides) {
        INFO("override: " << ovr.group);
        auto mat = find_material(ovr.group);
        REQUIRE(mat.has_value());
        // Exact spelling, not just resolvable: the lookup compares verbatim.
        CHECK(std::string_view(mat->name) == std::string_view(ovr.group));
        CHECK(ovr.max_humidity_good < ovr.max_humidity_warn);

        const GroupHumidityRange* group_row = nullptr;
        for (const auto& gr : kGroupHumidityRanges) {
            if (std::string_view(gr.group) == std::string_view(mat->compat_group)) {
                group_row = &gr;
                break;
            }
        }
        REQUIRE(group_row != nullptr);
        INFO("  group " << mat->compat_group << " is " << group_row->max_humidity_good << "/"
                        << group_row->max_humidity_warn);
        CHECK((ovr.max_humidity_good != group_row->max_humidity_good ||
               ovr.max_humidity_warn != group_row->max_humidity_warn));
    }
}

TEST_CASE("GROUP_HUMIDITY_RANGES covers every compat group exactly once",
          "[filament][database][invariant]") {
    // The structural reason get_comfort_range() can be total. A new compat group
    // in the `types` table with no humidity row fails HERE, naming the group, rather
    // than surfacing later as a material that mysteriously has no indicator.
    std::set<std::string> groups;
    for (const auto& mat : *shipped_materials())
        groups.insert(mat.compat_group);

    std::set<std::string> rows;
    for (const auto& gr : kGroupHumidityRanges) {
        INFO("humidity row: " << gr.group);
        CHECK(gr.max_humidity_good < gr.max_humidity_warn);
        CHECK(gr.max_humidity_warn <= 100.0f);
        CHECK(rows.insert(gr.group).second); // no duplicate rows
    }

    INFO("groups: " << join(groups));
    INFO("rows:   " << join(rows));
    CHECK(rows == groups); // both directions: no gap, no orphan row
}

// Layer B — catalog integrity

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

    // {brand, name} is what the picker actually shows the user. Two rows with the
    // same pair render as two identical, indistinguishable entries.
    //
    // This was allowlisted for Generic/PETG-CF, which shipped twice because the
    // importer's seed-merge key included `type` and Orca mislabels their Generic
    // PETG-CF profile as type "PETG" — so the correctly-typed seed entry missed
    // and got appended as `generic-petg-cf-2`. Fixed at the source (the merge key
    // dropped `type`), so there is no allowlist here any more and any duplicate
    // fails outright.
    std::map<std::pair<std::string, std::string>, int> pair_counts;
    std::set<std::string> ids;
    // A CFS RFID tag resolves through codes["cfs"]; a code two products carry
    // resolves to whichever loaded first.
    std::set<std::string> cfs_codes;

    helix::test::SampleChecks samples;
    std::size_t cfs_checked = 0;
    for (const auto* p : all) {
        INFO("product: " << p->id);
        // REQUIRE, not CHECK: front()/back() below are UB on an empty string.
        SAMPLE_REQUIRE(samples, !p->id.empty(), p->id);
        SAMPLE_REQUIRE(samples, !p->brand.empty(), p->id);
        SAMPLE_REQUIRE(samples, !p->name.empty(), p->id);
        SAMPLE_REQUIRE(samples, !p->type.empty(), p->id);
        // No edge whitespace — it survives into settings.json and breaks lookups.
        SAMPLE_CHECK(samples, p->id.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->id.back() != ' ', p->id);
        SAMPLE_CHECK(samples, p->brand.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->brand.back() != ' ', p->id);
        SAMPLE_CHECK(samples, p->name.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->name.back() != ' ', p->id);
        SAMPLE_CHECK(samples, p->type.front() != ' ', p->id);
        SAMPLE_CHECK(samples, p->type.back() != ' ', p->id);
        // ids are the merge key for the overlay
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
    // 13 checks per product, one more for each CFS code, one per {brand, name} pair.
    samples.done(all.size() * 13 + cfs_checked + pair_counts.size());
}

TEST_CASE_METHOD(HelixTestFixture, "catalog - every effective field is fully resolved",
                 "[filament_data][invariant]") {
    // to_effective() falls through to zero for EVERY inherited field when the type
    // does not resolve — not just the nozzle range. This walks all of them on all
    // products, which is the check that would have caught generic-pet's 0 °C bed.
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    REQUIRE(!all.empty());

    // A zero-width nozzle range carries no information: the picker renders
    // "200-200 C" and any range slider has zero travel.
    //
    // This was allowlisted for "generic-eva", where the importer wrote a profile's
    // single nozzle temperature (200) into BOTH keys. Fixed at the source
    // (build_product() now discards a degenerate Orca range and falls back to the
    // type range, and _assert_no_degenerate_ranges() refuses to emit a catalog
    // containing one from ANY source), so this is now an unconditional gate.
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    for (const auto* p : all) {
        const std::string label = p->id + " (type " + p->type + ")";
        SAMPLE_REQUIRE(samples, find_material(p->type).has_value(), label);

        SAMPLE_CHECK(samples, p->nozzle_min > 0, label);
        SAMPLE_CHECK(samples, p->nozzle_max > 0, label);
        SAMPLE_CHECK(samples, p->nozzle_min < p->nozzle_max, label);
        SAMPLE_CHECK(samples, p->nozzle_recommended > 0, label);
        SAMPLE_CHECK(samples, p->nozzle_min <= p->nozzle_recommended, label);
        SAMPLE_CHECK(samples, p->nozzle_recommended <= p->nozzle_max, label);
        SAMPLE_CHECK(samples, p->nozzle_min >= kNozzleFloor, label);
        SAMPLE_CHECK(samples, p->nozzle_max <= kNozzleCeil, label);

        SAMPLE_CHECK(samples, p->bed_temp >= 20, label);
        SAMPLE_CHECK(samples, p->bed_temp <= 160, label);

        SAMPLE_CHECK(samples, p->density_g_cm3 >= 0.80f, label);
        SAMPLE_CHECK(samples, p->density_g_cm3 <= 2.20f, label);

        SAMPLE_CHECK_FALSE(samples, p->compat_group.empty(), label);

        // chamber/dry are inherited wholesale from the type, so they must match
        // the type row exactly — a mismatch means to_effective() grew a bug.
        auto base = find_material(p->type);
        SAMPLE_CHECK(samples, p->chamber_temp_c == base->chamber_temp_c, label);
        SAMPLE_CHECK(samples, p->dry_temp_c == base->dry_temp_c, label);
        SAMPLE_CHECK(samples, p->dry_time_min == base->dry_time_min, label);
        SAMPLE_CHECK(samples, p->compat_group == std::string(base->compat_group), label);
        // Product-level drying pairing, same rule as Layer A.
        if (p->dry_temp_c == 0)
            SAMPLE_CHECK(samples, p->dry_time_min == 0, label);
        else
            SAMPLE_CHECK(samples, p->dry_time_min > 0, label);
        expected += 19 + 2 * p->codes.size();

        // Code values must be non-empty, or resolve_code() indexes on "".
        for (const auto& [scheme, code] : p->codes) {
            const std::string code_label = label + " code scheme: " + scheme;
            SAMPLE_CHECK_FALSE(samples, scheme.empty(), code_label);
            SAMPLE_CHECK_FALSE(samples, code.empty(), code_label);
        }
    }
    samples.done(expected);
}

TEST_CASE_METHOD(HelixTestFixture, "catalog - product temps do not wildly contradict their type",
                 "[filament_data][invariant]") {
    // A brand legitimately diverges from the generic type — LW-PLA foams at
    // 260-270 under type "PLA", Polymaker's Fiberon nylons use a 40 °C bed against
    // a type default of 80-90. So this is a WIDE envelope (50 °C) aimed at units
    // errors and wrong-`type` fields, not at second-guessing vendor data.
    //
    // The tighter divergences are surfaced as a WARN listing below so they stay
    // visible without gating the build.
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    REQUIRE(!all.empty());

    std::set<std::string> notable;
    helix::test::SampleChecks samples;

    for (const auto* p : all) {
        auto base = find_material(p->type);
        SAMPLE_REQUIRE(samples, base.has_value(), p->id);
        INFO("product: " << p->id << " (type " << p->type << ")" << " nozzle " << p->nozzle_min
                         << "-" << p->nozzle_max << " vs type " << base->nozzle_min << "-"
                         << base->nozzle_max << ", bed " << p->bed_temp << " vs type "
                         << base->bed_temp);

        SAMPLE_CHECK(samples, p->nozzle_min >= base->nozzle_min - kTypeDivergenceTolerance, p->id);
        SAMPLE_CHECK(samples, p->nozzle_max <= base->nozzle_max + kTypeDivergenceTolerance, p->id);
        SAMPLE_CHECK(samples, p->bed_temp >= base->bed_temp - kTypeDivergenceTolerance, p->id);
        SAMPLE_CHECK(samples, p->bed_temp <= base->bed_temp + kTypeDivergenceTolerance, p->id);

        if (p->nozzle_min < base->nozzle_min - 25 || p->nozzle_max > base->nozzle_max + 25 ||
            std::abs(p->bed_temp - base->bed_temp) > 25) {
            notable.insert(p->id + " (" + p->type + ")");
        }
    }
    samples.done(all.size() * 5);

    WARN("products diverging >25 C from their type's range: " << join(notable));
}

TEST_CASE_METHOD(HelixTestFixture, "two-layer closure - every material type is reachable or is",
                 "[filament_data][invariant][closure]") {
    // THE structural guard for two-layer drift
    //
    // Layer A (`types`) and Layer B (filaments.json, products) drift
    // because nothing forces them to agree, and every gap so far has been found by
    // a human audit: ASA-GF/ABS-CF/PC-CF/PC-GF/PET-GF/PLA-GF were invisible in the
    // picker for months, then 25 more were found the same way. An audit that only
    // runs when someone thinks to run it is not a guard.
    //
    // This closes the loop in BOTH directions and gates on it:
    //
    //   every MATERIALS row  ->  has a catalog product  XOR  is RESOLUTION_ONLY
    //   every catalog type   ->  resolves to a MATERIALS row
    //
    // So a new type added to filament_database.h now FAILS the build until someone
    // decides, explicitly and in the data, which of the two it is — a Generic seed
    // entry in scripts/fixtures/filament_seed.json, or a line in
    // kResolutionOnlyMaterials with the reason it is not user-selectable.
    // Neither choice can be made by accident, and neither can silently rot: a
    // RESOLUTION_ONLY entry that later gains a product fails here too.
    auto cat = FilamentCatalog::load_from_file("assets/filaments.json", false, "");
    auto all = cat.all_products();
    REQUIRE(!all.empty());

    // Reachability must resolve ALIASES: the catalog ships type "SILK" (the AD5X
    // firmware whitelist spelling), which is an alias of the "Silk PLA" row. A
    // raw string compare would report Silk PLA as unreachable and send the next
    // audit chasing a product that already exists.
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
        // Must name a real row, spelled exactly as MATERIALS spells it.
        auto mat = find_material(m);
        REQUIRE(mat.has_value());
        CHECK(std::string_view(mat->name) == std::string_view(m));
        CHECK(declared.insert(m).second); // no duplicate declarations
    }

    INFO("unreachable: " << join(unreachable));
    INFO("declared resolution-only: " << join(declared));

    // Direction 1: nothing is invisible by accident.
    for (const auto& name : unreachable) {
        INFO("material with no catalog product: " << name);
        CHECK(is_resolution_only(name));
    }
    // Direction 2: nothing is declared resolution-only while a product exists.
    for (const auto& name : declared) {
        INFO("resolution-only material: " << name);
        CHECK(unreachable.count(name) == 1);
    }
    // Both at once, so the failure message shows the whole picture.
    CHECK(unreachable == declared);
    CHECK(declared.size() == kResolutionOnlyCount);
    CHECK(reachable.size() + declared.size() == shipped_materials()->size());
}

// CF and GF are different materials (stiffness, abrasiveness, print temps), so the
// picker must never collapse them by aliasing one onto the other.
TEST_CASE("CF and GF variants stay distinct", "[filament_data]") {
    static const char* kPairs[][2] = {
        {"ASA-CF", "ASA-GF"},   {"ABS-CF", "ABS-GF"}, {"PC-CF", "PC-GF"}, {"PET-CF", "PET-GF"},
        {"PETG-CF", "PETG-GF"}, {"PA-CF", "PA-GF"},   {"PP-CF", "PP-GF"}, {"PPA-CF", "PPA-GF"},
    };
    for (const auto& pair : kPairs) {
        INFO("pair: " << pair[0] << " vs " << pair[1]);
        auto cf = find_material(pair[0]);
        auto gf = find_material(pair[1]);
        REQUIRE(cf.has_value());
        REQUIRE(gf.has_value());
        CHECK(std::string(cf->name) == pair[0]);
        CHECK(std::string(gf->name) == pair[1]);
    }
}
