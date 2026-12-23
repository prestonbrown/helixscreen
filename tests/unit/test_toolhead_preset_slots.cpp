// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolhead_preset_slots.cpp
 * @brief The Toolhead widget's preset slots in its config: the defaults, the round trip,
 * and what a malformed entry becomes.
 *
 * Run with: ./build/bin/helix-tests "[toolhead][presets]"
 */

#include "toolhead_preset_config_modal.h"
#include "toolhead_preset_slots.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using nlohmann::json;
using Kind = ToolheadPresetSlot::Kind;

namespace {

ToolheadPresetSlot position(MotionPreset p) {
    ToolheadPresetSlot slot;
    slot.kind = Kind::Position;
    slot.position = p;
    return slot;
}

ToolheadPresetSlot of_kind(Kind kind, std::string macro = {}) {
    ToolheadPresetSlot slot;
    slot.kind = kind;
    slot.macro = std::move(macro);
    return slot;
}

void check_same(const ToolheadPresetSlot& a, const ToolheadPresetSlot& b) {
    CHECK(a.kind == b.kind);
    if (a.kind == Kind::Position && b.kind == Kind::Position)
        CHECK(a.position == b.position);
    CHECK(a.macro == b.macro);
}

} // namespace

TEST_CASE("toolhead presets: a JSON round trip keeps every kind and position",
          "[toolhead][presets]") {
    const std::vector<ToolheadPresetSlots> cases = {
        {position(MotionPreset::RearRight), of_kind(Kind::ZUp), of_kind(Kind::ZDown)},
        {of_kind(Kind::Macro, "CLEAN_NOZZLE"), of_kind(Kind::Empty), of_kind(Kind::Park)},
        {position(MotionPreset::FrontLeft), position(MotionPreset::Left),
         of_kind(Kind::Macro, "PURGE")},
        {of_kind(Kind::DockTool), position(MotionPreset::Center), of_kind(Kind::DockTool)},
        {position(MotionPreset::RearLeft), position(MotionPreset::Rear),
         position(MotionPreset::Right)},
        {position(MotionPreset::Front), position(MotionPreset::FrontRight), of_kind(Kind::Empty)},
    };
    for (const auto& slots : cases) {
        json config = {{"keep", true}};
        toolhead_preset_slots_to_config(slots, config);
        INFO(config.dump());
        CHECK(config["keep"] == true);
        const auto back = toolhead_preset_slots_from_config(config);
        for (std::size_t i = 0; i < slots.size(); ++i)
            check_same(back[i], slots[i]);
    }
}

TEST_CASE("toolhead presets: the picker offers Dock tool only where a tool can dock",
          "[toolhead][presets][dock]") {
    const auto count = [](const std::vector<ToolheadPresetSlot>& all, Kind kind) {
        return std::count_if(all.begin(), all.end(),
                             [kind](const ToolheadPresetSlot& s) { return s.kind == kind; });
    };
    const auto with = ToolheadPresetConfigModal::choices(true);
    const auto without = ToolheadPresetConfigModal::choices(false);
    CHECK(count(with, Kind::DockTool) == 1);
    CHECK(count(without, Kind::DockTool) == 0);
    // Plain Park stays on offer either way.
    CHECK(count(with, Kind::Park) == 1);
    CHECK(count(without, Kind::Park) == 1);
    CHECK(with.size() == without.size() + 1);
}
