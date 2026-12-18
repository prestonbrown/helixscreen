// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_lane_pull_out_modal.cpp
 * @brief An unload on a unit whose feeder keeps the strand offers "Remove filament"
 *        once it has finished: a prompt to press the lane's lever and pull the strand
 *        out, done once the lane reads empty.
 */

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_device_operations_overlay.h"
#include "ui_ams_lane_pull_out_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/registered_backend.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::AmsLanePullOutModal;

namespace {

/// A unit whose feeder keeps the strand (or not), with a lane whose presence and
/// working state the test sets.
class GripMock : public AmsBackendMock {
  public:
    using AmsBackendMock::AmsBackendMock;
    bool grips = true;
    SlotStatus status = SlotStatus::AVAILABLE;
    int working_slot = -1;
    bool hidden_operation = false;
    uint32_t alerts = 0;
    AmsAction action = AmsAction::IDLE;
    std::vector<int> loads;
    int ejects = 0;
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        for (AmsUnit& unit : info.units) {
            unit.unload_leaves_strand_gripped = grips;
        }
        info.operation_working_slot = working_slot;
        info.hidden_operation = hidden_operation;
        info.firmware_alert_count = alerts;
        info.action = action;
        // Nothing at the toolhead, so a load of the lane is a plain load.
        info.current_slot = -1;
        info.current_tool = -1;
        info.filament_loaded = false;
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
    [[nodiscard]] bool is_filament_loaded() const override {
        return false;
    }
    [[nodiscard]] int get_current_slot() const override {
        return -1;
    }
    AmsError eject_lane(int /*slot_index*/) override {
        ++ejects;
        return AmsErrorHelper::success();
    }
    AmsError load_filament(int slot_index) override {
        loads.push_back(slot_index);
        return AmsErrorHelper::success();
    }
    /// Its load heats the nozzle itself, as AFC's does, so a load runs at once.
    [[nodiscard]] BackendTraits traits() const override {
        BackendTraits t = AmsBackendMock::traits();
        t.supports_auto_heat_on_load = true;
        return t;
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

TEST_CASE("Lane pull-out: an unload's progress decides the offer", "[ams][pull_out]") {
    using Progress = AmsLanePullOutModal::UnloadProgress;
    AmsSystemInfo info;
    SlotInfo slot;
    slot.status = SlotStatus::AVAILABLE;
    // The unit working this lane: running, whatever came before.
    info.operation_working_slot = 2;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, false, 0) == Progress::Running);
    // Another lane's unload ahead of it in the queue: this one has not started.
    info.operation_working_slot = 1;
    info.hidden_operation = true;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, false, 0) == Progress::NotStarted);
    // The system at rest with nothing queued never reaches this lane: dropped.
    info.operation_working_slot = -1;
    info.hidden_operation = false;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, false, 0) == Progress::Dropped);
    // The lane handed back but the system still busy finishing: still running.
    info.operation_working_slot = -1;
    info.action = AmsAction::UNLOADING;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, true, 0) == Progress::Running);
    info.action = AmsAction::IDLE;
    // Done, the strand still in the slot: offer it.
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, true, 0) == Progress::Finished);
    // A lane whose presence cannot be read still has a strand to offer.
    slot.status = SlotStatus::UNKNOWN;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, true, 0) == Progress::Finished);
    // Already empty, failed, or faulted: nothing to offer.
    slot.status = SlotStatus::EMPTY;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, true, 0) == Progress::Dropped);
    slot.status = SlotStatus::AVAILABLE;
    info.action = AmsAction::ERROR;
    CHECK(AmsLanePullOutModal::unload_progress(info, slot, 2, true, 0) == Progress::Dropped);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Lane pull-out: the offer waits for the unload to finish",
                 "[ams][pull_out][dispatch]") {
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<GripMock> mock(4);
    land_backend_update();
    std::vector<std::string> toasts;
    ui::set_test_toast_hook(
        [&toasts](ToastSeverity, const std::string& msg, uint32_t) { toasts.push_back(msg); });
    std::vector<int> loaded_back;
    const auto eject = [&] {
        REQUIRE(
            ui::ams_dispatch_backend_action(ui::AmsContextMenu::MenuAction::EJECT, 1, nullptr,
                                            [&loaded_back](int s) { loaded_back.push_back(s); }));
    };

    SECTION("nothing while it runs, then once when it ends with the strand in the slot") {
        mock->working_slot = 1;
        eject();
        CHECK(mock->ejects == 1);
        land_backend_update();
        CHECK(toasts.empty());
        // The lane handed back while the firmware still reports the operation.
        mock->working_slot = -1;
        mock->action = AmsAction::UNLOADING;
        land_backend_update();
        CHECK(toasts.empty());
        mock->action = AmsAction::IDLE;
        land_backend_update();
        REQUIRE(toasts.size() == 1);
        // Later syncs do not repeat it.
        land_backend_update();
        CHECK(toasts.size() == 1);
        // Its action opens the prompt, whose Load It Back loads the lane unloaded.
        REQUIRE(ui::fire_last_toast_action());
        ui::UpdateQueue::instance().drain();
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        REQUIRE(lv_obj_find_by_name(dialog, "btn_secondary") != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_secondary"), LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        CHECK(loaded_back == std::vector<int>{1});
    }

    SECTION("queued behind another lane: nothing until this lane has run") {
        mock->working_slot = 0;
        mock->hidden_operation = true;
        eject();
        mock->working_slot = -1;
        land_backend_update();
        CHECK(toasts.empty());
        mock->working_slot = 1;
        land_backend_update();
        mock->working_slot = -1;
        mock->hidden_operation = false;
        land_backend_update();
        CHECK(toasts.size() == 1);
    }

    SECTION("a dropped queue ends the watch: a later load of the lane offers nothing") {
        mock->working_slot = 0;
        mock->hidden_operation = true;
        eject();
        // The queue goes (a fault cleared) and the system rests.
        mock->working_slot = -1;
        mock->hidden_operation = false;
        land_backend_update();
        // A load of the lane later runs through it.
        mock->working_slot = 1;
        land_backend_update();
        mock->working_slot = -1;
        land_backend_update();
        CHECK(toasts.empty());
    }

    SECTION("another backend ends the watch") {
        mock->working_slot = 1;
        eject();
        auto other = std::make_unique<GripMock>(4);
        GripMock* next = other.get();
        AmsState::instance().set_backend(std::move(other));
        ui::UpdateQueue::instance().drain();
        next->working_slot = 1;
        land_backend_update();
        next->working_slot = -1;
        land_backend_update();
        CHECK(toasts.empty());
    }

    SECTION("a firmware warning during the unload offers nothing") {
        mock->working_slot = 1;
        eject();
        mock->alerts = 1;
        mock->working_slot = -1;
        land_backend_update();
        CHECK(toasts.empty());
    }

    SECTION("an older toast opens its own lane") {
        for (const int lane : {1, 2}) {
            mock->working_slot = lane;
            REQUIRE(ui::ams_dispatch_backend_action(
                ui::AmsContextMenu::MenuAction::EJECT, lane, nullptr,
                [&loaded_back](int s) { loaded_back.push_back(s); }));
            mock->working_slot = -1;
            land_backend_update();
        }
        REQUIRE(toasts.size() == 2);
        REQUIRE(ui::fire_toast_action(0));
        ui::UpdateQueue::instance().drain();
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_secondary"), LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        CHECK(loaded_back == std::vector<int>{1});
    }

    SECTION("an unload the user aborts offers nothing") {
        mock->working_slot = 1;
        eject();
        ui::abort_ams_operation();
        mock->working_slot = -1;
        land_backend_update();
        CHECK(std::none_of(toasts.begin(), toasts.end(), [](const std::string& t) {
            return t.find("until you remove it") != std::string::npos;
        }));
    }

    SECTION("a failed unload offers nothing") {
        mock->working_slot = 1;
        eject();
        mock->working_slot = -1;
        mock->action = AmsAction::ERROR;
        land_backend_update();
        CHECK(toasts.empty());
    }

    SECTION("a slot that already reads empty offers nothing") {
        mock->working_slot = 1;
        eject();
        mock->working_slot = -1;
        mock->status = SlotStatus::EMPTY;
        land_backend_update();
        CHECK(toasts.empty());
    }

    SECTION("a unit whose unload lets the strand go offers nothing") {
        mock->grips = false;
        mock->working_slot = 1;
        eject();
        mock->working_slot = -1;
        land_backend_update();
        CHECK(mock->ejects == 1);
        CHECK(toasts.empty());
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
    land_backend_update();

    std::vector<int> loaded_back;
    AmsLanePullOutModal modal(1, [&loaded_back](int slot) { loaded_back.push_back(slot); });
    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();
    lv_obj_t* dialog = modal.dialog();
    REQUIRE(dialog != nullptr);

    // The strand waits to be pulled, and can be loaded again.
    CHECK(shown(dialog, "pill_filament"));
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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Lane pull-out: Load It Back loads with no sidebar left to route it",
                 "[ams][pull_out][dispatch]") {
    AmsState::instance().init_subjects(true);
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    test::RegisteredBackend<GripMock> mock(4);
    land_backend_update();
    ui::set_test_toast_hook([](ToastSeverity, const std::string&, uint32_t) {});

    // A panel whose sidebar is gone (the AMS panel closed and dropped its tree).
    ui::SlotMenuHost host;
    host.parent_screen = test_screen();
    host.sidebar = [] { return static_cast<ui::AmsOperationSidebar*>(nullptr); };
    ui::AmsContextMenu menu;
    ui::open_slot_context_menu(menu, host, 1, test_screen());
    mock->working_slot = 1;
    lv_obj_t* unload = lv_obj_find_by_name(test_screen(), "btn_unload");
    REQUIRE(unload != nullptr);
    lv_obj_send_event(unload, LV_EVENT_CLICKED, nullptr);
    ui::UpdateQueue::instance().drain();
    REQUIRE(mock->ejects == 1);
    mock->working_slot = -1;
    land_backend_update();

    REQUIRE(ui::fire_last_toast_action());
    ui::UpdateQueue::instance().drain();
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_secondary"), LV_EVENT_CLICKED, nullptr);
    ui::UpdateQueue::instance().drain();
    CHECK(mock->loads == std::vector<int>{1});

    ui::set_test_toast_hook(nullptr);
    if (lv_obj_t* top = Modal::get_top()) {
        Modal::hide(top);
    }
    ui::UpdateQueue::instance().drain();
}
