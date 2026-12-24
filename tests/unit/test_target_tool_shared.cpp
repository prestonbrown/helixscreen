// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_overlay_temp_graph.h"
#include "ui_temperature_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/nozzle_temps_test_access.h"
#include "../test_helpers/tool_switcher_rig.h"
#include "../test_helpers/tool_switcher_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "src/ui/panel_widgets/nozzle_temps_widget.h"
#include "src/ui/panel_widgets/tool_switcher_widget.h"
#include "target_tool.h"
#include "target_tool_selection.h"
#include "theme_manager.h"
#include "tool_heads_model.h"
#include "tool_picker.h"
#include "tool_state.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ToolState;
using helix::ui::TargetTool;
using helix::ui::ToolHeadsModel;
using namespace helix;
using helix::ui::ToolArrivalWait;
using helix::ui::UpdateQueue;

// One target tool for the Controls temperature card, the Filament panel
//        and the temperature graph: a pick on any of them aims all of them,
//        it follows the carriage on a tool change, and it never changes tools.

namespace {

int subject_int(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

std::string subject_text(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_string(s);
}

/// A three-head changer (GateBackend counts every tool change) with each
/// head's extruder at its own target, T0 mounted.
struct ThreeHeads {
    LVGLUITestFixture& fx;
    helix::ToolChangerRig rig{3};

    explicit ThreeHeads(LVGLUITestFixture& f) : fx(f) {
        auto& temps = fx.state().temperature_state();
        temps.init_extruders({"extruder", "extruder1", "extruder2"});
        fx.state().update_from_status(
            {{"extruder", {{"temperature", 25.0}, {"target", 0.0}}},
             {"extruder1", {{"temperature", 150.0}, {"target", 180.0}, {"power", 1.0}}},
             {"extruder2", {{"temperature", 230.0}, {"target", 230.0}}}});
        TargetTool::instance().attach(fx.state());
        ToolHeadsModel::instance().attach(fx.state());
        drain();
    }

    /// Leave T0 on the carriage: ToolState's tool list outlives the case, and a
    /// later one that sets up no tools of its own reads it.
    ~ThreeHeads() {
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Target tool: one surface aims, the others follow, no tool change",
                 "[target_tool][shared][temp_graph_overlay]") {
    ThreeHeads h(*this);
    REQUIRE(TargetTool::instance().tool() == 0);
    REQUIRE(subject_int("target_tool_multi_head") == 1);

    TargetTool::instance().pick(1);
    h.drain();
    // The subjects the Controls card, the Filament Temperature card and the graph's
    // card all bind.
    CHECK(subject_int("target_tool") == 1);
    CHECK(subject_text("target_nozzle_label") == "Nozzle 2");
    CHECK(subject_text("target_tool_name") == "Tool 2");
    CHECK(subject_text("target_tool_number") == "2");
    CHECK(subject_int("target_nozzle_temp") == 1500);
    CHECK(subject_int("target_nozzle_target") == 1800);
    CHECK(subject_int("target_nozzle_status_state") ==
          static_cast<int>(helix::ui::temperature::HeaterStatusState::Heating));
    // The tool row highlights the target's head, not the mounted one.
    CHECK(subject_int("tool_switcher_seg_1_target_state") == 1);
    CHECK(subject_int("tool_switcher_seg_0_target_state") == 0);
    CHECK(subject_int("tool_switcher_seg_0_state") == 1);
    // Aiming never changes tools.
    CHECK(h.rig.backend->change_tool_calls == 0);
    CHECK(ToolState::instance().active_tool_index() == 0);

    // The temperature graph's row of heads: the shared segment, one per head.
    const char* attrs[] = {"labels", "_row_graph", nullptr};
    auto* row = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "tool_target_row", attrs));
    REQUIRE(row != nullptr);
    process_lvgl(30);
    REQUIRE(lv_obj_get_child_count(row) == 3);
    lv_obj_t* cell = lv_obj_find_by_name(row, "tool_target_cell_2");
    REQUIRE(cell != nullptr);

    lv_obj_send_event(cell, LV_EVENT_CLICKED, nullptr);
    h.drain();
    CHECK(TargetTool::instance().tool() == 2);
    CHECK(subject_int("tool_switcher_seg_2_target_state") == 1);
    CHECK(h.rig.backend->change_tool_calls == 0);
    // The row's labels are in the display numbering.
    const std::string label = subject_text("tool_switcher_seg_2_row_graph");
    CHECK((label == "Tool 3" || label == "3"));

    // A home tile naming its nozzle opens the graph on it.
    TargetTool::instance().pick(0);
    h.drain();
    TempGraphOverlay overlay;
    overlay.open(TempGraphOverlay::Mode::Nozzle, nullptr, "extruder2");
    h.drain();
    CHECK(TargetTool::instance().tool() == 2);
    CHECK(subject_text("target_nozzle_label") == "Nozzle 3");
    CHECK(h.rig.backend->change_tool_calls == 0);
    CHECK(ToolState::instance().active_tool_index() == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Target tool: follows the carriage, keeps a pick otherwise",
                 "[target_tool][shared]") {
    ThreeHeads h(*this);
    TargetTool::instance().pick(2);
    h.drain();

    SECTION("a surface resubscribing is not a tool change") {
        TargetTool::instance().attach(state());
        h.drain();
        CHECK(TargetTool::instance().tool() == 2);
    }
    SECTION("an empty carriage keeps the pick") {
        helix::ToolChangerRig::unmount();
        h.drain();
        CHECK(TargetTool::instance().tool() == 2);
    }
    SECTION("a tool change moves it to the mounted tool") {
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 1}}}});
        h.drain();
        CHECK(TargetTool::instance().tool() == 1);
        CHECK(TargetTool::instance().mounted());
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Target picker: highlights the target, no footer, no change",
                 "[target_tool][tool_picker]") {
    ThreeHeads h(*this);
    h.rig.backend->can_park = true;
    // The Home switcher's subjects (Park and the feeder's support) exist with
    // or without a tile placed: the app registers every widget's at startup.
    helix::ToolSwitcherWidget registers_switcher_subjects("tool_switcher", state());
    // The changer can park, as the switcher publishes it: Mount mode would
    // show Park under the grid.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "tool_switcher_park_supported"), 1);
    TargetTool::instance().pick(2);
    h.drain();

    lv_obj_t* chip = lv_obj_create(test_screen());
    REQUIRE(helix::ui::open_target_tool_picker(chip));
    process_lvgl(30);
    auto& picker = helix::ui::tool_picker();
    REQUIRE(picker.is_visible());
    CHECK(picker.mode() == helix::ui::ToolPicker::Mode::Target);
    // The target's head is the highlighted cell, not the mounted one.
    CHECK(subject_int("tool_switcher_seg_2_pick_state") == 1);
    CHECK(subject_int("tool_switcher_seg_0_pick_state") == 0);
    // Park and Open feeder belong to mounting, not aiming.
    lv_obj_t* footer = lv_obj_find_by_name(lv_layer_top(), "tool_picker_footer");
    if (!footer) {
        footer = lv_obj_find_by_name(test_screen(), "tool_picker_footer");
    }
    REQUIRE(footer != nullptr);
    CHECK(lv_obj_is_hidden(footer));
    // No cell is disabled: nothing here changes tools.
    CHECK(subject_int("tool_picker_blocked") == 0);

    picker.choose(1);
    h.drain();
    CHECK_FALSE(picker.is_visible());
    CHECK(TargetTool::instance().tool() == 1);
    CHECK(ToolState::instance().active_tool_index() == 0);
    CHECK(h.rig.backend->change_tool_calls == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Temperature graph keeps a readable chart at 320x480 with 6 tools",
                 "[temp_graph_overlay][portrait][layout]") {
    lv_display_t* disp = lv_display_get_default();
    ScopedResolution res(disp, 320, 480);
    theme_manager_refresh_layout_constants(disp);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ui_is_portrait"), 1);
    helix::ToolChangerRig rig{6};
    TargetTool::instance().attach(state());
    ToolHeadsModel::instance().attach(state());
    ThreeHeads::drain();

    TempGraphOverlay overlay;
    overlay.init_subjects();
    lv_subject_set_int(lv_xml_get_subject(nullptr, "temp_graph_mode"), 1); // Nozzle
    auto* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "temp_graph_overlay", nullptr));
    REQUIRE(root != nullptr);
    // What a 320x480 screen leaves an overlay under the navigation bar.
    lv_obj_set_size(root, 320, 402);
    // A chip per sensor, as the overlay builds them: six nozzles, bed,
    // three chambers and two more sensors.
    lv_obj_t* chips = lv_obj_find_by_name(root, "chip_row");
    REQUIRE(chips != nullptr);
    for (int i = 0; i < 12; ++i) {
        lv_obj_t* chip = lv_obj_create(chips);
        lv_obj_set_size(chip, 80, 21);
    }
    process_lvgl(30);
    lv_obj_update_layout(root);

    lv_obj_t* chart = lv_obj_find_by_name(root, "graph_container");
    REQUIRE(chart != nullptr);
    // The chips keep to one line and the controls are compact, so the chart
    // keeps a readable height.
    CHECK(lv_obj_get_height(chips) <= 32);
    CHECK(lv_obj_get_height(chart) >= 120);
    lv_obj_delete(root);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ui_is_portrait"), 0);
}

