// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_op_slot_resolver.cpp
 * @brief Which slot a filament op acts on, and which op buttons a print or a busy unit greys.
 */

#include "filament_op_slot_resolver.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsSystemInfo;
using helix::SlotInfo;
using helix::SlotStatus;

using helix::ui::kActiveHeadSlot;
using helix::ui::kExternalSpoolSlot;
using helix::ui::print_blocks_filament_op;
using helix::ui::resolve_op_button_slot;

// A single extruder behind several lanes takes the loaded lane from current_slot, never from the
// tool number (#1065). The selected tool wins wherever a map or a toolchanger gives it a lane.
TEST_CASE("resolve_op_button_slot picks the lane the buttons act on",
          "[filament][op_slot][bypass][1324]") {
    struct Row {
        const char* name;
        std::vector<int> tool_map;
        int current_slot, selected_tool, tool_count;
        bool unaccounted;
        int slot;
    };
    const std::vector<int> ident = {0, 1, 2, 3};
    const Row rows[] = {
        {"one tool, no map", {}, 1, 0, 1, false, 1},
        {"one tool, map all unmapped", {-1, -1, -1, -1}, 2, 0, 1, false, 2},
        {"one tool, mapped -1 falls through", {-1}, 3, 0, 1, false, 3},
        {"nothing loaded", {}, -1, 0, 1, false, -1},
        // Filament at the toolhead that no lane claims (#1324).
        {"unaccounted, T0", ident, -1, 0, 4, true, kActiveHeadSlot},
        {"unaccounted, T3", ident, -1, 3, 4, true, kActiveHeadSlot},
        {"accounted, T3", ident, -1, 3, 4, false, 3},
        {"bypass outranks unaccounted", ident, kExternalSpoolSlot, 0, 4, true, kExternalSpoolSlot},
        // Bypass is not a lane, so no map entry can describe it.
        {"bypass, one tool", ident, kExternalSpoolSlot, 0, 1, false, kExternalSpoolSlot},
        {"bypass over a remap", {3, 2, 1, 0}, kExternalSpoolSlot, 0, 4, false, kExternalSpoolSlot},
        {"toolchanger, no map", {}, 0, 2, 4, false, 2},
        {"map, one tool", {3, 1, 0}, 1, 0, 1, false, 3},
        {"map, four tools", {3, 1, 0}, 1, 2, 4, false, 0},
        {"selected over the loaded lane", ident, 3, 0, 4, false, 0},
        {"remapped selection", {3, 2, 1, 0}, 1, 0, 4, false, 3},
        // Snapmaker U1: the selected head, even mid-change.
        {"U1, selection differs", ident, 3, 1, 4, false, 1},
        {"U1, stuck current_slot", ident, -1, 3, 4, false, 3},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        AmsSystemInfo sys;
        sys.tool_to_slot_map = r.tool_map;
        sys.current_slot = r.current_slot;
        CHECK(resolve_op_button_slot(sys, r.selected_tool, r.tool_count, r.unaccounted) == r.slot);
    }
}

// The UI disables an operation the backend would refuse: a paused job blocks only a backend whose
// filament macros home themselves (AD5X IFS probes a loadcell nozzle into the part).
TEST_CASE("print_blocks_filament_op: a paused job blocks only backends that home themselves",
          "[filament][op_slot][print_guard]") {
    struct Row {
        PrintState state;
        bool plain, self_homing;
    };
    const Row rows[] = {
        {PrintState::Idle, false, false},     {PrintState::Printing, true, true},
        {PrintState::Preparing, true, true},  {PrintState::Paused, false, true},
        {PrintState::Complete, false, false}, {PrintState::Cancelled, false, false},
        {PrintState::Error, false, false},
    };
    for (const auto& r : rows) {
        CAPTURE(static_cast<int>(r.state));
        CHECK(print_blocks_filament_op(r.state, false) == r.plain);
        CHECK(print_blocks_filament_op(r.state, true) == r.self_homing);
    }
}

