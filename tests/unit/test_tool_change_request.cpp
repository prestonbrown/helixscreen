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
using helix::ui::decide_tool_change;
using helix::ui::ToolChangeInputs;
using helix::ui::ToolChangeVerdict;

TEST_CASE("decide_tool_change: the verdict for each state", "[tool_change][decision][paused]") {
    using V = ToolChangeVerdict;
    struct Row {
        const char* name;
        void (*set)(ToolChangeInputs&); ///< what differs from idle with the setting on
        V verdict;
        const char* message = nullptr; ///< the refusal's text, when it is fixed
    };
    const Row rows[] = {
        {"idle, setting on", [](ToolChangeInputs&) {}, V::ConfirmSetting},
        {"idle, setting off", [](ToolChangeInputs& in) { in.confirm_enabled = false; },
         V::Immediate},
        {"error state, setting off",
         [](ToolChangeInputs& in) {
             in.confirm_enabled = false;
             in.backend_action = AmsAction::ERROR;
         },
         V::Immediate},
        // Nothing to refuse, even with every refusal also true.
        {"the mounted tool",
         [](ToolChangeInputs& in) {
             in.already_active = true;
             in.spools_on_bed = true;
             in.lifecycle = PrintState::Printing;
             in.backend_action = AmsAction::LOADING;
         },
         V::AlreadyActive},
        {"spools on the bed",
         [](ToolChangeInputs& in) {
             in.spools_on_bed = true;
             in.confirm_enabled = false;
         },
         V::RefuseSpoolsOnBed, lv_tr(spool_latch_message())},
        {"printing", [](ToolChangeInputs& in) { in.lifecycle = PrintState::Printing; },
         V::RefusePrint},
        {"preparing, setting off, self-homing",
         [](ToolChangeInputs& in) {
             in.lifecycle = PrintState::Preparing;
             in.confirm_enabled = false;
             in.filament_ops_self_home = true;
         },
         V::RefusePrint},
        {"paused", [](ToolChangeInputs& in) { in.lifecycle = PrintState::Paused; },
         V::ConfirmPaused},
        {"paused, setting off",
         [](ToolChangeInputs& in) {
             in.lifecycle = PrintState::Paused;
             in.confirm_enabled = false;
         },
         V::ConfirmPaused},
        {"paused, self-homing",
         [](ToolChangeInputs& in) {
             in.lifecycle = PrintState::Paused;
             in.filament_ops_self_home = true;
         },
         V::RefusePrint, "Can't move filament while the print is paused"},
        {"a firmware routine",
         [](ToolChangeInputs& in) {
             in.firmware_activity = "Calibrating input shaper";
             in.confirm_enabled = false;
         },
         V::RefuseFirmwareBusy, lv_tr("Calibrating input shaper")},
        {"loading", [](ToolChangeInputs& in) { in.backend_action = AmsAction::LOADING; }, V::Busy},
        {"unloading", [](ToolChangeInputs& in) { in.backend_action = AmsAction::UNLOADING; },
         V::Busy},
        {"selecting", [](ToolChangeInputs& in) { in.backend_action = AmsAction::SELECTING; },
         V::Busy},
        {"checking", [](ToolChangeInputs& in) { in.backend_action = AmsAction::CHECKING; },
         V::Busy},
        {"heating, setting off",
         [](ToolChangeInputs& in) {
             in.backend_action = AmsAction::HEATING;
             in.confirm_enabled = false;
         },
         V::Busy},
        {"filament system paused",
         [](ToolChangeInputs& in) { in.backend_action = AmsAction::PAUSED; },
         V::RefuseNeedsAttention, "The filament system needs attention"},
        {"printing outranks busy",
         [](ToolChangeInputs& in) {
             in.backend_action = AmsAction::LOADING;
             in.lifecycle = PrintState::Printing;
         },
         V::RefusePrint},
        {"spools on the bed outrank busy",
         [](ToolChangeInputs& in) {
             in.backend_action = AmsAction::LOADING;
             in.spools_on_bed = true;
         },
         V::RefuseSpoolsOnBed},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ToolChangeInputs in;
        in.lifecycle = PrintState::Idle;
        in.confirm_enabled = true;
        row.set(in);
        const auto d = decide_tool_change(in);
        CHECK(d.verdict == row.verdict);
        const bool sends = row.verdict == V::ConfirmSetting || row.verdict == V::Immediate ||
                           row.verdict == V::ConfirmPaused;
        CHECK(d.dispatches() == sends);
        if (!sends && row.verdict != V::AlreadyActive) {
            CHECK_FALSE(d.refusal.success());
            CHECK_FALSE(d.refusal.user_msg.empty());
        }
        if (row.message) {
            CHECK(d.refusal.user_msg == row.message);
        }
        if (row.verdict == V::RefuseSpoolsOnBed) {
            CHECK(d.refusal.result == AmsResult::WRONG_STATE);
        }
    }
}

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

TEST_CASE_METHOD(OfferFixture, "offer_tool_change: a refusal sends nothing and opens no dialog",
                 "[tool_change][offer][2191]") {
    struct Row {
        const char* name;
        int tool;
        ToolChangeVerdict verdict;
        const char* toast; ///< nullptr for a silent no-op
    };
    const auto busy = ui::busy_refusal().user_msg;
    const Row row = GENERATE_COPY(
        Row{"printing", 1, ToolChangeVerdict::RefusePrint,
            "Cannot run filament operation while printing"},
        Row{"spools on the bed", 1, ToolChangeVerdict::RefuseSpoolsOnBed, ""}, // any toast
        Row{"already mounted", 0, ToolChangeVerdict::AlreadyActive, nullptr},
        Row{"busy filament system", 1, ToolChangeVerdict::Busy, ""});
    INFO(row.name);
    set_confirm(row.verdict != ToolChangeVerdict::Busy);
    REQUIRE(ToolState::instance().active_tool_index() == 0);
    if (row.verdict == ToolChangeVerdict::RefusePrint) {
        test::set_wire_state(state(), PrintJobState::PRINTING);
    }
    state().print_state().set_spool_latch(row.verdict == ToolChangeVerdict::RefuseSpoolsOnBed);
    if (row.verdict == ToolChangeVerdict::Busy) {
        rig.backend->report_action = AmsAction::SELECTING;
    }

    CHECK(offer(row.tool) == row.verdict);
    rig.backend->report_action = AmsAction::IDLE;
    state().print_state().set_spool_latch(false);

    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(ModalStack::instance().stack_empty());
    if (row.toast) {
        CHECK(declines == 1);
        REQUIRE(rig.warnings.size() == 1);
        const std::string want =
            row.verdict == ToolChangeVerdict::Busy ? busy : std::string(row.toast);
        CHECK(rig.warnings[0].find(want) != std::string::npos);
    } else {
        CHECK(rig.warnings.empty());
    }
}

TEST_CASE_METHOD(OfferFixture, "offer_tool_change: paused shows the one paused dialog",
                 "[tool_change][offer][paused]") {
    set_confirm(true);
    test::set_wire_state(state(), PrintJobState::PAUSED);
    CHECK(offer(1) == ToolChangeVerdict::ConfirmPaused);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* message = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(message != nullptr);
    CHECK(std::string(lv_label_get_text(message)).find("The print is paused") != std::string::npos);
    test::answer_top_modal("btn_primary");
    CHECK(rig.backend->change_tool_calls == 1);
    // Exactly one dialog was raised: nothing is left stacked after the answer.
    CHECK(ModalStack::instance().stack_empty());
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
