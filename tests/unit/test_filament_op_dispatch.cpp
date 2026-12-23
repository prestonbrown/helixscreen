// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_types.h"
#include "filament_op_dispatch.h"
#include "filament_op_slot_resolver.h"

#include <optional>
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

// Which slot a filament op acts on, and which op buttons a print or a busy unit greys.

using helix::ui::kActiveHeadSlot;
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
