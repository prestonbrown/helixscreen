// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nozzle_material_memory.cpp
 * @brief The material a filament op heats for: the hottest one it melts, and the
 *        per-heater memory of what went through the melt zone.
 *
 * Run with: ./build/bin/helix-tests "[nozzle_material]"
 */

#include "nozzle_material_memory.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::NozzleMaterialMemory;
using helix::ui::PreheatTarget;

namespace {

const PreheatTarget kPla{210, "PLA"};
const PreheatTarget kPetg{240, "PETG"};
const PreheatTarget kAsa{255, "ASA"};

std::optional<int> temp_of(const std::optional<PreheatTarget>& m) {
    return m ? std::optional<int>(m->temp_c) : std::nullopt;
}

} // namespace

TEST_CASE("NozzleMaterialMemory: survives its JSON round trip",
          "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", kAsa, -1);
    memory.note_loaded("extruder", kPla, -1);
    memory.note_loaded("extruder1", kPetg, -1);
    memory.note_unloaded("extruder1");

    const NozzleMaterialMemory back = NozzleMaterialMemory::from_json(memory.to_json());
    CHECK(back == memory);
    CHECK(temp_of(back.in_nozzle("extruder", std::nullopt)) == 210);
    CHECK(temp_of(back.find("extruder")->outgoing) == 255);
    CHECK_FALSE(back.in_nozzle("extruder1", std::nullopt));

    CHECK(NozzleMaterialMemory::from_json("") == NozzleMaterialMemory{});
    CHECK(NozzleMaterialMemory::from_json("not json") == NozzleMaterialMemory{});
    CHECK(NozzleMaterialMemory::from_json(R"({"extruder":{"last":{"temp_c":0}}})") ==
          NozzleMaterialMemory{});
}