// A cold lane op (Eject / Recover) moves no toolhead, so it stays reachable mid-print (#995,
// #1199). Unknown presence leaves Load reachable so the surface can refuse and say why.
TEST_CASE("Load, Unload and Purge gating on each surface",
          "[filament][op_slot][print_guard][op_gating]") {
    using helix::ui::compute_op_button_gating;
    using helix::ui::OpButtonState;
    constexpr auto kIdle = PrintState::Idle;
    constexpr auto kPrinting = PrintState::Printing;
    constexpr auto kPaused = PrintState::Paused;
    constexpr std::optional<bool> kUnknown = std::nullopt;
    enum class Surface { Panel, Sidebar, ExternalSpool };
    constexpr auto kPanel = Surface::Panel;
    constexpr auto kSide = Surface::Sidebar;
    constexpr auto kExt = Surface::ExternalSpool;
    struct Row {
        const char* name;
        Surface surface;
        PrintState print;
        bool self_homes, busy, loaded;
        std::optional<bool> has_filament;     ///< Panel only
        bool unload_available, cold;          ///< Panel only
        bool load_off, unload_off, purge_off; ///< the Sidebar has only Unload
    };
    const Row rows[] = {
        {"empty", kPanel, kIdle, 0, 0, 0, kUnknown, 0, 0, 0, 1, 0},
        {"loaded", kPanel, kIdle, 0, 0, 1, kUnknown, 1, 0, 1, 0, 0},
        {"printing, empty", kPanel, kPrinting, 0, 0, 0, kUnknown, 0, 0, 1, 1, 1},
        {"printing, loaded", kPanel, kPrinting, 0, 0, 1, kUnknown, 1, 0, 1, 1, 1},
        {"paused, empty", kPanel, kPaused, 0, 0, 0, kUnknown, 0, 0, 0, 1, 0},
        {"paused, loaded", kPanel, kPaused, 0, 0, 1, kUnknown, 1, 0, 1, 0, 0},
        {"paused, self-homing", kPanel, kPaused, 1, 0, 1, kUnknown, 1, 0, 1, 1, 1},
        {"busy", kPanel, kIdle, 0, 1, 0, true, 1, 0, 1, 1, 1},
        {"busy outranks a cold op", kPanel, kIdle, 0, 1, 0, true, 1, 1, 1, 1, 1},
        {"lane holds filament", kPanel, kIdle, 0, 0, 0, true, 0, 0, 0, 1, 0},
        {"lane empty", kPanel, kIdle, 0, 0, 0, false, 0, 0, 1, 1, 0},
        {"presence never greys Unload", kPanel, kIdle, 0, 0, 0, false, 1, 0, 1, 0, 0},
        {"Purge ignores the lane", kPanel, kIdle, 0, 0, 1, false, 0, 0, 1, 1, 0},
        {"cold op mid-print", kPanel, kPrinting, 0, 0, 0, kUnknown, 1, 1, 1, 0, 1},
        {"cold op, nothing to do", kPanel, kPrinting, 0, 0, 0, kUnknown, 0, 1, 1, 1, 1},
        {"sidebar, loaded", kSide, kIdle, 0, 0, 1, kUnknown, 0, 0, 0, 0, 0},
        {"sidebar, empty", kSide, kIdle, 0, 0, 0, kUnknown, 0, 0, 0, 1, 0},
        {"sidebar, busy", kSide, kIdle, 0, 1, 1, kUnknown, 0, 0, 0, 1, 0},
        {"sidebar, printing", kSide, kPrinting, 0, 0, 1, kUnknown, 0, 0, 0, 1, 0},
        {"sidebar, paused", kSide, kPaused, 0, 0, 1, kUnknown, 0, 0, 0, 0, 0},
        {"sidebar, paused, self-homing", kSide, kPaused, 1, 0, 1, kUnknown, 0, 0, 0, 1, 0},
        // Nothing reports whether a spool sits on the external holder, so Load stays reachable.
        {"external, nothing seen", kExt, kIdle, 0, 0, 0, kUnknown, 0, 0, 0, 1, 0},
        {"external, strand at the toolhead", kExt, kIdle, 0, 0, 1, kUnknown, 0, 0, 0, 0, 0},
        {"external, printing", kExt, kPrinting, 0, 0, 1, kUnknown, 0, 0, 1, 1, 1},
        {"external, busy", kExt, kIdle, 0, 1, 1, kUnknown, 0, 0, 1, 1, 1},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        OpButtonState s;
        if (r.surface == Surface::Panel) {
            s.slot_is_loaded = r.loaded;
            s.slot_has_filament = r.has_filament;
            s.unload_available = r.unload_available;
            s.unload_is_cold_lane_op = r.cold;
            s.system_busy = r.busy;
            s.print_blocks_op = print_blocks_filament_op(r.print, r.self_homes);
        } else if (r.surface == Surface::Sidebar) {
            s = helix::ui::build_unload_gating_state(r.loaded, r.busy, r.print, r.self_homes);
        } else {
            s = helix::ui::build_external_spool_gating_state(r.loaded, r.busy, r.print,
                                                             r.self_homes);
            CHECK_FALSE(s.slot_has_filament.has_value());
        }
        const auto gating = compute_op_button_gating(s);
        CHECK(gating.unload_disabled == r.unload_off);
        if (r.surface != Surface::Sidebar) {
            CHECK(gating.load_disabled == r.load_off);
            CHECK(gating.purge_disabled == r.purge_off);
        }
    }

    // Where Load is a firmware feed, a loaded head keeps it.
    OpButtonState fed;
    fed.slot_is_loaded = true;
    fed.load_feeds_filament = true;
    CHECK_FALSE(compute_op_button_gating(fed).load_disabled);
}

