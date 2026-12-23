// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_device_section_detail_overlay.h"
#include "ui_temperature_utils.h"

#include "../busy_guard_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "lvgl_test_fixture.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "src/ui/panel_widgets/nozzle_temps_widget.h"
#include "test_helpers/tool_topologies.h"
#include "tool_heads_model.h"
#include "tool_state.h"
#include "z_offset_calibration_approach.h"
#include "z_offset_utils.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

// A head's band in the filament panel shows what the head holds.
//
// Where several lanes feed one head, the head holds the active or seated lane's
// filament; with neither it holds nothing, and no lane's color stands for it.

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

// On a rig whose tool numbers name lanes, every command meant for a
//        head reaches that head: the reporter's Voron 2.4 (bundle LB6LEZ44),
//        where lane T0 prints through extruder2, whose printer tool is T2.

using json = nlohmann::json;
using namespace helix;

namespace {

class LaneRigFixture : public BusyGuardFixture {
  public:
    explicit LaneRigFixture(bool topology = true) {
        state.set_hardware(test::make_lb6lez44_discovery());
        auto& ts = ToolState::instance();
        ts.deinit_subjects();
        ts.init_subjects(true);
        ts.init_tools(state.get_discovery());
        if (topology) {
            ts.set_ams_topology(test::make_lb6lez44_topology());
        }
        ui::UpdateQueue::instance().drain();
        mock_client.clear_gcode_script_history();
    }
    ~LaneRigFixture() override {
        ToolState::instance().clear_ams_topology();
        ToolState::instance().deinit_subjects();
        ui::UpdateQueue::instance().drain();
    }

    [[nodiscard]] bool sent(const std::string& line) const {
        const auto& history = mock_client.gcode_script_history();
        return std::any_of(history.begin(), history.end(), [&line](const std::string& script) {
            return script.find(line) != std::string::npos;
        });
    }
};

/// A lane rig on a first connect: the printer's tool offsets arrive before the
/// AFC backend's first topology.
struct LaneRigFirstConnectFixture : LaneRigFixture {
    LaneRigFirstConnectFixture() : LaneRigFixture(false) {}
};

} // namespace

TEST_CASE_METHOD(LaneRigFirstConnectFixture,
                 "A head's offset seeded before the topology arrives is still readable after it",
                 "[head-identity][tool_offsets][zoffset]") {
    auto& ts = ToolState::instance();
    REQUIRE_FALSE(ts.tools_are_lanes());

    ts.update_from_status(json{{"tool T0", {{"gcode_z_offset", -0.2}, {"extruder", "extruder"}}},
                               {"tool T2", {{"gcode_z_offset", 0.15}, {"extruder", "extruder2"}}}});
    ts.set_ams_topology(test::make_lb6lez44_topology());
    ui::UpdateQueue::instance().drain();
    REQUIRE(ts.tools_are_lanes());
    REQUIRE(ts.active_tool_index() == 0);

    const int head = ts.offset_tool_for(0);
    REQUIRE(head == 2);
    CHECK(ts.tool_offset_known(head, Axis::Z));
    CHECK(ts.tool_offset_mm(head, Axis::Z) == Catch::Approx(0.15));

    mock_client.clear_gcode_script_history();
    REQUIRE(zoffset::adjust_tool_offset(api.get(), &state, 0, 0.05));
    const auto& history = mock_client.gcode_script_history();
    CHECK(std::any_of(history.begin(), history.end(), [](const std::string& script) {
        return script.find("SET_TOOL_PARAMETER T=2 PARAMETER=gcode_z_offset VALUE=0.2") !=
               std::string::npos;
    }));
}

TEST_CASE_METHOD(LaneRigFixture,
                 "The probe's reference tool is asked about by head, not by lane number",
                 "[head-identity][zoffset]") {
    using zoffset_cal::ToolGate;
    constexpr auto kProbe = ZOffsetCalibrationStrategy::PROBE_CALIBRATE;
    auto& ts = ToolState::instance();

    // Lane T0 mounted: it sits in extruder2, not on tool T0's extruder.
    REQUIRE(ts.active_tool_index() == 0);
    CHECK(zoffset_cal::mounted_reference_gate(kProbe, 0, ts) == ToolGate::ConfirmFirst);
    CHECK(ui::active_head_name_label(ts.head_identity_for_tool(0)) == "Tool 3");
    CHECK(ui::active_head_name_label(ts.head_identity_for_offset_tool(0)) == "Tool 1");

    // Lane T1 sits in extruder, tool T0's head: no question.
    auto topo = test::make_lb6lez44_topology();
    topo.active_tool = 1;
    ts.set_ams_topology(topo);
    CHECK(zoffset_cal::mounted_reference_gate(kProbe, 0, ts) == ToolGate::Proceed);
}

TEST_CASE_METHOD(LaneRigFixture, "A per-head device action names its head, not a lane",
                 "[head-identity][device-section]") {
    // AFC's per-extruder actions number extruders; T2 there is a lane.
    printer::DeviceAction action =
        printer::DeviceAction::toggle("tool_stn_T2", "Sensor to Nozzle", "toolhead", false);
    action.tool_index = 2;
    action.extruder = "extruder2";
    CHECK(ui::device_action_label(action) == "Sensor to Nozzle - Tool 3 (E3)");

    // Without an extruder the tool number names it, as on a tool changer.
    action.extruder.clear();
    CHECK(ui::device_action_label(action) == "Sensor to Nozzle - Tool 3 (T2)");
}
