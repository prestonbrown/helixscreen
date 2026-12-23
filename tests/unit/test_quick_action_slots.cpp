// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "quick_action_slots.h"

#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::kQuickSlotLight;
using helix::QuickSlotInput;
using helix::QuickSlotKind;
using helix::resolve_quick_slots;

namespace {
QuickSlotInput unset(const char* def = "", bool renders = false) {
    return {false, def, renders};
}
QuickSlotInput set(std::string v, bool renders = false) {
    return {true, std::move(v), renders};
}
} // namespace

TEST_CASE("Quick slots: four slots and the LED resolve to what each shows", "[quick_slots]") {
    const auto E = QuickSlotKind::Empty;
    const auto M = QuickSlotKind::Macro;
    const auto L = QuickSlotKind::Light;
    const std::string light(kQuickSlotLight);
    struct Row {
        const char* name;
        std::array<QuickSlotInput, 4> in;
        bool led;
        std::array<QuickSlotKind, 4> shows;
    };
    const Row rows[] = {
        {"light fills the first never-set empty slot",
         {unset("clean_nozzle"), unset("bed_level"), unset(), unset()},
         true,
         {L, E, E, E}},
        {"defaults that resolve keep their macros",
         {unset("clean_nozzle", true), unset("bed_level", true), unset(), unset()},
         true,
         {M, M, L, E}},
        {"cleared slots are never filled",
         {set(""), set(""), set(""), set("")},
         true,
         {E, E, E, E}},
        {"four macros leave no room",
         {set("clean_nozzle", true), set("bed_level", true), set("purge", true),
          set("heat_soak", true)},
         true,
         {M, M, M, M}},
        {"an assigned light shows once",
         {unset("clean_nozzle"), unset("bed_level"), set(light), unset()},
         true,
         {E, E, L, E}},
        {"no controllable LED",
         {set(light), unset("bed_level"), unset(), unset()},
         false,
         {E, E, E, E}},
        // Assigned-but-missing counts as rendering: it shows greyed out.
        {"an assigned macro keeps its slot",
         {set("clean_nozzle", true), unset(), unset(), unset()},
         true,
         {M, L, E, E}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(resolve_quick_slots(row.in, row.led) == row.shows);
    }
}

TEST_CASE("Quick slot picker: shows the resolved value", "[quick_slots]") {
    const std::vector<std::string> names = {"load_filament", "clean_nozzle", "bed_level"};
    // A slot the light fills by default stores "" but shows Light (last entry).
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Light, "", names) == 4);
    // An assigned light shows Light too.
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Light, std::string(kQuickSlotLight),
                                         names) == 4);
    // A macro shows its own entry, and an empty slot "(Empty)".
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Macro, "clean_nozzle", names) == 2);
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Empty, "", names) == 0);
    // A stored slot this printer cannot run still shows what the user chose.
    CHECK(helix::quick_slot_picker_index(QuickSlotKind::Empty, "bed_level", names) == 3);
}
