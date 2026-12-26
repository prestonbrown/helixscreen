// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "../test_helpers/tool_switcher_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_tool_park.h"
#include "core/update_queue.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "tool_change_request.h"
#include "tool_state.h"
#include "toolchanger_addon.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::ToolChangeVerdict;
using json = nlohmann::json;

namespace {

struct OfferFixture : public LVGLUITestFixture {
    OfferFixture() {
        test::set_wire_state(state(), PrintJobState::STANDBY);
    }

    void set_confirm(bool on) {
        SafetySettingsManager::instance().set_tool_change_require_confirmation(on);
    }

    ToolChangeVerdict offer(int tool) {
        ui::ToolChangeHooks hooks;
        hooks.on_success = [this] { ++successes; };
        hooks.on_failed = [this] { ++failures; };
        hooks.on_declined = [this] { ++declines; };
        hooks.resolve_api = [this]() -> IMoonrakerAPI* {
            ++api_lookups;
            return nullptr;
        };
        return ui::offer_tool_change(state(), tool, std::move(hooks));
    }

    ToolChangerRig rig{3};
    int api_lookups = 0;
    int successes = 0;
    int failures = 0;
    int declines = 0;
};

/// Real U1 backend with its gcode captured. api_ stays null, so the print gate
/// passes (unknown print state is not blocked) and only the command is asserted.
class ParkingSnapmaker : public AmsBackendSnapmaker {
  public:
    ParkingSnapmaker() : AmsBackendSnapmaker(nullptr, nullptr) {
        running_.store(true);
    }

    std::vector<std::string> sent;

    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> /*on_complete*/,
                           helix::SharedCallback<void(const MoonrakerError&)> /*on_error*/,
                           bool /*silent*/) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }

    void mount(int tool) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.current_tool = tool;
    }
};

/// Real klipper-toolchanger backend with its gcode captured and acked at once.
class ParkingToolChanger : public AmsBackendToolChanger {
  public:
    explicit ParkingToolChanger(int tool_count) : AmsBackendToolChanger(nullptr, nullptr) {
        std::vector<std::string> names;
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
        running_ = true;
    }

    ~ParkingToolChanger() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    std::vector<std::string> sent;

    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        sent.push_back(gcode);
        if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }
    // A dispatch that unwinds on a rejection sends through this form.
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> /*on_error*/,
                           bool /*silent*/) override {
        return execute_gcode(gcode, std::move(on_complete));
    }

    void mount(int tool) {
        handle_status_update(
            json{{"method", "notify_status_update"},
                 {"params",
                  json::array({json{{"toolchanger", {{"status", "ready"}, {"tool_number", tool}}}},
                               0.0})}});
    }
};

/// Park with @p tool mounted sends @p command; with none mounted it sends nothing.
template <typename Backend> void check_park(Backend& backend, int tool, const char* command) {
    CHECK(backend.supports_tool_park());
    backend.mount(tool);
    CHECK(backend.park_active_tool().success());
    CHECK(backend.sent == std::vector<std::string>{command});

    backend.sent.clear();
    backend.mount(-1);
    CHECK(backend.park_active_tool().result == AmsResult::WRONG_STATE);
    CHECK(backend.sent.empty());
}

struct ToolSwitcherGateFixture : public LVGLTestFixture {
    ToolSwitcherGateFixture() {
        printer_state.init_subjects(false);
    }

    void set_print_state(helix::PrintJobState s) {
        helix::test::set_wire_state(printer_state, s);
    }

    helix::PrinterState printer_state;
    ToolChangerRig rig{3};
    GateBackend* backend = rig.backend;
    std::vector<std::string>& warnings = rig.warnings;
    std::vector<std::string>& errors = rig.errors;
};

struct ToolSwitcherConfirmFixture : public LVGLUITestFixture {
    ToolSwitcherConfirmFixture() {
        helix::test::set_wire_state(state(), helix::PrintJobState::STANDBY);
    }
    ToolChangerRig rig{3};
};

} // namespace

