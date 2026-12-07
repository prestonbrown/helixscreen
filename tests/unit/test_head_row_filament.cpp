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
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "tool_heads_model.h"
#include "tool_state.h"

#include <memory>
#include <optional>

#include "../catch_amalgamated.hpp"

using helix::ui::ToolHeadsModel;

namespace {
/// Six lanes on four heads: lanes 0-1 feed head 0, 2-3 head 1, 4 head 2, 5 head 3.
/// Only head 3 senses filament of its own.
class FourHeadMock : public helix::AmsBackendMock {
  public:
    FourHeadMock() : helix::AmsBackendMock(6) {}
    [[nodiscard]] int filament_head_count() const override {
        return 4;
    }
    [[nodiscard]] std::optional<int> head_for_slot(int slot) const override {
        static constexpr int kHeadOf[] = {0, 0, 1, 1, 2, 3};
        return slot >= 0 && slot < 6 ? std::optional<int>(kHeadOf[slot]) : std::nullopt;
    }
    [[nodiscard]] std::optional<bool> head_has_filament(int head) const override {
        return head == 3 ? std::optional<bool>(true) : std::nullopt;
    }
};
} // namespace

// Nothing in the toolhead, no underline: a head shows a color only while it
// holds filament, through its active or seated lane or its own sensor.
TEST_CASE_METHOD(LVGLUITestFixture, "A head shows a color only while it holds filament",
                 "[tool_switcher][heads][filament]") {
    auto mock = std::make_unique<FourHeadMock>();
    REQUIRE(mock->start().success());
    for (int slot : {2, 4, 5}) {
        CAPTURE(slot);
        const helix::SlotInfo lane = mock->get_slot_info(slot);
        REQUIRE(lane.color_rgb != helix::kAmsDefaultSlotColor);
        REQUIRE(lane.status != helix::SlotStatus::EMPTY);
    }
    helix::AmsState::instance().set_backend(std::move(mock));
    state().temperature_state().init_extruders({"extruder", "extruder1", "extruder2", "extruder3"});
    // The backend's own topology lands first; this rig's replaces it.
    helix::ui::UpdateQueue::instance().drain();

    helix::ToolTopology topo;
    topo.tool_count = 6;
    topo.tool_to_slot = {0, 1, 2, 3, 4, 5};
    topo.tool_extruder = {"extruder",  "extruder",  "extruder1",
                          "extruder1", "extruder2", "extruder3"};
    topo.tool_seated = {false, true, false, false, false, false};
    topo.tools_are_lanes = true;
    helix::ToolState::instance().set_ams_topology(topo);
    ToolHeadsModel::instance().attach(state());

    auto& model = ToolHeadsModel::instance();
    REQUIRE(model.head_count() == 4);
    CHECK(model.filament(0).has_color);       // lane 1 seated in it
    CHECK_FALSE(model.filament(1).has_color); // two ready lanes, neither in it
    CHECK_FALSE(model.filament(2).has_color); // its one lane ready, not in it
    CHECK(model.filament(3).has_color);       // its own sensor reads filament

    helix::ToolState::instance().clear_ams_topology();
    helix::AmsState::instance().set_backend(nullptr);
    helix::ui::UpdateQueue::instance().drain();
}
