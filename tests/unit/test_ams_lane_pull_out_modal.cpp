// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_lane_pull_out_modal.cpp
 * @brief An unload on a unit whose feeder keeps the strand offers "Remove filament":
 *        a prompt to press the lane's lever and pull the strand out, done once the
 *        lane reads empty.
 */

#include "ui_ams_detail.h"
#include "ui_ams_lane_pull_out_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/registered_backend.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::AmsLanePullOutModal;
using Stage = AmsLanePullOutModal::Stage;

namespace {

/// A unit whose feeder keeps the strand (or not), with a lane whose presence and
/// working state the test sets.
class GripMock : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    bool grips = true;
    SlotStatus status = SlotStatus::AVAILABLE;
    int working_slot = -1;
    int ejects = 0;
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        for (AmsUnit& unit : info.units) {
            unit.unload_leaves_strand_gripped = grips;
        }
        info.operation_working_slot = working_slot;
        return info;
    }
    [[nodiscard]] SlotInfo get_slot_info(int slot_index) const override {
        SlotInfo info = AmsBackendMock::get_slot_info(slot_index);
        info.status = status;
        return info;
    }
    [[nodiscard]] bool supports_lane_eject() const override {
        return true;
    }
    AmsError eject_lane(int /*slot_index*/) override {
        ++ejects;
        return AmsErrorHelper::success();
    }
};

void land_backend_update() {
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_data_revision();
    ui::UpdateQueue::instance().drain();
}

bool disabled(lv_obj_t* root, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(root, name);
    REQUIRE(obj != nullptr);
    return lv_obj_has_state(obj, LV_STATE_DISABLED);
}

bool shown(lv_obj_t* root, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(root, name);
    REQUIRE(obj != nullptr);
    return !lv_obj_is_hidden(obj);
}

} // namespace

TEST_CASE("Lane pull-out: the stage follows the unit and the lane", "[ams][pull_out]") {
    AmsSystemInfo info;
    SlotInfo slot;
    slot.status = SlotStatus::AVAILABLE;
    CHECK(AmsLanePullOutModal::stage_for(info, slot, 2) == Stage::Pull);
    // The unit still winding this lane back: wait.
    info.operation_working_slot = 2;
    CHECK(AmsLanePullOutModal::stage_for(info, slot, 2) == Stage::Unloading);
    // Another lane's work is not this lane's.
    CHECK(AmsLanePullOutModal::stage_for(info, slot, 1) == Stage::Pull);
    // A lane that reads empty is done, whatever else is running.
    slot.status = SlotStatus::EMPTY;
    CHECK(AmsLanePullOutModal::stage_for(info, slot, 2) == Stage::Empty);
    // A lane whose presence cannot be read is not called empty.
    slot.status = SlotStatus::UNKNOWN;
    info.operation_working_slot = -1;
    CHECK(AmsLanePullOutModal::stage_for(info, slot, 2) == Stage::Pull);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lane pull-out: an eject offers it only where the unit grips",
                 "[ams][pull_out][dispatch]") {
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<GripMock> mock(4);
    land_backend_update();
    std::vector<std::string> toasts;
    ui::set_test_toast_hook(
        [&toasts](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });

    SECTION("a unit that keeps the strand: the toast's action opens the prompt") {
        std::vector<int> loaded_back;
        REQUIRE(
            ui::ams_dispatch_backend_action(ui::AmsContextMenu::MenuAction::EJECT, 1, nullptr,
                                            [&loaded_back](int s) { loaded_back.push_back(s); }));
        CHECK(mock->ejects == 1);
        REQUIRE(toasts.size() == 1);
        REQUIRE(ui::fire_last_toast_action());
        ui::UpdateQueue::instance().drain();
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        CHECK(lv_obj_find_by_name(dialog, "pill_filament") != nullptr);
        // Load It Back reaches the lane menu's Load for the lane that was unloaded.
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_secondary"), LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        CHECK(loaded_back == std::vector<int>{1});
    }

    SECTION("a unit whose unload lets the strand go offers nothing") {
        mock->grips = false;
        REQUIRE(ui::ams_dispatch_backend_action(ui::AmsContextMenu::MenuAction::EJECT, 1, nullptr));
        CHECK(mock->ejects == 1);
        CHECK(toasts.empty());
        CHECK_FALSE(ui::fire_last_toast_action());
    }

    ui::set_test_toast_hook(nullptr);
    if (lv_obj_t* top = Modal::get_top()) {
        Modal::hide(top);
    }
    ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lane pull-out prompt follows the lane while open",
                 "[ams][pull_out][modals]") {
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<GripMock> mock(4);
    mock->working_slot = 1;
    land_backend_update();

    std::vector<int> loaded_back;
    AmsLanePullOutModal modal(1, [&loaded_back](int slot) { loaded_back.push_back(slot); });
    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();
    lv_obj_t* dialog = modal.dialog();
    REQUIRE(dialog != nullptr);

    // The unit is still winding the lane back: nothing to pull or load yet.
    CHECK(shown(dialog, "pill_unloading"));
    CHECK(disabled(dialog, "btn_primary"));
    CHECK(disabled(dialog, "btn_secondary"));

    // Back in staging: the strand waits to be pulled, and can be loaded again.
    mock->working_slot = -1;
    land_backend_update();
    CHECK(shown(dialog, "pill_filament"));
    CHECK_FALSE(shown(dialog, "pill_unloading"));
    CHECK(disabled(dialog, "btn_primary"));
    CHECK_FALSE(disabled(dialog, "btn_secondary"));

    // Pulled out: Done enables, Load It Back withdraws.
    mock->status = SlotStatus::EMPTY;
    land_backend_update();
    CHECK(shown(dialog, "pill_empty"));
    CHECK_FALSE(shown(dialog, "pill_filament"));
    CHECK_FALSE(disabled(dialog, "btn_primary"));
    CHECK(disabled(dialog, "btn_secondary"));
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    ui::UpdateQueue::instance().drain();
    CHECK(loaded_back.empty());

    modal.hide();
    ui::UpdateQueue::instance().drain();
}
