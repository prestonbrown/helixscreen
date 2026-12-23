// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_load_preheat.cpp
 * @brief resolve_load_preheat_material(): the material a filament op heats for, on every surface.
 *
 * A wrong answer is silent: the nozzle heats for the wrong material and the printer jams.
 */

#include "filament_database.h"
#include "filament_op_slot_resolver.h"

#include <optional>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using helix::SlotInfo;
using helix::SlotStatus;

using helix::ui::kExternalSpoolSlot;
using helix::ui::load_preheat_temp;
using helix::ui::PreheatTarget;
using helix::ui::resolve_load_preheat_material;

namespace {

SlotInfo lane(const std::string& material) {
    SlotInfo s;
    s.material = material;
    s.status = material.empty() ? SlotStatus::EMPTY : SlotStatus::AVAILABLE;
    return s;
}

/// The catalog's own recommended temp for a material.
int db_recommended(const std::string& material) {
    auto m = filament::find_material(material);
    REQUIRE(m.has_value());
    return m->nozzle_recommended();
}

} // namespace

TEST_CASE("the targeted lane decides the preheat; the external spool stands in only when it "
          "names nothing",
          "[filament][preheat]") {
    const SlotInfo pla = lane("PLA");
    const SlotInfo petg = lane("PETG");
    const SlotInfo abs = lane("ABS");
    const SlotInfo nameless = lane("");
    SlotInfo vendor_only = lane("");
    vendor_only.nozzle_temp_min = 245;
    vendor_only.nozzle_temp_max = 265;

    struct Row {
        const char* name;
        int target_slot;
        const SlotInfo* target;
        const SlotInfo* external;
        const char* material; ///< nullptr: nothing resolves, so the caller's tail runs
    };
    const Row rows[] = {
        {"lane", 3, &petg, nullptr, "PETG"},
        {"lane over the external spool", 0, &pla, &petg, "PLA"},
        {"bypass ignores any lane", kExternalSpoolSlot, &abs, &petg, "PETG"},
        {"no backend", -1, nullptr, &petg, "PETG"},
        {"nameless lane falls through", 2, &nameless, &petg, "PETG"},
        {"bypass with no spool", kExternalSpoolSlot, nullptr, nullptr, nullptr},
        {"nameless lane, no spool", 0, &nameless, nullptr, nullptr},
        {"nothing at all", -1, nullptr, nullptr, nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto resolved = resolve_load_preheat_material(r.target_slot, r.target, r.external);
        REQUIRE(resolved.has_value() == (r.material != nullptr));
        if (r.material) {
            CHECK(resolved->temp_c == db_recommended(r.material));
            CHECK(resolved->material_name == r.material);
        }
    }

    // A vendor temperature with no material name still names the lane.
    const auto resolved = resolve_load_preheat_material(2, &vendor_only, &petg);
    REQUIRE(resolved.has_value());
    CHECK(resolved->temp_c == 255);
}

// A load pushes cold filament through the melt zone, the highest-viscosity demand the hotend
// sees: at nozzle_min that grinds and jams.
TEST_CASE("Load preheat uses the recommended temp, not the bottom of the window",
          "[filament][preheat]") {
    auto petg = filament::find_material("PETG");
    REQUIRE(petg.has_value());
    CHECK(load_preheat_temp(*petg) == petg->nozzle_recommended());
    CHECK(load_preheat_temp(*petg) > petg->nozzle_min);
    CHECK(load_preheat_temp(*petg) <= petg->nozzle_max);

    // A picked catalog product heats to its own temp over the lane's: SUNLU PLA+ 2.0 in the
    // bundled catalog prints at 220. An unknown material heats to the lane's own minimum.
    SlotInfo picked = lane("PLA");
    picked.catalog_id = "sunlu-pla-plus-2-0";
    picked.nozzle_temp_min = 215;
    picked.nozzle_temp_max = 215;
    SlotInfo unknown = lane("Unobtainium-9000");
    unknown.nozzle_temp_min = 235;
    const SlotInfo named = lane("PETG");

    const std::pair<const SlotInfo*, int> rows[] = {
        {&named, db_recommended("PETG")}, {&picked, 220}, {&unknown, 235}};
    for (const auto& [slot, temp] : rows) {
        INFO(slot->material);
        const auto resolved = resolve_load_preheat_material(0, slot, nullptr);
        REQUIRE(resolved.has_value());
        CHECK(resolved->temp_c == temp);
    }
}

TEST_CASE("A filament op heats to its material, raised to what the nozzle is already set to",
          "[filament][preheat]") {
    CHECK(helix::ui::filament_op_nozzle_temp(240, 260) == 260);
    CHECK(helix::ui::filament_op_nozzle_temp(240, 200) == 240);
    CHECK(helix::ui::filament_op_nozzle_temp(240, 0) == 240);
}
