// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_catalog.h"
#include "helix_test_fixture.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using helix::printer::EffectiveFilament;
using helix::printer::FilamentCatalog;

namespace {
// TEST_MIRROR_OK: contains() is vector membership, not logic under test
bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}
} // namespace

// all_types is the fallback for a vendor the catalog does not carry.
TEST_CASE_METHOD(HelixTestFixture, "brands and types are sorted, unique and backed by products",
                 "[filament_catalog]") {
    auto cat = FilamentCatalog::load_full();
    auto sorted_unique = [](std::vector<std::string> v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
        return v;
    };
    const auto brands = cat.all_brands();
    CHECK(sorted_unique(brands).size() == brands.size());
    CHECK(contains(brands, "Generic"));

    const auto carriers = cat.brands_for_type("PLA");
    CHECK(contains(carriers, "Generic"));
    for (const auto& b : carriers) {
        CHECK_FALSE(cat.products_for(b, "PLA").empty());
    }

    const auto types = cat.all_types();
    CHECK(contains(types, "PLA"));
    CHECK(sorted_unique(types) == types);
    for (const auto& t : cat.types_for_brand("Generic")) {
        CHECK(contains(types, t));
    }
}

// Both are seed entries (scripts/fixtures/filament_seed.json) that Orca's library has no
// profile for: the AD5X whitelist's "SILK" row, and eSUN's ABS+ pair. A regen that drops one
// would leave a dead dropdown row.
TEST_CASE_METHOD(HelixTestFixture, "the picker offers the seeded products", "[filament_catalog]") {
    auto cat = FilamentCatalog::load_full();
    struct Row {
        const char* brand;
        const char* type;
        std::vector<std::string> names;
    };
    for (const auto& row : {Row{"Generic", "SILK", {}}, Row{"eSUN", "ABS+", {"ABS+", "ABS+HS"}}}) {
        INFO(row.brand << " " << row.type);
        const auto prods = cat.products_for(row.brand, row.type);
        REQUIRE_FALSE(prods.empty());
        std::vector<std::string> names;
        for (const auto* p : prods) {
            names.push_back(p->name);
            CHECK(p->nozzle_min > 0);
            CHECK(p->nozzle_min <= p->nozzle_recommended);
            CHECK(p->nozzle_recommended <= p->nozzle_max);
            CHECK(p->bed_temp > 0);
        }
        for (const auto& name : row.names)
            CHECK(contains(names, name));
    }
    for (const auto* p : cat.products_for("eSUN", "ABS+")) {
        CHECK(p->nozzle_min == 230);
        CHECK(p->nozzle_max == 270);
        CHECK(p->bed_temp == 100);
    }
}