// The one decision every tool-change surface asks, and the dispatch
// that carries it out.

// offer_tool_change(): the dispatch every surface shares

TEST_CASE_METHOD(OfferFixture,
                 "offer_tool_change: only a firmware routine that moves the machine refuses",
                 "[tool_change][offer]") {
    set_confirm(false);
    state().print_state().set_firmware_activity("Calibrating input shaper", true);
    CHECK(offer(1) == ToolChangeVerdict::RefuseFirmwareBusy);
    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(declines == 1);

    state().print_state().set_firmware_activity("Adjusting bed screws", false);
    CHECK(offer(1) == ToolChangeVerdict::Immediate);
    CHECK(rig.backend->change_tool_calls == 1);
    state().print_state().set_firmware_activity(nullptr, false);
}

TEST_CASE_METHOD(OfferFixture, "offer_tool_change: setting on asks, naming the tool",
                 "[tool_change][offer]") {
    set_confirm(true);
    CHECK(offer(1) == ToolChangeVerdict::ConfirmSetting);
    CHECK(rig.backend->change_tool_calls == 0);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* message = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(message != nullptr);
    CHECK(std::string(lv_label_get_text(message)).find("Tool 2 (T1)") != std::string::npos);
    // The API is looked up when the change is sent, not when the dialog is raised.
    CHECK(api_lookups == 0);

    SECTION("confirming changes tool") {
        test::answer_top_modal("btn_primary");
        CHECK(rig.backend->change_tool_calls == 1);
        CHECK(rig.backend->last_tool == 1);
        CHECK(api_lookups == 1);
        CHECK(successes == 1);
        // Answered: closing the dialog afterwards reports no decline.
        process_lvgl(500);
        CHECK(declines == 0);
    }
    SECTION("cancelling changes nothing and reports the decline") {
        test::answer_top_modal("btn_secondary");
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(declines == 1);
    }
    SECTION("a backdrop dismissal reports the decline too") {
        test::dismiss_top_modal();
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(declines == 1);
    }
    SECTION("a close no button or dismissal answers reports the decline too") {
        Modal::hide(ModalStack::instance().top_dialog());
        process_lvgl(500);
        ui::UpdateQueue::instance().drain();
        REQUIRE(ModalStack::instance().stack_empty());
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(declines == 1);
    }
}

TEST_CASE_METHOD(OfferFixture, "offer_tool_change: a failed change toasts and reports it",
                 "[tool_change][offer]") {
    set_confirm(false);
    rig.backend->tool_change_should_fail = true;
    offer(2);
    CHECK(rig.backend->change_tool_calls == 1);
    CHECK(failures == 1);
    REQUIRE(rig.errors.size() == 1);
    CHECK(rig.errors[0].find("Tool change did not complete") != std::string::npos);
}

TEST_CASE_METHOD(OfferFixture,
                 "offer_tool_change: what changed while the dialog was open refuses the change",
                 "[tool_change][offer][recheck]") {
    enum class Changed { PrintStarted, SystemPaused, SystemBusy };
    const auto changed =
        GENERATE(Changed::PrintStarted, Changed::SystemPaused, Changed::SystemBusy);
    CAPTURE(static_cast<int>(changed));
    set_confirm(true);
    REQUIRE(offer(1) == ToolChangeVerdict::ConfirmSetting);

    std::string toast = "Cannot run filament operation while printing";
    if (changed == Changed::PrintStarted) {
        test::set_wire_state(state(), PrintJobState::PRINTING);
    } else if (changed == Changed::SystemPaused) {
        rig.backend->report_action(AmsAction::PAUSED);
        toast = "The filament system needs attention";
    } else {
        rig.backend->report_action(AmsAction::LOADING);
        toast = ui::busy_refusal().user_msg;
    }
    test::answer_top_modal("btn_primary");
    rig.backend->report_action(AmsAction::IDLE);

    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(successes == 0);
    CHECK(declines == 1);
    REQUIRE(rig.warnings.size() == 1);
    CHECK(rig.warnings[0].find(toast) != std::string::npos);
}

