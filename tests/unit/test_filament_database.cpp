// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h"
#include "filament_database.h"
#include "filament_variants.h"

#include <algorithm>
#include <set>
#include <string_view>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace filament;
using Catch::Approx;

TEST_CASE("find_material returns a material's row, or nothing", "[filament][database]") {
    const auto pla = find_material("PLA");
    REQUIRE(pla.has_value());
    CHECK(std::string_view(pla->name) == "PLA");
    CHECK(pla->nozzle_min == 190);
    CHECK(pla->nozzle_max == 220);
    CHECK(pla->bed_temp == 60);

    const auto abs = find_material("ABS");
    REQUIRE(abs.has_value());
    CHECK(std::string_view(abs->category) == "Engineering");
    CHECK(abs->nozzle_max > abs->nozzle_min);
    CHECK(abs->bed_temp > 0);
    CHECK(abs->dry_temp_c == 60);
    CHECK(abs->dry_time_min == 240);
    CHECK(abs->density_g_cm3 == Approx(1.04f).epsilon(0.01f));
    CHECK(abs->chamber_temp_c == 50);
    CHECK(std::string_view(abs->compat_group) == "ABS_ASA");

    CHECK_FALSE(find_material("FooBar").has_value());
    CHECK_FALSE(find_material("").has_value());
}

TEST_CASE("are_materials_compatible: one group swaps, support only for itself",
          "[filament][database][compat]") {
    struct Row {
        const char* a;
        const char* b;
        bool compatible;
    };
    const Row rows[] = {
        {"PLA", "PLA-CF", true},
        {"PLA", "PLA+", true},
        {"Silk PLA", "Matte PLA", true},
        {"ABS", "ASA", true},
        {"PC-ABS", "ASA", true},
        {"PLA", "PETG", false},
        {"PLA", "ABS", false},
        {"PETG", "ABS", false},
        {"PC", "PA", false},
        // HIPS shares ABS's drying group and PVA/BVOH share PLA's, but a support interface is
        // never a substitute for the model material.
        {"HIPS", "ASA", false},
        {"ASA", "HIPS", false},
        {"HIPS", "ABS", false},
        {"PVA", "PLA", false},
        {"PLA", "BVOH", false},
        {"PVA", "BVOH", false},
        {"HIPS", "HIPS", true},
        {"hips", "HIPS", true},
        {"PVA", "PVA", true},
        // PP and PE bond only to themselves.
        {"PP", "PETG", false},
        {"PP", "PLA", false},
        {"PE", "PP", false},
        {"PP", "PP-CF", true},
        {"PP-CF", "PP-GF", true},
        {"SBS", "TPU", false},
        {"CoPE", "TPU", false},
        {"EVA", "TPU", false},
        // Unknown blocks nothing.
        {"FooBar", "PLA", true},
        {"PLA", "FooBar", true},
        {"HIPS", "FooBar", true},
        {"FooBar", "BazQux", true},
    };
    for (const auto& row : rows) {
        INFO(row.a << " / " << row.b);
        CHECK(are_materials_compatible(row.a, row.b) == row.compatible);
    }
    REQUIRE(std::string_view(get_compatibility_group("HIPS")) == "ABS_ASA");
    REQUIRE(std::string_view(get_compatibility_group("PVA")) == "PLA");
    // The wrapper callers use, on vendor spellings.
    CHECK_FALSE(filament::materials_compatible("HIPS", "ASA Basic"));
    CHECK(filament::materials_compatible("HIPS", "HIPS"));

    const std::pair<const char*, const char*> groups[] = {
        {"PLA", "PLA"}, {"PETG", "PETG"}, {"ABS", "ABS_ASA"},   {"PA", "PA"},
        {"TPU", "TPU"}, {"PC", "PC"},     {"PEEK", "HIGH_TEMP"}};
    for (const auto& [material, group] : groups) {
        INFO(material);
        CHECK(std::string_view(get_compatibility_group(material)) == group);
    }
    CHECK(get_compatibility_group("FooBar") == nullptr);
}

TEST_CASE("weight_to_length_m converts grams to meters", "[filament][database][weight]") {
    struct Row {
        float grams, density, diameter, meters;
    };
    const Row rows[] = {
        {1000.0f, 1.24f, 1.75f, 335.0f},
        {0.0f, 1.24f, 1.75f, 0.0f},
        {1000.0f, 1.24f, 2.85f, 126.4f}, // about 2.65x shorter than 1.75mm
        {1000.0f, 1.04f, 1.75f, 399.8f}, // less dense, longer
    };
    for (const auto& row : rows) {
        CAPTURE(row.grams, row.density, row.diameter);
        CHECK(weight_to_length_m(row.grams, row.density, row.diameter) ==
              Approx(row.meters).epsilon(0.05f));
    }
}

TEST_CASE("Phase 2 - get_default_drying_presets matches filament database",
          "[filament][database][phase2][ams]") {
    auto ams_presets = helix::get_default_drying_presets();
    auto filament_presets = get_drying_presets_by_group();

    // For each filament preset, there should be a matching ams preset with same temp/time
    for (const auto& fp : filament_presets) {
        bool found = false;
        for (const auto& ap : ams_presets) {
            if (ap.name == fp.name) {
                found = true;
                // Temperature should match (ams uses float, filament uses int)
                CHECK(static_cast<int>(ap.temp_c) == fp.temp_c);
                // Duration should match
                CHECK(ap.duration_min == fp.time_min);
                break;
            }
        }
        INFO("Missing preset for: " << fp.name);
        CHECK(found);
    }
}

TEST_CASE("every material row is unique and internally consistent", "[filament][database]") {
    std::set<std::string> seen;
    for (const auto& mat : *shipped_materials()) {
        INFO("material: " << mat.name);
        CHECK(seen.insert(mat.name).second);
        CHECK(mat.nozzle_min > 0);
        CHECK(mat.nozzle_max >= mat.nozzle_min);
        CHECK(mat.bed_temp > 0);
        CHECK(mat.density_g_cm3 > 0.0f);
        CHECK(std::string_view(mat.category) != "");
        CHECK(std::string_view(mat.compat_group) != "");
        // Non-hygroscopic means both are 0.
        CHECK((mat.dry_temp_c == 0) == (mat.dry_time_min == 0));
    }
}

TEST_CASE("no material alias shadows a real material name", "[filament][database][alias]") {
    // An alias whose name also exists as a MATERIALS row would silently redirect
    // lookups away from that row (resolve_alias runs first in find_material).
    for (const auto& alias : kMaterialAliases) {
        INFO("alias: " << alias.alias);
        bool shadows = false;
        for (const auto& mat : *shipped_materials()) {
            std::string a(alias.alias), m(mat.name);
            std::transform(a.begin(), a.end(), a.begin(), ::tolower);
            std::transform(m.begin(), m.end(), m.begin(), ::tolower);
            if (a == m)
                shadows = true;
        }
        CHECK_FALSE(shadows);
        // ...and every alias must point at something real.
        bool resolves = false;
        for (const auto& mat : *shipped_materials())
            if (std::string_view(mat.name) == std::string_view(alias.canonical))
                resolves = true;
        CHECK(resolves);
    }
}
