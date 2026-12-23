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
using helix::ui::FilamentRefusal;
using helix::ui::FilamentTier;
using helix::ui::kActiveHeadSlot;
using helix::ui::kExternalSpoolSlot;
using helix::ui::plan_load;
using helix::ui::plan_unload;
using helix::ui::unload_needs_manual_pull;
using helix::ui::unload_target_is_loaded;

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

enum Caps : unsigned {
    kNone = 0,
    kPresent = 1,
    kWantsSlot = 2,
    kSeated = 4,       ///< needs_unload_before_load
    kSelfSwap = 8,     ///< load_swaps_seated_lane
    kBypass = 16,      ///< bypass_active
    kRefuses = 32,     ///< lane_load_refusal
    kUnaccounted = 64, ///< toolhead_unaccounted
    kAms = kPresent | kWantsSlot,
};

BackendCaps caps_of(unsigned flags) {
    BackendCaps c{};
    c.present = flags & kPresent;
    c.requires_slot_selection_for_load = flags & kWantsSlot;
    c.needs_unload_before_load = flags & kSeated;
    c.load_swaps_seated_lane = flags & kSelfSwap;
    c.bypass_active = flags & kBypass;
    c.toolhead_unaccounted = flags & kUnaccounted;
    if (flags & kRefuses)
        c.lane_load_refusal =
            helix::AmsError(helix::AmsResult::WRONG_STATE, "tech", "user text", "what to do");
    return c;
}

/// Whether a macro is configured, and who chose it.
enum class Macro { None, Detected, User };

} // namespace