// Home widgets on nozzles that share one heater (Bondtech INDX): only the
// mounted nozzle reads the heater, and the one nozzle row is named after it.

namespace {

struct SharedHeaterWidgetFixture : LVGLUITestFixture {
    ~SharedHeaterWidgetFixture() override {
        ToolState::instance().deinit_subjects();
        UpdateQueue::instance().drain_until_empty();
    }

    /// Four nozzles on the one `extruder`, @p active mounted (-1 none).
    void seed(int active) {
        state().temperature_state().init_extruders({"extruder"});
        ToolState& ts = ToolState::instance();
        ts.deinit_subjects();
        ts.init_subjects(false);
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
        ts.init_tools(hw);
        mount(active);
    }

    void mount(int active) {
        ToolTopology topo;
        topo.tool_count = 4;
        topo.active_tool = active;
        topo.allows_empty_carriage = true;
        topo.tool_to_slot = {0, 1, 2, 3};
        topo.tool_extruder = {"extruder", "extruder", "extruder", "extruder"};
        topo.heads_share_heater = true;
        ToolState::instance().set_ams_topology(topo);
        UpdateQueue::instance().drain_until_empty();
    }

    lv_obj_t* make_tile(const char* component) {
        auto* tile = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), component, nullptr));
        REQUIRE(tile != nullptr);
        return tile;
    }
};

} // namespace

