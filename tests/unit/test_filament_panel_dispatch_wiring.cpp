// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_panel_dispatch_wiring.cpp
 * @brief What FilamentPanel does with a FilamentOpPlan: helix::ui::panel_load_outcome() and
 *        panel_unload_outcome() are execute_load()/execute_unload() from the plan onward.
 *
 * test_filament_op_dispatch.cpp covers the plans; test_filament_panel_op_timeout.cpp drives the
 * dispatch itself on a built panel.
 */

#include "ui_panel_filament.h"

#include "filament_op_dispatch.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::AmsCall;
using helix::ui::FilamentOpPlan;
using helix::ui::FilamentRefusal;
using helix::ui::FilamentTier;
using helix::ui::kExternalSpoolSlot;
using helix::ui::panel_load_outcome;
using helix::ui::panel_unload_outcome;

TEST_CASE("the panel warns, redirects, arms its guard and asks for a manual pull per plan",
          "[filament][dispatch][wiring][bypass]") {
    constexpr auto kBackend = FilamentTier::AmsBackend;
    constexpr auto kRefused = FilamentTier::Refused;
    constexpr auto kAny = FilamentRefusal::None;
    constexpr auto kNothing = FilamentRefusal::NothingLoaded;
    constexpr bool kLoad = false, kUnload = true;
    struct Row {
        const char* name;
        bool unload;
        FilamentTier tier;
        FilamentRefusal refusal;
        AmsCall call;
        int arg;
        bool backend_present; ///< unload only
        int target;           ///< unload only
        bool toast, to_lane_picker, guard, manual_pull;
    };
    const Row rows[] = {
        {"load, no lane", kLoad, kRefused, FilamentRefusal::SelectSlot, AmsCall::None, -1, 1, -1, 1,
         1, 0, 0},
        // Only a hand clears the bypass spool, so there is nothing to pick.
        {"load, bypass spool threaded", kLoad, kRefused, FilamentRefusal::BypassLoaded,
         AmsCall::None, -1, 1, 2, 1, 0, 0, 0},
        // The backend's own error is shown instead of a toast.
        {"load, backend refuses", kLoad, kRefused, FilamentRefusal::BackendRefused, AmsCall::None,
         -1, 1, 2, 0, 0, 0, 0},
        {"load a lane", kLoad, kBackend, kAny, AmsCall::Load, 2, 1, 2, 0, 0, 1, 0},
        {"unload, nothing loaded", kUnload, kRefused, kNothing, AmsCall::None, -1, 1, 2, 1, 0, 0,
         0},
        // A refused op never completes, so it must arm no prompt.
        {"unload, empty bypass", kUnload, kRefused, kNothing, AmsCall::None, -1, 1,
         kExternalSpoolSlot, 1, 0, 0, 0},
        // The lane reels its own filament back.
        {"unload a lane", kUnload, kBackend, kAny, AmsCall::Unload, 3, 1, 3, 0, 0, 1, 0},
        {"unload the bypass spool", kUnload, kBackend, kAny, AmsCall::Unload, kExternalSpoolSlot, 1,
         kExternalSpoolSlot, 0, 0, 1, 1},
        {"unload by macro, no backend", kUnload, FilamentTier::Macro, kAny, AmsCall::None, -1, 0,
         -1, 0, 0, 0, 1},
        {"unload by G-code, no backend", kUnload, FilamentTier::RawGcode, kAny, AmsCall::None, -1,
         0, -1, 0, 0, 0, 1},
    };
    std::set<std::string> messages;
    for (const auto& r : rows) {
        INFO(r.name);
        FilamentOpPlan plan{r.tier, r.refusal, r.call, r.arg};
        if (r.refusal == FilamentRefusal::BackendRefused)
            plan.backend_refusal =
                helix::AmsError(helix::AmsResult::WRONG_STATE, "tech", "user text", "what to do");
        const auto out = r.unload ? panel_unload_outcome(plan, r.backend_present, r.target)
                                  : panel_load_outcome(plan);
        CHECK(out.tier == r.tier);
        CHECK(out.call == r.call);
        if (r.call != AmsCall::None)
            CHECK(out.arg == r.arg);
        CHECK(out.toast.empty() == !r.toast);
        CHECK(out.navigate_to_ams == r.to_lane_picker);
        CHECK(out.guard_armed == r.guard);
        CHECK(out.arm_manual_pull == r.manual_pull);
        if (r.refusal == FilamentRefusal::BackendRefused) {
            CHECK(out.backend_refusal.user_msg == "user text");
            CHECK(out.backend_refusal.suggestion == "what to do");
        }
        if (r.toast)
            messages.insert(out.toast);
    }
    CHECK(messages.size() == 3); // the three refusals each say their own thing
}
