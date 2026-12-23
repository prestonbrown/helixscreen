// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_op_dispatch.cpp
 * @brief Which tier runs a Load or Unload (filament system, macro, raw G-code), and with what,
 *        for every surface that dispatches one.
 */

#include "ams_types.h"
#include "filament_op_dispatch.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsSystemInfo;
using helix::AmsUnit;
using helix::SlotInfo;

using helix::ui::AmsCall;
using helix::ui::BackendCaps;
using helix::ui::kExternalSpoolSlot;
using helix::ui::plan_load;
using helix::ui::unload_needs_manual_pull;

namespace {

/// One unit with `slot_count` slots; slot i maps to tool i unless remapped.
AmsSystemInfo make_sys(int slot_count, int current_slot, std::vector<int> mapped_tools = {}) {
    AmsSystemInfo sys;
    AmsUnit unit;
    unit.slot_count = slot_count;
    for (int i = 0; i < slot_count; ++i) {
        SlotInfo slot;
        slot.mapped_tool =
            (i < static_cast<int>(mapped_tools.size())) ? mapped_tools[static_cast<size_t>(i)] : i;
        unit.slots.push_back(slot);
    }
    sys.units.push_back(std::move(unit));
    sys.total_slots = slot_count;
    sys.current_slot = current_slot;
    return sys;
}

/// A backend that wants a slot and has nothing seated.
BackendCaps fresh_ams() {
    return {/*present=*/true, /*requires_slot_selection_for_load=*/true,
            /*needs_unload_before_load=*/false, /*is_tool_changer=*/false};
}

} // namespace

TEST_CASE("load_is_swap: a backend's own swap shows a swap's steps", "[filament][dispatch][swap]") {
    using helix::ui::load_is_swap;
    BackendCaps swaps = fresh_ams();
    swaps.needs_unload_before_load = true;
    swaps.load_swaps_seated_lane = true;
    AmsSystemInfo seated = make_sys(4, /*current_slot=*/0, /*mapped_tools=*/{0, 1, 2, 3});
    seated.filament_loaded = true;
    AmsSystemInfo empty_head = seated;
    empty_head.filament_loaded = false;

    const auto load = plan_load(seated, swaps, 1, true, false);
    REQUIRE(load.ams_call == AmsCall::Load);
    CHECK(load_is_swap(load, seated, swaps, 1));
    CHECK_FALSE(load_is_swap(load, empty_head, swaps, 1));
    CHECK_FALSE(load_is_swap(load, seated, swaps, 0)); // the seated lane itself

    BackendCaps by_tool = swaps;
    by_tool.load_swaps_seated_lane = false;
    CHECK(load_is_swap(plan_load(seated, by_tool, 1, true, false), seated, by_tool, 1));
}

// An AMS lane unload reels back into its lane; the bypass spool and a printer with no backend
// leave filament for the user to pull.
TEST_CASE("unload_needs_manual_pull: only unloads with no lane to retract into",
          "[filament][dispatch][bypass]") {
    // An AMS lane unload reels the filament back into its own lane; prompting
    // the user to pull it would be noise. The bypass spool and a backend-less
    // printer both leave it dangling out of the toolhead.
    CHECK(unload_needs_manual_pull(/*backend_present=*/true, kExternalSpoolSlot));
    CHECK(unload_needs_manual_pull(/*backend_present=*/false, /*target_slot=*/0));
    CHECK(unload_needs_manual_pull(/*backend_present=*/false, kExternalSpoolSlot));
    CHECK_FALSE(unload_needs_manual_pull(/*backend_present=*/true, /*target_slot=*/0));
    CHECK_FALSE(unload_needs_manual_pull(/*backend_present=*/true, /*target_slot=*/3));
}