// Only a macro the USER assigned (Settings > Macro Buttons) outranks a filament system. A
// detected one must not: CFS's QUIT_MATERIAL is incomplete for an external spool.
//
// Under bypass a named lane still goes to the backend, never to the external holder's macro,
// unless the bypass spool is still across the toolhead. A seated machine loads another lane by
// tool change, whose argument is the lane's mapped TOOL number.
TEST_CASE("plan_load picks who loads, and with what", "[filament][dispatch][bypass][swap]") {
    constexpr auto kAny = FilamentRefusal::None;
    constexpr auto kBackend = FilamentTier::AmsBackend;
    constexpr auto kMacro = FilamentTier::Macro;
    constexpr auto kRefused = FilamentTier::Refused;
    struct Row {
        const char* name;
        unsigned caps;
        Macro macro;
        int current_slot;
        bool threaded;
        std::vector<int> mapped_tools;
        int target;
        FilamentTier tier;
        FilamentRefusal refusal;
        AmsCall call;
        int arg; ///< read when call is not None
    };
    const Row rows[] = {
        {"user macro over the backend",
         kAms,
         Macro::User,
         -1,
         false,
         {},
         2,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        {"detected macro, nothing seated",
         kAms,
         Macro::Detected,
         -1,
         false,
         {},
         2,
         kBackend,
         kAny,
         AmsCall::Load,
         2},
        {"no backend, macro",
         kNone,
         Macro::Detected,
         -1,
         false,
         {},
         -1,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        {"no backend, no macro",
         kNone,
         Macro::None,
         -1,
         false,
         {},
         -1,
         FilamentTier::RawGcode,
         kAny,
         AmsCall::None,
         0},
        {"bypass spool reaches the macro",
         kPresent,
         Macro::Detected,
         1,
         false,
         {},
         kExternalSpoolSlot,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        {"backend that never wants a slot",
         kPresent,
         Macro::Detected,
         -1,
         true,
         {},
         1,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        {"named lane under bypass",
         kPresent | kBypass,
         Macro::Detected,
         -1,
         false,
         {},
         1,
         kBackend,
         kAny,
         AmsCall::Load,
         1},
        {"named lane, bypass spool threaded",
         kPresent | kBypass,
         Macro::Detected,
         kExternalSpoolSlot,
         true,
         {},
         1,
         kRefused,
         FilamentRefusal::BypassLoaded,
         AmsCall::None,
         0},
        {"user macro over lane-under-bypass",
         kPresent | kBypass,
         Macro::User,
         -1,
         true,
         {},
         1,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        // The backend's own refusal comes before any tier, and outranks BypassLoaded.
        {"backend refuses",
         kPresent | kBypass | kRefuses,
         Macro::Detected,
         kExternalSpoolSlot,
         false,
         {},
         1,
         kRefused,
         FilamentRefusal::BackendRefused,
         AmsCall::None,
         0},
        {"backend refuses, threaded",
         kPresent | kBypass | kRefuses,
         Macro::Detected,
         kExternalSpoolSlot,
         true,
         {},
         1,
         kRefused,
         FilamentRefusal::BackendRefused,
         AmsCall::None,
         0},
        {"user macro over a refusal",
         kPresent | kBypass | kRefuses,
         Macro::User,
         kExternalSpoolSlot,
         false,
         {},
         1,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        {"a bypass load is not a lane load",
         kPresent | kBypass | kRefuses,
         Macro::Detected,
         kExternalSpoolSlot,
         false,
         {},
         kExternalSpoolSlot,
         kMacro,
         kAny,
         AmsCall::None,
         0},
        {"seated swaps on the mapped tool",
         kAms | kSeated,
         Macro::Detected,
         0,
         false,
         {0, 3, 2, 1},
         1,
         kBackend,
         kAny,
         AmsCall::ChangeTool,
         3},
        // AFC's load is CHANGE_TOOL LANE={n}; its change_tool() only mounts a head (#1824).
        {"load that swaps lanes itself",
         kAms | kSeated | kSelfSwap,
         Macro::Detected,
         0,
         false,
         {0, 3, 2, 1},
         1,
         kBackend,
         kAny,
         AmsCall::Load,
         1},
        // No tool to change to: unloading and stopping there would never load.
        {"seated, lane unmapped",
         kAms | kSeated,
         Macro::Detected,
         0,
         false,
         {0, -1, -1, -1},
         1,
         kBackend,
         kAny,
         AmsCall::Load,
         1},
        {"seated, unknown target",
         kAms | kSeated,
         Macro::Detected,
         0,
         false,
         {},
         9,
         kBackend,
         kAny,
         AmsCall::Load,
         9},
        {"reloading the seated lane",
         kAms | kSeated,
         Macro::Detected,
         2,
         false,
         {},
         2,
         kBackend,
         kAny,
         AmsCall::Load,
         2},
        {"no lane resolved",
         kAms,
         Macro::Detected,
         -1,
         false,
         {},
         -1,
         kRefused,
         FilamentRefusal::SelectSlot,
         AmsCall::None,
         0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsSystemInfo sys = make_sys(4, row.current_slot, row.mapped_tools);
        sys.filament_loaded = row.threaded;
        const auto plan = plan_load(sys, caps_of(row.caps), row.target, row.macro != Macro::None,
                                    row.macro == Macro::User);
        CHECK(plan.tier == row.tier);
        CHECK(plan.refusal == row.refusal);
        CHECK(plan.ams_call == row.call);
        if (row.call != AmsCall::None)
            CHECK(plan.ams_arg == row.arg);
        if (row.refusal == FilamentRefusal::BackendRefused) {
            CHECK(plan.backend_refusal.result == helix::AmsResult::WRONG_STATE);
            CHECK(plan.backend_refusal.user_msg == "user text");
        }
    }
}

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

// Unload stays on a present backend even under bypass: AFC runs the user's unload macro itself,
// so the macro tier would run it twice.
TEST_CASE("plan_unload picks who unloads, and from where",
          "[filament][dispatch][bypass][refusal][1324]") {
    constexpr auto kBackend = FilamentTier::AmsBackend;
    constexpr auto kMacro = FilamentTier::Macro;
    constexpr auto kRefused = FilamentTier::Refused;
    struct Row {
        const char* name;
        unsigned caps;
        Macro macro;
        int target;
        bool loaded;
        FilamentTier tier;
    };
    const Row rows[] = {
        {"user macro over the backend", kAms, Macro::User, 2, true, kMacro},
        {"detected macro does not", kAms, Macro::Detected, 2, true, kBackend},
        {"user macro, no backend", kNone, Macro::User, -1, true, kMacro},
        {"nothing loaded", kAms, Macro::Detected, 2, false, kRefused},
        {"user macro may recover 'empty'", kAms, Macro::User, 2, false, kMacro},
        {"backend keeps it under bypass", kPresent, Macro::Detected, 0, true, kBackend},
        {"no backend, macro", kNone, Macro::Detected, -1, false, kMacro},
        {"no backend, no macro", kNone, Macro::None, -1, false, FilamentTier::RawGcode},
        {"bypass spool", kAms, Macro::Detected, kExternalSpoolSlot, true, kBackend},
        {"bypass, empty toolhead", kAms, Macro::Detected, kExternalSpoolSlot, false, kRefused},
        {"no lane resolved", kAms, Macro::Detected, -1, true, kRefused},
        // Filament no lane claims: -1 lets the backend resolve the channel from firmware.
        {"unaccounted, active head", kAms | kUnaccounted, Macro::Detected, kActiveHeadSlot, true,
         kBackend},
        {"unaccounted, 'Not sure' clear", kAms | kUnaccounted, Macro::Detected,
         helix::kClearToolheadSlot, true, kBackend},
        {"accounted, active head", kAms, Macro::Detected, kActiveHeadSlot, false, kRefused},
        {"accounted, 'Not sure' clear", kAms, Macro::Detected, helix::kClearToolheadSlot, true,
         kRefused},
        {"unaccounted, other negative", kAms | kUnaccounted, Macro::Detected, -4, true, kRefused},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto plan = plan_unload(caps_of(row.caps), row.target, row.loaded,
                                      row.macro != Macro::None, row.macro == Macro::User);
        CHECK(plan.tier == row.tier);
        CHECK(plan.refusal ==
              (row.tier == kRefused ? FilamentRefusal::NothingLoaded : FilamentRefusal::None));
        CHECK(plan.ams_call == (row.tier == kBackend ? AmsCall::Unload : AmsCall::None));
        if (row.tier == kBackend)
            CHECK(plan.ams_arg == row.target);
    }
}

// Bypass reads the toolhead-wide flag: AFC answers the per-slot questions for -2 with "no"
// while filament is at the nozzle. A lane needs any one of its own three (#995, #1199).
TEST_CASE("unload_target_is_loaded answers per target", "[filament][dispatch][bypass][1324]") {
    struct Row {
        int target;
        bool actively, at_head, current, any_loaded, unaccounted;
        bool loaded;
    };
    const Row rows[] = {
        {kExternalSpoolSlot, false, false, true, true, false, true},
        {kExternalSpoolSlot, false, false, true, false, false, false},
        {2, true, false, false, false, false, true},
        {2, false, true, false, false, false, true},
        {2, false, false, true, false, false, true},
        {2, false, false, false, true, false, false},
        {-1, true, true, true, true, false, false},
        {-3, true, true, true, true, false, false},
        {kActiveHeadSlot, false, false, true, false, true, true},
        {kActiveHeadSlot, false, false, true, true, false, false},
        {helix::kClearToolheadSlot, false, false, false, false, true, true},
        {helix::kClearToolheadSlot, true, true, true, true, false, false},
        {-4, true, true, true, true, true, false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.target, r.actively, r.at_head, r.current, r.any_loaded, r.unaccounted);
        CHECK(unload_target_is_loaded(r.target, r.actively, r.at_head, r.current, r.any_loaded,
                                      r.unaccounted) == r.loaded);
    }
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
