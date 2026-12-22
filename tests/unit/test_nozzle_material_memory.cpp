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

using helix::ui::FilamentHeatOp;
using helix::ui::NozzleMaterialMemory;
using helix::ui::op_preheat_material;
using helix::ui::PreheatTarget;

namespace {

const PreheatTarget kPla{210, "PLA"};
const PreheatTarget kPetg{240, "PETG"};
const PreheatTarget kAsa{255, "ASA"};

std::optional<int> temp_of(const std::optional<PreheatTarget>& m) {
    return m ? std::optional<int>(m->temp_c) : std::nullopt;
}

} // namespace

TEST_CASE("op_preheat_material heats for the hottest material the op melts",
          "[filament][preheat][nozzle_material]") {
    using Op = FilamentHeatOp;
    using Target = std::optional<PreheatTarget>;
    const Target none;
    struct Row {
        const char* name;
        Op op;
        Target lane, nozzle, outgoing;
        int temp; // 0 = nothing named
        const char* material;
    };
    const Row rows[] = {
        {"load into an empty head", Op::Load, kPla, none, none, 210, "PLA"},
        {"load over a hotter material", Op::Load, kPla, kAsa, none, 255, "ASA"},
        {"load over a cooler material", Op::Load, kAsa, kPla, none, 255, "ASA"},
        {"unload a relabeled lane", Op::Unload, kPla, kAsa, none, 255, "ASA"},
        {"unload an unknown nozzle", Op::Unload, kPetg, none, none, 240, "PETG"},
        {"purge a hotter outgoing", Op::Purge, kPla, kPla, kAsa, 255, "ASA"},
        {"purge a hotter incoming", Op::Purge, kAsa, kAsa, kPla, 255, "ASA"},
        {"purge with no outgoing", Op::Purge, kPla, kPla, none, 210, "PLA"},
        {"extrude ignores outgoing", Op::Extrude, kPla, kPla, kAsa, 210, "PLA"},
        {"extrude heats for the nozzle", Op::Extrude, kPla, kPetg, kAsa, 240, "PETG"},
        {"retract ignores outgoing", Op::Retract, kPla, kPla, kAsa, 210, "PLA"},
        {"retract heats for the nozzle", Op::Retract, kPla, kPetg, none, 240, "PETG"},
        {"nothing named", Op::Purge, none, none, none, 0, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const Target m = op_preheat_material(row.op, row.lane, row.nozzle, row.outgoing);
        CHECK(temp_of(m).value_or(0) == row.temp);
        CHECK((m ? m->material_name : std::string()) == row.material);
    }
}

TEST_CASE("NozzleMaterialMemory tracks each head's loaded and outgoing material",
          "[filament][preheat][nozzle_material]") {
    const PreheatTarget pc{290, "PC"};
    NozzleMaterialMemory memory;
    auto outgoing = [&memory] { return temp_of(memory.find("extruder")->outgoing).value_or(0); };
    auto in_nozzle = [&memory](const char* head) {
        return temp_of(memory.in_nozzle(head, std::nullopt)).value_or(0);
    };

    // Relabeling the loaded lane is no swap.
    CHECK(memory.note_loaded("extruder", pc, 2));
    CHECK_FALSE(memory.note_loaded("extruder", pc, 2)); // the same reading again
    CHECK(memory.note_loaded("extruder", kPla, 2));
    CHECK(in_nozzle("extruder") == 210);
    CHECK_FALSE(memory.find("extruder")->outgoing);

    // Another lane is a swap; the hottest unpurged material stays outgoing.
    memory.note_loaded("extruder", kAsa, 3);
    CHECK(outgoing() == 210);
    memory.note_loaded("extruder", kPetg, 4);
    CHECK(outgoing() == 255);
    memory.note_loaded("extruder", kPla, 5);
    CHECK(outgoing() == 255);
    // The firmware's loaded lane outranks the memory.
    CHECK(temp_of(memory.in_nozzle("extruder", kPetg)) == 240);

    CHECK(memory.note_purged("extruder"));
    CHECK_FALSE(memory.find("extruder")->outgoing);
    CHECK_FALSE(memory.note_purged("extruder"));

    // An unloaded head holds nothing; loading the same lane again is a swap.
    CHECK(memory.note_unloaded("extruder"));
    CHECK(in_nozzle("extruder") == 0);
    memory.note_loaded("extruder", kAsa, 5);
    CHECK(in_nozzle("extruder") == 255);
    CHECK(outgoing() == 210);

    // Heads are kept apart.
    memory.note_loaded("extruder1", kPla, -1);
    CHECK(in_nozzle("extruder") == 255);
    CHECK(in_nozzle("extruder1") == 210);
    CHECK_FALSE(memory.find("extruder2"));
}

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