TEST_CASE_METHOD(SharedHeaterWidgetFixture,
                 "Tool switcher: a docked nozzle shows no heater reading",
                 "[tool_switcher][indx][shared_heater]") {
    seed(2);
    ToolSwitcherWidget widget("tool_switcher", state());
    widget.attach(make_tile("panel_widget_tool_switcher"), test_screen());
    state().update_from_status(nlohmann::json{{"extruder", {{"temperature", 215.0}}}});
    UpdateQueue::instance().drain_until_empty();

    CHECK_FALSE(ToolSwitcherTestAccess::head_temp_text(widget, 2).empty());
    for (int docked : {0, 1, 3}) {
        CAPTURE(docked);
        CHECK(ToolSwitcherTestAccess::head_temp_text(widget, docked).empty());
    }
    widget.detach();
}

TEST_CASE_METHOD(SharedHeaterWidgetFixture, "Nozzle temps: the one row follows the mounted nozzle",
                 "[nozzle_temps][indx][shared_heater]") {
    seed(2);
    NozzleTempsWidget widget("nozzle_temps", state());
    widget.attach(make_tile("panel_widget_nozzle_temps"), test_screen());
    UpdateQueue::instance().drain_until_empty();
    REQUIRE(NozzleTempsTestAccess::row_count(widget) == 1);
    CHECK(NozzleTempsTestAccess::row_long_name(widget, 0) == "Nozzle 3");
    CHECK(NozzleTempsTestAccess::row_short_name(widget, 0) == "Tool 3");

    // A change of nozzle renames the row without the tool list changing.
    mount(0);
    CHECK(NozzleTempsTestAccess::row_long_name(widget, 0) == "Nozzle 1");

    // An empty head is the heater alone.
    mount(-1);
    CHECK(NozzleTempsTestAccess::row_long_name(widget, 0) == "Nozzle");
    CHECK(NozzleTempsTestAccess::row_short_name(widget, 0) == "Nozzle");
    widget.detach();
}

