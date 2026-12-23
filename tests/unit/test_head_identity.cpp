// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_temperature_utils.h"

#include "core/update_queue.h"
#include "display_numbering.h"
#include "lvgl_test_fixture.h"
#include "settings_manager.h"
#include "src/ui/panel_widgets/nozzle_temps_widget.h"
#include "test_helpers/tool_topologies.h"
#include "tool_heads_model.h"
#include "tool_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::HeadIdentity;

using helix::ToolState;
using helix::ui::LaneNoun;
using helix::ui::ToolLabelForm;
using helix::ui::ToolNumberStyle;
using helix::ui::UpdateQueue;

namespace {

std::string label(const HeadIdentity& head, ToolNumberStyle style, ToolLabelForm form) {
    return helix::ui::head_label_in_form(LaneNoun::Tool, style, head, form);
}

struct ToolStateFixture : public LVGLTestFixture {
    ToolStateFixture() {
        ToolState::instance().init_subjects(/*register_xml=*/false);
    }
    ~ToolStateFixture() override {
        ToolState::instance().clear_ams_topology();
        UpdateQueue::instance().drain();
        ToolState::instance().deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(ToolStateFixture,
                 "LB6LEZ44: every head is the physical toolhead, its lane beside it",
                 "[head-identity][tool-state][ams-topology][physical-heads]") {
    auto& ts = ToolState::instance();
    ts.init_tools(helix::test::make_lb6lez44_discovery());
    ts.set_ams_topology(helix::test::make_lb6lez44_topology());
    UpdateQueue::instance().drain();

    // Twelve lane tools, six heads: one per extruder, in the order they stand.
    REQUIRE(ts.tool_count() == 12);
    const auto& heads = ts.physical_heads();
    REQUIRE(heads.size() == 6);
    const char* extruders[] = {"extruder",  "extruder1", "extruder2",
                               "extruder3", "extruder4", "extruder5"};
    // The lane each head stands for: the mounted one (T0 in extruder2), the
    // seated one (T2, T5), else the head's lowest.
    const char* lanes[] = {"T1", "T2", "T0", "T3", "T5", "T6"};
    for (size_t i = 0; i < heads.size(); ++i) {
        CAPTURE(i);
        REQUIRE(heads[i].extruder_name == std::optional<std::string>(extruders[i]));
        const HeadIdentity head = ts.head_identity(heads[i]);
        CHECK(head.index == static_cast<int>(i));
        CHECK(head.lane_code == lanes[i]);

        // A tap sends the head's representative tool, and AFC mounts the head
        // that tool's lane feeds (AFC_SELECT_TOOL TOOL=<extruder>): this head,
        // keeping the lane it holds.
        const int sent = heads[i].representative_tool(ts.active_tool_index());
        CHECK(ts.tools()[static_cast<size_t>(sent)].name == lanes[i]);
        CHECK(ts.tools()[static_cast<size_t>(sent)].extruder_name == heads[i].extruder_name);
    }

    // No head is a T number, though tool objects T0..T4 sit on five of them:
    // the T0 G-code loads lane4 on extruder2, so a "T0" on the extruder head
    // would promise what typing it does not do. Each head is its extruder.
    const char* gcode[] = {"E1", "E2", "E3", "E4", "E5", "E6"};
    for (size_t i = 0; i < heads.size(); ++i) {
        CAPTURE(i);
        const HeadIdentity head = ts.head_identity(heads[i]);
        CHECK(head.name.empty());
        CHECK(label(head, ToolNumberStyle::Gcode, ToolLabelForm::Code) == gcode[i]);
        CHECK(label(head, ToolNumberStyle::Physical, ToolLabelForm::Code) == std::to_string(i + 1));
    }
    CHECK(label(ts.head_identity(heads[2]), ToolNumberStyle::Physical, ToolLabelForm::Full) ==
          "Tool 3 (E3)");

    // A remap rebuilds the tools from the lane list itself, and the heads keep their lanes.
    auto remapped = helix::test::make_lb6lez44_topology();
    std::swap(remapped.tool_to_slot[0], remapped.tool_to_slot[1]);
    ts.set_ams_topology(remapped);
    UpdateQueue::instance().drain();
    REQUIRE(ts.physical_heads().size() == 6);
    for (size_t i = 0; i < 6; ++i) {
        CAPTURE(i);
        CHECK(ts.head_identity(ts.physical_heads()[i]).lane_code == lanes[i]);
    }
    const auto heated = ts.heated_heads();
    REQUIRE(heated.size() == 6);
    CHECK(ts.head_identity(heated[2]).lane_code == "T0");

    const auto& model = helix::ui::ToolHeadsModel::instance();
    CHECK(model.picker_lines(2, ToolLabelForm::Short).first == "3");
    CHECK(model.picker_lines(2, ToolLabelForm::Short).second == "T0");
    CHECK(model.picker_lines(5, ToolLabelForm::Full).first == "Tool 6");
    CHECK(model.mounted_head() == 2);

    // Every other surface naming the mounted nozzle or a head by its
    // extruder names the head: lane T0 is mounted, on extruder2's head.
    CHECK(ts.nozzle_label() == "Nozzle 3");
    CHECK(ts.display_label_for_extruder("extruder2") == "Tool 3");
    CHECK(ts.display_label_for_extruder("extruder5") == "Tool 6");
    CHECK(ts.tool_name_for_extruder("extruder2").empty());
    // The temperature graph's legend: the head, not discovery's T code.
    CHECK(helix::ui::temperature::nozzle_display_name("extruder2", "Nozzle T2") == "Nozzle 3");
    {
        // Under the G-code style the legend says which head, never which lane.
        auto& settings = helix::SettingsManager::instance();
        settings.init_subjects();
        settings.set_tool_number_style_setting(helix::ui::ToolNumberStyleSetting::Gcode);
        struct StyleReset {
            ~StyleReset() {
                helix::SettingsManager::instance().set_tool_number_style_setting(
                    helix::ui::ToolNumberStyleSetting::Auto);
            }
        } reset;
        CHECK(helix::ui::temperature::nozzle_display_name("extruder", "Nozzle T0") == "Nozzle E1");
        CHECK(helix::ui::temperature::nozzle_display_name("extruder5", "Nozzle T5") == "Nozzle E6");
    }

    // The nozzle temperature rows stand in the same order as the heads.
    const std::vector<std::string> by_extruder(std::begin(extruders), std::end(extruders));
    CHECK(helix::distinct_extruder_names(ts.tools(), ts.tools_are_lanes()) == by_extruder);
    CHECK(helix::distinct_extruder_names(ts.tools()).front() == "extruder2");
}

TEST_CASE_METHOD(ToolStateFixture,
                 "One lane per head still names each head by the head when tool numbers name lanes",
                 "[head-identity][tool-state][ams-topology][physical-heads]") {
    // Four lanes on four changer heads (tool objects T0..T3), lane T2 mapped to
    // the head on extruder3 and T3 to extruder2: T2 loads the extruder3 head.
    auto& ts = ToolState::instance();
    ts.init_tools(helix::test::make_head_discovery(4));
    helix::ToolTopology topo = helix::test::make_head_topology(4, 2);
    topo.tool_extruder[2] = "extruder3";
    topo.tool_extruder[3] = "extruder2";

    SECTION("lane maps: each head is its extruder, the lane beside it") {
        topo.tools_are_lanes = true;
        ts.set_ams_topology(topo);
        UpdateQueue::instance().drain();
        const auto& heads = ts.physical_heads();
        REQUIRE(heads.size() == 4);
        REQUIRE(heads[3].extruder_name == std::optional<std::string>("extruder3"));
        const HeadIdentity fourth = ts.head_identity(heads[3]);
        CHECK(fourth.name.empty());
        CHECK(fourth.index == 3);
        CHECK(fourth.lane_code == "T2");
        CHECK(label(fourth, ToolNumberStyle::Gcode, ToolLabelForm::Code) == "E4");
        CHECK(label(fourth, ToolNumberStyle::Physical, ToolLabelForm::Full) == "Tool 4 (E4)");
        const HeadIdentity third = ts.head_identity(heads[2]);
        CHECK(third.index == 2);
        CHECK(third.lane_code == "T3");
        // The mounted lane T2 is on the fourth head, and a tap there mounts it.
        CHECK(helix::ui::ToolHeadsModel::instance().mounted_head() == 3);
        CHECK(heads[3].representative_tool(ts.active_tool_index()) == 2);
    }

    SECTION("a tool changer's tools are its heads, so the same shape reads as before") {
        ts.set_ams_topology(topo);
        UpdateQueue::instance().drain();
        const auto& heads = ts.physical_heads();
        REQUIRE(heads.size() == 4);
        const HeadIdentity third = ts.head_identity(heads[2]);
        CHECK(third.name == "T2");
        CHECK(third.index == 2);
        CHECK(third.lane_code.empty());
        CHECK(helix::ui::temperature::nozzle_display_name("extruder2", "Nozzle T2") == "Nozzle T2");
    }
}
