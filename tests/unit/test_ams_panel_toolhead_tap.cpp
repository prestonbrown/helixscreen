// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_panel_toolhead_tap.cpp
 * @brief On a one-head-per-tool path, a head tap mounts that tool and a tube
 *        tap opens the slot menu, never a tool change.
 */

#include "ui_filament_path_canvas.h"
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
using helix::ui::parallel_tap_at;
using helix::ui::ParallelTapTarget;

// parallel_tap_at(): pure
//
// Three columns at x = 100, 200, 300, each lane 30 px either side of its x and
// owning everything above sensor_y 250. Each head glyph spans x -12..+12 of
// its column and y 380..430.

TEST_CASE("parallel_tap_at: a head glyph is its toolhead, a tube or spool is its lane",
          "[ams][path][hit_test]") {
    constexpr auto Head = ParallelTapTarget::Toolhead;
    constexpr auto Lane = ParallelTapTarget::Lane;
    constexpr auto None = ParallelTapTarget::None;
    static constexpr int32_t kWide[] = {100, 200, 300};
    static constexpr int32_t kCrowded[] = {100, 131, 162}; // reaches and glyphs overlap
    struct Row {
        const int32_t* xs;
        int32_t half_width, head_top; // head glyph: x +/- half_width, y head_top..430
        int32_t x, y;
        ParallelTapTarget target;
        int slot;
    };
    const Row rows[] = {
        {kWide, 12, 380, 200, 410, Head, 1},
        // The glyph's edges are the head, one pixel out is not.
        {kWide, 12, 380, 200, 380, Head, 1},
        {kWide, 12, 380, 200, 430, Head, 1},
        {kWide, 12, 380, 188, 400, Head, 1},
        {kWide, 12, 380, 212, 400, Head, 1},
        {kWide, 12, 380, 200, 379, Lane, 1},
        {kWide, 12, 380, 200, 431, None, 0},
        {kWide, 12, 380, 187, 400, None, 0},
        {kWide, 12, 380, 213, 400, None, 0},
        // The lane owns everything above the sensor row, and its tube down to the glyph.
        {kWide, 12, 380, 100, 10, Lane, 0},
        {kWide, 12, 380, 100, 249, Lane, 0},
        {kWide, 12, 380, 100, 250, Lane, 0},
        {kWide, 12, 380, 100, 379, Lane, 0},
        {kWide, 12, 380, 150, 400, None, 0},
        {kWide, 12, 380, 150, 100, None, 0},
        // A glyph reaching above the sensor row leaves the tube there to the lane.
        {kWide, 12, 200, 200, 240, Lane, 1},
        {kWide, 12, 200, 200, 260, Head, 1},
        // Overlapping columns answer the nearest.
        {kCrowded, 20, 380, 120, 100, Lane, 1},
        {kCrowded, 20, 380, 115, 100, Lane, 0},
        {kCrowded, 20, 380, 150, 100, Lane, 2},
        {kCrowded, 20, 380, 120, 400, Head, 1},
        {kCrowded, 20, 380, 115, 400, Head, 0},
        {kCrowded, 20, 380, 150, 400, Head, 2},
    };
    for (const auto& row : rows) {
        CAPTURE(row.xs[1], row.head_top, row.x, row.y);
        helix::ui::ParallelTapLayout l;
        l.slot_x = row.xs;
        l.slot_count = 3;
        l.sensor_y = 250;
        l.lane_half_width = 30;
        l.head = {-row.half_width, row.head_top, row.half_width, 430};
        const auto t = parallel_tap_at({row.x, row.y}, l);
        CHECK(t.target == row.target);
        if (row.target != None) {
            CHECK(t.slot == row.slot);
        }
    }
}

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

TEST_CASE_METHOD(ToolheadTapFixture, "a tap on another tool's head mounts it",
                 "[ams][path][toolhead_tap]") {
    SECTION("with confirmation on it asks first") {
        set_confirm(true);
        AmsPanelTestAccess::tap_toolhead(*panel, 1);
        CHECK(rig.backend->change_tool_calls == 0);
        REQUIRE(ModalStack::instance().top_dialog() != nullptr);
        CHECK_FALSE(AmsPanelTestAccess::context_menu_open(*panel));
        test::answer_top_modal("btn_primary");
    }
    SECTION("with confirmation off it mounts at once") {
        set_confirm(false);
        AmsPanelTestAccess::tap_toolhead(*panel, 1);
        CHECK(ModalStack::instance().stack_empty());
    }
    CHECK(rig.backend->change_tool_calls == 1);
    CHECK(rig.backend->last_tool == 1);
}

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
