// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Preset reassignment behind FilamentPanel's catalog picker: the check-then-save step
// FilamentPanel::reassign_preset() runs, and the save half of reset_presets_to_defaults().

#include "ui_panel_filament.h"

#include "material_settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("a preset takes a known material in a real slot, and reset restores the four",
          "[material_settings][presets][validate]") {
    using helix::filament_presets::reassign_preset_if_valid;
    auto& mgr = MaterialSettingsManager::instance();
    mgr.reset_preset_materials();

    CHECK(helix::filament_presets::validate_reassignment(3, "PC"));
    REQUIRE(reassign_preset_if_valid(2, "PA"));
    CHECK(mgr.get_preset_materials()[2] == "PA");

    const auto before = mgr.get_preset_materials();
    const struct {
        int slot;
        const char* material;
    } refused[] = {{-1, "PLA"}, {4, "PLA"}, {0, ""}, {0, "NOT_A_REAL_MATERIAL"}};
    for (const auto& row : refused) {
        CAPTURE(row.slot, row.material);
        CHECK_FALSE(reassign_preset_if_valid(row.slot, row.material));
        CHECK(mgr.get_preset_materials() == before);
    }

    helix::filament_presets::reset_to_defaults();
    const auto p = mgr.get_preset_materials();
    CHECK(p[0] == "PLA");
    CHECK(p[1] == "PETG");
    CHECK(p[2] == "ABS");
    CHECK(p[3] == "TPU");
    mgr.reset_preset_materials();
}