TEST_CASE_METHOD(OfferFixture,
                 "offer_tool_change: a print paused while the dialog is open asks again with the "
                 "paused warning",
                 "[tool_change][offer][recheck][paused]") {
    set_confirm(true);
    REQUIRE(offer(1) == ToolChangeVerdict::ConfirmSetting);
    test::set_wire_state(state(), PrintJobState::PAUSED);
    test::answer_top_modal("btn_primary");
    process_lvgl(500);
    ui::UpdateQueue::instance().drain();
    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(declines == 0);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* message = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(message != nullptr);
    CHECK(std::string(lv_label_get_text(message)).find("The print is paused") != std::string::npos);

    SECTION("confirming the paused warning changes tool") {
        test::answer_top_modal("btn_primary");
        CHECK(rig.backend->change_tool_calls == 1);
        CHECK(successes == 1);
        CHECK(declines == 0);
    }
    SECTION("cancelling it reports the decline once") {
        test::answer_top_modal("btn_secondary");
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(declines == 1);
    }
}

// Docking the mounted tool is a backend capability (prestonbrown/helixscreen#1784).
//
// The U1 calls it "Detach Toolhead" and sends PARK_EXTRUDER; klipper-toolchanger
// unmounts with UNSELECT_TOOL. Everything else answers unsupported, and the
// home tool switcher offers Park only where the backend says it can.

TEST_CASE("each firmware parks a mounted tool with its own command",
          "[ams][snapmaker][toolchanger][1784]") {
    HelixTestFixture fixture;
    ParkingSnapmaker u1;
    check_park(u1, 2, "PARK_EXTRUDER");
    // The unmount Unload sends, naming no tool: whatever is on the carriage goes back.
    ParkingToolChanger changer(4);
    check_park(changer, 1, "UNSELECT_TOOL");
}

// The home-panel tool switcher answers to the same print gate as every
// other filament surface, and never refuses in silence.
//
// Two defects are pinned here.
//
// 1. handle_tool_selected() showed a "Tool Change During Print" confirmation
//    while PRINTING and dispatched on confirm — but every AmsSubscriptionBackend
//    refuses PRINTING unconditionally. The user was warned, consented, tapped
//    Change Tool, and the pill did not move. The UI must not offer what the
//    backend will refuse; the gate is helix::ui::print_blocks_filament_op(), the
//    same predicate the filament panel, the AMS sidebar and the AMS context menu
//    already use, NOT a tool-change policy of its own.
//
// 2. Both request_tool_change() call sites passed no on_error, so a refusal that
//    DID reach the backend vanished: no toast, no log on that branch. The only
//    trace was the backend's own warning inside refuse_if_printing().
//
// PAUSED stays permitted on every backend that does not self-home — that is the
// runout / colour-change recovery workflow, and greying it would make the
// backend relaxation invisible (see test_ams_paused_filament_ops.cpp).

// The greying has to track the print state LIVE
//
// PanelWidget instances are recycled across home-panel rebuilds, so the gate is
// published from attach() (via the print-state observer) and from every size
// change. Registering the observer only in on_size_changed() would leave a
// reused instance correct on first build and stale forever after.

