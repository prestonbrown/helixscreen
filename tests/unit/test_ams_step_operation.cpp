// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_step_operation.cpp
 * @brief detect_step_operation(): which step bar an action transition shows
 */

#include "ams_step_operation.h"

#include "../catch_amalgamated.hpp"

using helix::ams_action_is_filament_operation;
using helix::AmsAction;
using helix::detect_step_operation;
using helix::StepOperationType;

TEST_CASE("Step operation: which bar an action transition shows", "[ams-step][step-detect]") {
    constexpr auto kIdle = AmsAction::IDLE;
    constexpr auto kHeating = AmsAction::HEATING;
    constexpr auto kLoading = AmsAction::LOADING;
    constexpr auto kUnloading = AmsAction::UNLOADING;
    constexpr auto kFresh = StepOperationType::LOAD_FRESH;
    constexpr auto kSwap = StepOperationType::LOAD_SWAP;
    constexpr auto kUnload = StepOperationType::UNLOAD;
    struct Row {
        const char* name;
        AmsAction action;
        AmsAction prev;
        StepOperationType current;
        bool external;
        bool loaded;
        bool stand_alone;
        bool recreate;
        StepOperationType shown; // LOAD_FRESH and -1 when nothing is recreated
        int jump;
    };
    const Row rows[] = {
        {"swap starting cold", kHeating, kIdle, kFresh, true, true, false, true, kSwap, -1},
        {"swap starting at the unload", kUnloading, kIdle, kFresh, true, true, false, true, kSwap,
         -1},
        {"load into an empty head", kHeating, kIdle, kFresh, true, false, false, true, kFresh, -1},
        {"LOADING first is a fresh load", kLoading, kIdle, kFresh, true, true, false, true, kFresh,
         -1},
        {"unload", kUnloading, kHeating, kFresh, true, false, false, true, kUnload, -1},
        {"unloading after a cut", kUnloading, AmsAction::CUTTING, kFresh, true, false, false, false,
         kFresh, -1},
        {"unloading after tip forming", kUnloading, AmsAction::FORMING_TIP, kFresh, true, false,
         false, false, kFresh, -1},
        {"unloading inside a swap", kUnloading, kHeating, kSwap, true, false, false, false, kFresh,
         -1},
        {"unload that heats mid-way", kUnloading, kHeating, kUnload, true, true, false, false,
         kFresh, -1},
        // Skips the heat and cut/tip steps already done.
        {"a load turns the unload into a swap", kLoading, kUnloading, kUnload, true, false, false,
         true, kSwap, 2},
        {"loading inside a swap", kLoading, kUnloading, kSwap, true, false, false, false, kFresh,
         -1},
        {"mid-operation step", kHeating, kLoading, kFresh, true, true, false, false, kFresh, -1},
        {"idle", kIdle, kIdle, kFresh, true, true, false, false, kFresh, -1},
        {"our own start", kHeating, kIdle, kFresh, false, true, false, false, kFresh, -1},
        {"our own unload", kUnloading, kHeating, kFresh, false, false, false, false, kFresh, -1},
        {"our own unload then load", kLoading, kUnloading, kUnload, false, false, false, false,
         kFresh, -1},
        // Stand-alone unloads (one toolhead per lane): never the first half of a swap.
        {"stand-alone unload", kUnloading, kIdle, kFresh, true, true, true, true, kUnload, -1},
        {"stand-alone heat is no swap", kHeating, kIdle, kFresh, true, true, true, true, kFresh,
         -1},
        {"stand-alone load after an unload", kLoading, kUnloading, kUnload, true, false, true, true,
         kFresh, -1},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        const auto result =
            detect_step_operation(row.action, row.prev, row.current, row.external, row.loaded,
                                  ams_action_is_filament_operation(row.action), row.stand_alone);
        CHECK(result.should_recreate == row.recreate);
        CHECK(result.op_type == row.shown);
        CHECK(result.jump_to_step == row.jump);
    }
}
