// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_head_row_filament.cpp
 * @brief A head's band in the filament panel shows what the head holds.
 *
 * Where several lanes feed one head, the head holds the active or seated lane's
 * filament; with neither it holds nothing, and no lane's color stands for it.
 */

#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "tool_heads_model.h"
#include "tool_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using helix::ui::ToolHeadsModel;

TEST_CASE_METHOD(LVGLUITestFixture, "A head several lanes feed shows no color while it holds none",
                 "[tool_switcher][heads][filament]") {
    auto mock = std::make_unique<helix::AmsBackendMock>(4);
    REQUIRE(mock->start().success());
    const helix::SlotInfo first_of_empty_head = mock->get_slot_info(2);
    REQUIRE(first_of_empty_head.color_rgb != helix::kAmsDefaultSlotColor);
    REQUIRE(first_of_empty_head.status != helix::SlotStatus::EMPTY);
    helix::AmsState::instance().set_backend(std::move(mock));
    state().temperature_state().init_extruders({"extruder", "extruder1"});
    // The backend's own topology lands first; this rig's replaces it.
    helix::ui::UpdateQueue::instance().drain();

    // Lanes 0 and 1 feed extruder, lane 1 seated; lanes 2 and 3 feed extruder1,
    // neither seated.
    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.tool_to_slot = {0, 1, 2, 3};
    topo.tool_extruder = {"extruder", "extruder", "extruder1", "extruder1"};
    topo.tool_seated = {false, true, false, false};
    topo.tools_are_lanes = true;
    helix::ToolState::instance().set_ams_topology(topo);
    ToolHeadsModel::instance().attach(state());

    auto& model = ToolHeadsModel::instance();
    REQUIRE(helix::ToolState::instance().tools().size() == 4);
    REQUIRE(model.head_count() == 2);
    // The head holding a lane keeps its color; the one holding none shows none.
    CHECK(model.filament(0).has_color);
    CHECK_FALSE(model.filament(1).has_color);

    helix::ToolState::instance().clear_ams_topology();
    helix::AmsState::instance().set_backend(nullptr);
    helix::ui::UpdateQueue::instance().drain();
}