TEST_CASE_METHOD(ToolSwitcherGateFixture,
                 "the published gate follows the print state as it changes",
                 "[ams][tool-switcher][safety]") {
    lv_obj_t* host = lv_obj_create(lv_screen_active());
    ToolSwitcherWidget widget("tool_switcher", printer_state);
    widget.attach(host, lv_screen_active());

    lv_subject_t* blocked = lv_xml_get_subject(nullptr, "tool_switcher_change_blocked");
    REQUIRE(blocked != nullptr);

    // observe<int>() defers through the UpdateQueue, so the gate lands on
    // the next tick — drain before asserting.
    auto tick = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    set_print_state(helix::PrintJobState::PRINTING);
    tick();
    CHECK(lv_subject_get_int(blocked) == 1);

    // PAUSED on a backend that does not self-home is the recovery workflow —
    // blocking it there would hide the backend relaxation entirely.
    set_print_state(helix::PrintJobState::PAUSED);
    tick();
    CHECK(lv_subject_get_int(blocked) == 0);

    set_print_state(helix::PrintJobState::PRINTING);
    tick();
    REQUIRE(lv_subject_get_int(blocked) == 1);
    set_print_state(helix::PrintJobState::STANDBY);
    tick();
    CHECK(lv_subject_get_int(blocked) == 0);

    widget.detach();
    lv_obj_delete(host);
}

// A sheet left open when a print starts (prestonbrown/helixscreen#1784)
//
// The sheet is raised while the machine is free, so nothing about it was
// refused when it opened. A print that starts while it is up must still refuse
// whatever it offers, through the same refusals as every other tap.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a sheet left open when a print starts refuses the head and Park it offers",
                 "[ams][tool-switcher][tool_switcher][1784]") {
    ToolChangerRig rig(3);
    helix::test::set_wire_state(state(), helix::PrintJobState::STANDBY);
    PanelWidgetHarness<ToolSwitcherWidget> h(test_screen(), "tool_switcher", state());
    process_lvgl(30);
    h.resize(2, 2, 160, 60);
    process_lvgl(30);

    lv_obj_send_event(h.child("tool_switcher_face"), LV_EVENT_CLICKED, nullptr);
    REQUIRE(h.widget().has_overlay_open());
    lv_obj_t* list = ToolSwitcherTestAccess::picker_list(h.widget());
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 3);
    lv_obj_t* head_row = lv_obj_get_child(list, 1);
    lv_obj_t* park_row = lv_obj_find_by_name(lv_obj_get_parent(list), "tool_park_btn");
    REQUIRE(head_row != nullptr);
    REQUIRE(park_row != nullptr);

    helix::test::set_wire_state(state(), helix::PrintJobState::PRINTING);
    process_lvgl(30);
    REQUIRE(h.widget().has_overlay_open());

    SECTION("a head row") {
        lv_obj_send_event(head_row, LV_EVENT_CLICKED, nullptr);
        CHECK(rig.backend->change_tool_calls == 0);
        REQUIRE(rig.warnings.size() == 1);
        CHECK(rig.warnings[0].find("Cannot run filament operation while printing") !=
              std::string::npos);
    }
    SECTION("the Park row") {
        lv_obj_send_event(park_row, LV_EVENT_CLICKED, nullptr);
        CHECK(rig.backend->park_calls == 0);
        REQUIRE(rig.warnings.size() == 1);
        CHECK(rig.warnings[0].find("Cannot park while a print is active") != std::string::npos);
    }
    CHECK_FALSE(h.widget().has_overlay_open());
}

// Confirm tool changes

TEST_CASE_METHOD(ToolSwitcherConfirmFixture, "with Confirm tool changes on, a head tap asks first",
                 "[ams][tool-switcher][tool-change][confirm]") {
    SafetySettingsManager::instance().set_tool_change_require_confirmation(true);
    ToolSwitcherWidget widget("tool_switcher", state());
    ToolSwitcherTestAccess::select_tool(widget, 1);

    CHECK(rig.backend->change_tool_calls == 0);
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);

    SECTION("confirming changes tool") {
        helix::test::answer_top_modal("btn_primary");
        CHECK(rig.backend->change_tool_calls == 1);
        CHECK(rig.backend->last_tool == 1);
    }
    SECTION("cancelling changes nothing") {
        helix::test::answer_top_modal("btn_secondary");
        CHECK(rig.backend->change_tool_calls == 0);
    }
}
