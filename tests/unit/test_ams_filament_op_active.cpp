// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_filament_op_active.cpp
 * @brief AmsState::is_filament_operation_active(): sensor toasts are held back only while filament
 * is moving past sensors. A sensor change in a stationary step is a real problem.
 */

#include "../lvgl_test_fixture.h"
#include "ams_state.h"
#include "ams_types.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture, "AmsState::is_filament_operation_active",
                 "[ams][toast_suppression]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    struct Row {
        AmsAction action;
        bool moving;
    };
    const Row rows[] = {
        {AmsAction::IDLE, false},     {AmsAction::LOADING, true},   {AmsAction::UNLOADING, true},
        {AmsAction::SELECTING, true}, {AmsAction::HEATING, false},  {AmsAction::FORMING_TIP, false},
        {AmsAction::CUTTING, false},  {AmsAction::PURGING, false},  {AmsAction::ERROR, false},
        {AmsAction::PAUSED, false},   {AmsAction::CHECKING, false}, {AmsAction::RESETTING, false},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.action));
        ams.set_action(row.action);
        CHECK(ams.is_filament_operation_active() == row.moving);
    }
    ams.set_action(AmsAction::IDLE);
}
