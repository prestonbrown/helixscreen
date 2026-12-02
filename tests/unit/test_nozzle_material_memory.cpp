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

TEST_CASE("op_preheat_material: a load into an empty head heats for the incoming lane",
          "[filament][preheat][nozzle_material]") {
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Load, kPla, std::nullopt, std::nullopt)) ==
          210);
}

TEST_CASE("op_preheat_material: a swap from a hotter material heats for the one in the nozzle",
          "[filament][preheat][nozzle_material]") {
    const auto m = op_preheat_material(FilamentHeatOp::Load, kPla, kAsa, std::nullopt);
    REQUIRE(m);
    CHECK(m->temp_c == 255);
    CHECK(m->material_name == "ASA");
    // A cooler material in the nozzle leaves the incoming one in charge.
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Load, kAsa, kPla, std::nullopt)) == 255);
}

TEST_CASE("op_preheat_material: an unload melts what is in the nozzle",
          "[filament][preheat][nozzle_material]") {
    // The lane was re-labelled PLA, the head still holds ASA.
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Unload, kPla, kAsa, std::nullopt)) == 255);
    // Nothing known about the nozzle: the lane's material, as before.
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Unload, kPetg, std::nullopt, std::nullopt)) ==
          240);
}

TEST_CASE("op_preheat_material: a purge reaches the hotter of outgoing and incoming",
          "[filament][preheat][nozzle_material]") {
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Purge, kPla, kPla, kAsa)) == 255);
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Purge, kAsa, kAsa, kPla)) == 255);
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Purge, kPla, kPla, std::nullopt)) == 210);
}

TEST_CASE(
    "op_preheat_material: extrude and retract heat for the toolhead, not the outgoing residue",
    "[filament][preheat][nozzle_material]") {
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Extrude, kPla, kPla, kAsa)) == 210);
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Extrude, kPla, kPetg, kAsa)) == 240);
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Retract, kPla, kPla, kAsa)) == 210);
    CHECK(temp_of(op_preheat_material(FilamentHeatOp::Retract, kPla, kPetg, std::nullopt)) == 240);
}

TEST_CASE("op_preheat_material: nothing named anywhere names nothing",
          "[filament][preheat][nozzle_material]") {
    CHECK_FALSE(
        op_preheat_material(FilamentHeatOp::Purge, std::nullopt, std::nullopt, std::nullopt));
}

TEST_CASE("NozzleMaterialMemory: a swap keeps the outgoing material until a purge",
          "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    CHECK(memory.note_loaded("extruder", kAsa, -1));
    CHECK_FALSE(memory.note_loaded("extruder", kAsa, -1)); // the same reading again
    CHECK(temp_of(memory.in_nozzle("extruder", std::nullopt)) == 255);

    CHECK(memory.note_loaded("extruder", kPla, -1));
    const auto* head = memory.find("extruder");
    REQUIRE(head);
    CHECK(temp_of(head->last) == 210);
    CHECK(temp_of(head->outgoing) == 255);

    CHECK(memory.note_purged("extruder"));
    CHECK_FALSE(memory.find("extruder")->outgoing);
    CHECK_FALSE(memory.note_purged("extruder"));
}

TEST_CASE("NozzleMaterialMemory: relabeling the loaded lane is no swap",
          "[filament][preheat][nozzle_material]") {
    const PreheatTarget pc{290, "PC"};
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", pc, 2);
    CHECK(memory.note_loaded("extruder", kPla, 2));
    CHECK(temp_of(memory.in_nozzle("extruder", std::nullopt)) == 210);
    CHECK_FALSE(memory.find("extruder")->outgoing);

    // Another lane, or the same lane loaded again after an unload, is a swap.
    memory.note_loaded("extruder", kPetg, 3);
    CHECK(temp_of(memory.find("extruder")->outgoing) == 210);
    memory.note_unloaded("extruder");
    memory.note_loaded("extruder", kAsa, 3);
    CHECK(temp_of(memory.find("extruder")->outgoing) == 240);
}

TEST_CASE("NozzleMaterialMemory: the hottest unpurged material stays outgoing",
          "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", kAsa, -1);
    memory.note_loaded("extruder", kPla, -1);
    memory.note_loaded("extruder", kPetg, -1);
    CHECK(temp_of(memory.find("extruder")->outgoing) == 255);
}

TEST_CASE("NozzleMaterialMemory: an unloaded head holds nothing, and its residue goes outgoing",
          "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", kAsa, -1);
    CHECK(memory.note_unloaded("extruder"));
    CHECK_FALSE(memory.in_nozzle("extruder", std::nullopt));

    memory.note_loaded("extruder", kPla, -1);
    CHECK(temp_of(memory.in_nozzle("extruder", std::nullopt)) == 210);
    CHECK(temp_of(memory.find("extruder")->outgoing) == 255);
}

TEST_CASE("NozzleMaterialMemory: the firmware's loaded lane outranks the memory",
          "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", kPla, -1);
    CHECK(temp_of(memory.in_nozzle("extruder", kAsa)) == 255);
}

TEST_CASE("NozzleMaterialMemory: heaters are kept apart", "[filament][preheat][nozzle_material]") {
    NozzleMaterialMemory memory;
    memory.note_loaded("extruder", kAsa, -1);
    memory.note_loaded("extruder1", kPla, -1);
    CHECK(temp_of(memory.in_nozzle("extruder", std::nullopt)) == 255);
    CHECK(temp_of(memory.in_nozzle("extruder1", std::nullopt)) == 210);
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
