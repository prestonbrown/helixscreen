// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_panel_toolhead_tap.cpp
 * @brief On a one-head-per-tool path, a head tap mounts that tool and a tube
 *        tap opens the slot menu, never a tool change.
 */

#include "ui_modal.h"
#include "ui_panel_ams.h"

#include "../test_fixtures.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "printer_print_state.h"
#include "safety_settings_manager.h"
#include "tool_change_request.h"
#include "tool_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// AmsPanel: what each tap does

namespace {

struct ToolheadTapFixture : public XMLTestFixture {
    ToolheadTapFixture() {
        test::set_wire_state(state(), PrintJobState::STANDBY);
        ensure_ams_widgets_registered();
        panel = std::make_unique<AmsPanel>(state(), &api());
        panel->init_subjects();
        panel_obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel->setup(panel_obj, test_screen());
        panel->on_activate();
        lv_obj_update_layout(test_screen());
        process_lvgl(50);
        REQUIRE(rig.backend->get_topology() == PathTopology::PARALLEL);
        REQUIRE(ToolState::instance().active_tool_index() == 0);
    }

    ~ToolheadTapFixture() override {
        ModalStack::instance().clear();
        panel->on_deactivate(DeactivateReason::NavigateAway);
        panel->clear_panel_reference();
        lv_obj_delete(panel_obj);
        process_lvgl(10);
        panel.reset();
    }

    void set_confirm(bool on) {
        SafetySettingsManager::instance().set_tool_change_require_confirmation(on);
    }

    ToolChangerRig rig{3};
    std::unique_ptr<AmsPanel> panel;
    lv_obj_t* panel_obj = nullptr;
};

} // namespace

TEST_CASE_METHOD(ToolheadTapFixture, "a tube tap never changes tool, whatever the setting",
                 "[ams][path][toolhead_tap]") {
    for (bool confirm : {false, true}) {
        CAPTURE(confirm);
        set_confirm(confirm);
        AmsPanelTestAccess::tap_lane(*panel, 1);
        CHECK(rig.backend->change_tool_calls == 0);
        CHECK(ModalStack::instance().stack_empty());
        CHECK(AmsPanelTestAccess::context_menu_open(*panel));
    }
}

TEST_CASE_METHOD(ToolheadTapFixture, "the mounted head's tap opens the slot menu",
                 "[ams][path][toolhead_tap]") {
    set_confirm(false);
    AmsPanelTestAccess::tap_toolhead(*panel, 0);
    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(AmsPanelTestAccess::context_menu_open(*panel));
}

TEST_CASE_METHOD(ToolheadTapFixture, "a refused head tap says why and opens and sends nothing",
                 "[ams][path][toolhead_tap]") {
    struct Row {
        const char* name;
        AmsAction action;
        bool printing, spools_on_bed, confirm;
        std::string says;
    };
    const Row row = GENERATE(
        Row{"loading", AmsAction::LOADING, false, false, false, ui::busy_refusal().user_msg},
        Row{"checking", AmsAction::CHECKING, false, false, false, ui::busy_refusal().user_msg},
        Row{"waiting on the user", AmsAction::PAUSED, false, false, false,
            "The filament system needs attention"},
        Row{"printing", AmsAction::IDLE, true, false, true,
            "Cannot run filament operation while printing"},
        Row{"spools on the bed", AmsAction::IDLE, false, true, false, ""});
    CAPTURE(row.name);
    set_confirm(row.confirm);
    rig.backend->report_action = row.action;
    if (row.printing) {
        test::set_wire_state(state(), PrintJobState::PRINTING);
    }
    state().print_state().set_spool_latch(row.spools_on_bed);

    AmsPanelTestAccess::tap_toolhead(*panel, 1);

    CHECK(rig.backend->change_tool_calls == 0);
    CHECK(ModalStack::instance().stack_empty());
    CHECK_FALSE(AmsPanelTestAccess::context_menu_open(*panel));
    REQUIRE(rig.warnings.size() == 1);
    CHECK(rig.warnings[0].find(row.says) != std::string::npos);
    state().print_state().set_spool_latch(false);
}
