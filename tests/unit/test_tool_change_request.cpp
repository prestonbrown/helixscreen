// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_change_request.cpp
 * @brief The one decision every tool-change surface asks, and the dispatch
 *        that carries it out.
 */

#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "spool_latch_gate.h"
#include "tool_change_request.h"
#include "tool_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::ToolChangeVerdict;

// offer_tool_change(): the dispatch every surface shares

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

} // namespace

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
        rig.backend->report_action = AmsAction::PAUSED;
        toast = "The filament system needs attention";
    } else {
        rig.backend->report_action = AmsAction::LOADING;
        toast = ui::busy_refusal().user_msg;
    }
    test::answer_top_modal("btn_primary");
    rig.backend->report_action = AmsAction::IDLE;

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