// Neither button has a backend guard behind it, so this rule is the entire protection (#1523). A
// state-only Reset (CFS error clear, AFC's lane prompt) stays live mid-job, where it is needed.
TEST_CASE("compute_machine_op_gating: Reset greys per backend, Check slots always",
          "[filament][op_slot][print_guard]") {
    struct Row {
        PrintState print;
        bool self_homes, reset_moves_filament;
        bool reset_off, check_off;
    };
    const Row rows[] = {
        {PrintState::Idle, false, false, false, false},
        {PrintState::Idle, false, true, false, false},
        {PrintState::Printing, false, true, true, true},
        {PrintState::Printing, false, false, false, true},
        {PrintState::Preparing, false, true, true, true},
        {PrintState::Paused, false, true, false, false},
        {PrintState::Paused, true, true, true, true},
        {PrintState::Complete, false, true, false, false},
        {PrintState::Cancelled, false, true, false, false},
        {PrintState::Error, false, true, false, false},
    };
    for (const auto& r : rows) {
        CAPTURE(static_cast<int>(r.print), r.self_homes, r.reset_moves_filament);
        const auto g = helix::ui::compute_machine_op_gating(
            print_blocks_filament_op(r.print, r.self_homes), r.reset_moves_filament,
            /*unit_offline=*/false);
        CHECK(g.reset_disabled == r.reset_off);
        CHECK(g.check_gates_disabled == r.check_off);
    }
}

TEST_CASE("slot_presence: UNKNOWN is unanswerable, not empty", "[filament][op_slot][op_gating]") {
    using helix::ui::slot_presence;

    SlotInfo slot;
    slot.status = SlotStatus::UNKNOWN;
    CHECK_FALSE(slot_presence(slot).has_value());

    slot.status = SlotStatus::EMPTY;
    REQUIRE(slot_presence(slot).has_value());
    CHECK_FALSE(*slot_presence(slot));

    for (auto s : {SlotStatus::AVAILABLE, SlotStatus::LOADED, SlotStatus::FROM_BUFFER,
                   SlotStatus::BLOCKED}) {
        slot.status = s;
        REQUIRE(slot_presence(slot).has_value());
        CHECK(*slot_presence(slot));
    }
}

TEST_CASE("Load with no picker: the bypass spool, or a selected gate with nothing loaded",
          "[filament][op_slot][direct_load]") {
    using helix::SlotStatus;
    using helix::ui::resolve_direct_load_slot;
    auto sys_with = [](int current_slot, bool loaded, SlotStatus selected_status) {
        AmsSystemInfo sys;
        helix::AmsUnit unit;
        unit.slot_count = 4;
        for (int i = 0; i < 4; ++i) {
            helix::SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = i;
            slot.status = i == current_slot ? selected_status : SlotStatus::AVAILABLE;
            unit.slots.push_back(slot);
        }
        sys.units.push_back(unit);
        sys.total_slots = 4;
        sys.current_slot = current_slot;
        sys.filament_loaded = loaded;
        return sys;
    };
    const auto avail = SlotStatus::AVAILABLE;

    CHECK(resolve_direct_load_slot(sys_with(-2, false, avail), true, true, false) ==
          helix::ui::kExternalSpoolSlot);
    CHECK(resolve_direct_load_slot(sys_with(2, false, avail), false, true, false) == 2);
    // No selector the user moves: the picker names the assigned lane.
    CHECK_FALSE(resolve_direct_load_slot(sys_with(2, false, avail), false, false, false));
    // Something loaded, no gate selected, an empty gate, several heads: the picker.
    CHECK_FALSE(resolve_direct_load_slot(sys_with(2, true, avail), false, true, false));
    CHECK_FALSE(resolve_direct_load_slot(sys_with(-1, false, avail), false, true, false));
    CHECK_FALSE(
        resolve_direct_load_slot(sys_with(2, false, SlotStatus::EMPTY), false, true, false));
    // A gate nobody has checked: the picker, not a one-tap heat and load.
    CHECK_FALSE(
        resolve_direct_load_slot(sys_with(2, false, SlotStatus::UNKNOWN), false, true, false));
    CHECK(resolve_direct_load_slot(sys_with(2, false, SlotStatus::FROM_BUFFER), false, true,
                                   false) == 2);
    CHECK_FALSE(resolve_direct_load_slot(sys_with(2, false, avail), false, true, true));
}