namespace {

const std::vector<std::string> kExtruders = {"extruder", "extruder1", "extruder2"};

void seed_three_heads() {
    ToolState::instance().init_subjects(true);
    nlohmann::json objects = nlohmann::json::array();
    for (const auto& e : kExtruders) {
        objects.push_back(e);
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    ToolState::instance().init_tools(hw);
}

void mount(int tool) {
    ToolState::instance().update_from_status(
        {{"toolhead", {{"extruder", kExtruders[static_cast<size_t>(tool)]}}}});
    REQUIRE(ToolState::instance().active_tool_index() == tool);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ToolArrivalWait runs the step only once the tool is mounted",
                 "[target_tool]") {
    seed_three_heads();
    mount(0);
    int arrived = 0;
    int timed_out = 0;
    auto on_arrived = [&]() { ++arrived; };
    auto on_timeout = [&]() { ++timed_out; };
    auto check = [&](int want_arrived, int want_timed_out) {
        CHECK(arrived == want_arrived);
        CHECK(timed_out == want_timed_out);
    };

    // Already mounted runs at once.
    {
        ToolArrivalWait wait;
        wait.start(0, 1000, on_arrived, on_timeout);
        check(1, 0);
        CHECK_FALSE(wait.armed());
    }
    // Arrival.
    {
        ToolArrivalWait wait;
        wait.start(2, 1000, on_arrived, on_timeout);
        process_lvgl(50);
        check(1, 0);
        mount(2);
        process_lvgl(50);
        check(2, 0);
        process_lvgl(1200);
        check(2, 0);
        CHECK_FALSE(wait.armed());
    }
    // Timeout: a late arrival runs nothing.
    mount(0);
    {
        ToolArrivalWait wait;
        wait.start(2, 1000, on_arrived, on_timeout);
        process_lvgl(1200);
        check(2, 1);
        mount(2);
        process_lvgl(50);
        check(2, 1);
    }
    // Another tool settling on the carriage drops the step.
    mount(0);
    {
        ToolArrivalWait wait;
        wait.start(2, 1000, on_arrived, on_timeout);
        mount(1);
        process_lvgl(50);
        check(2, 2);
        mount(2);
        process_lvgl(50);
        check(2, 2);
    }
    // Cancel.
    mount(0);
    {
        ToolArrivalWait wait;
        wait.start(2, 1000, on_arrived, on_timeout);
        wait.cancel();
        mount(2);
        process_lvgl(1200);
        check(2, 2);
    }
    // Destroyed while armed.
    mount(0);
    {
        ToolArrivalWait wait;
        wait.start(2, 1000, on_arrived, on_timeout);
    }
    mount(2);
    process_lvgl(1200);
    check(2, 2);
}
