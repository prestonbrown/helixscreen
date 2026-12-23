// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "lvgl_test_fixture.h"
#include "printer_discovery.h"
#include "tool_state.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ToolState;
using helix::ToolTopology;
using helix::ui::UpdateQueue;

namespace {

/// A stock klipper-toolchanger with @p tool_count tools, plus the extra objects.
helix::PrinterDiscovery toolchanger_hw(int tool_count = 2,
                                       std::initializer_list<const char*> extra = {}) {
    nlohmann::json objects = nlohmann::json::array({"toolchanger", "gcode_move"});
    for (int i = 0; i < tool_count; ++i) {
        objects.push_back("tool T" + std::to_string(i));
        objects.push_back(i == 0 ? "extruder" : "extruder" + std::to_string(i));
    }
    for (const char* o : extra) {
        objects.push_back(o);
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

ToolState& fresh_tool_state(const helix::PrinterDiscovery& hw) {
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    ts.init_tools(hw);
    return ts;
}

int subj(lv_subject_t* s) {
    return lv_subject_get_int(s);
}

// A klipper-toolchanger printer with the given tools, numbered as its first
// status frame reports them.
void init_numbered_changer(ToolState& ts, const std::vector<std::pair<int, std::string>>& tools) {
    helix::PrinterDiscovery hw;
    nlohmann::json objects = nlohmann::json::array({"toolchanger", "gcode_move"});
    nlohmann::json numbers = nlohmann::json::array();
    nlohmann::json names = nlohmann::json::array();
    for (size_t i = 0; i < tools.size(); ++i) {
        objects.push_back("tool " + tools[i].second);
        objects.push_back(i == 0 ? std::string("extruder") : "extruder" + std::to_string(i));
        numbers.push_back(tools[i].first);
        names.push_back("tool " + tools[i].second);
    }
    hw.parse_objects(objects);
    hw.order_tools_by_number({{"tool_numbers", numbers}, {"tool_names", names}});
    ts.init_tools(hw);
    REQUIRE(ts.tool_count() == static_cast<int>(tools.size()));
}

struct SharedHeaterFixture : public LVGLTestFixture {
    SharedHeaterFixture() {
        ToolState::instance().init_subjects(/*register_xml=*/false);
        helix::PrinterDiscovery disc;
        disc.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "toolhead"}));
        ToolState::instance().init_tools(disc);
        UpdateQueue::instance().drain();
    }
    ~SharedHeaterFixture() override {
        ToolState::instance().clear_ams_topology();
        UpdateQueue::instance().drain();
        ToolState::instance().deinit_subjects();
    }

    /// @p count nozzles on the one `extruder`, @p active mounted (-1 none).
    static ToolTopology topology(int count, int active, bool share) {
        ToolTopology topo;
        topo.tool_count = count;
        topo.active_tool = active;
        topo.allows_empty_carriage = true;
        for (int i = 0; i < count; ++i) {
            topo.tool_to_slot.push_back(i);
            topo.tool_extruder.emplace_back("extruder");
        }
        topo.heads_share_heater = share;
        return topo;
    }

    static void apply(const ToolTopology& topo) {
        ToolState::instance().set_ams_topology(topo);
        UpdateQueue::instance().drain();
    }
};

} // namespace

// Tests for ToolInfo and the ToolState singleton

/// AMS backend events reach AmsState::on_backend_event, which defers its subject
/// writes. The drain sits in the derived destructor body so they run here, while
/// AmsState's subjects are alive, and not in whichever test drains next (#1169).
struct ToolStateFixture : public HelixTestFixture {
    ~ToolStateFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        // init_subjects() keeps the tools a live ToolState holds.
        ToolState::instance().deinit_subjects();
    }
};

TEST_CASE_METHOD(ToolStateFixture, "ToolState: update_from_status reads each tool's object",
                 "[tool][tool-state]") {
    lv_init_safe();
    ToolState& ts = fresh_tool_state(toolchanger_hw());

    ts.update_from_status(
        {{"tool T0",
          {{"mounted", true}, {"active", true}, {"extruder", "extruder"}, {"fan", "part_fan_T0"}}},
         {"tool T1",
          {{"mounted", false},
           {"active", false},
           {"extruder", "extruder1"},
           {"fan", "part_fan_T1"}}}});

    CHECK(ts.tools()[0].mounted);
    CHECK(ts.tools()[0].active);
    CHECK_FALSE(ts.tools()[1].mounted);
    CHECK_FALSE(ts.tools()[1].active);
    CHECK(ts.tools()[0].extruder_name.value() == "extruder");
    CHECK(ts.tools()[0].fan_name.value() == "part_fan_T0");
    CHECK(ts.tools()[1].extruder_name.value() == "extruder1");
    CHECK(ts.tools()[1].fan_name.value() == "part_fan_T1");
}

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolState: tool_number maps through klipper-toolchanger's tool numbers",
                 "[tool][tool-state][tool-number]") {
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);

    SECTION("numbers that skip: T0 and T2 only") {
        init_numbered_changer(ts, {{0, "T0"}, {2, "T2"}});

        ts.update_from_status({{"toolchanger", {{"tool_number", 2}}}});
        REQUIRE(ts.active_tool_index() == 1);
        REQUIRE(lv_subject_get_int(ts.get_active_tool_subject()) == 1);
        REQUIRE(ts.active_tool() != nullptr);
        REQUIRE(ts.active_tool()->name == "T2");

        ts.update_from_status({{"toolchanger", {{"tool_number", 0}}}});
        REQUIRE(ts.active_tool_index() == 0);
        REQUIRE(ts.active_tool()->name == "T0");

        ts.update_from_status({{"toolchanger", {{"tool_number", -1}}}});
        REQUIRE(ts.active_tool_index() == -1);
        REQUIRE(ts.active_tool() == nullptr);
    }

    SECTION("a number the changer does not list mounts no known tool") {
        init_numbered_changer(ts, {{0, "T0"}, {2, "T2"}});
        ts.update_from_status({{"toolchanger", {{"tool_number", 2}}}});
        REQUIRE(ts.active_tool_index() == 1);

        // 1 is inside the list's range but numbers no tool; 5 is past it.
        for (int unknown : {1, 5}) {
            ts.update_from_status({{"toolchanger", {{"tool_number", 2}}}});
            ts.update_from_status({{"toolchanger", {{"tool_number", unknown}}}});
            CHECK(ts.active_tool_index() == -1);
            CHECK(lv_subject_get_int(ts.get_active_tool_subject()) == -1);
            CHECK(ts.active_tool() == nullptr);
        }
    }

    SECTION("contiguous numbering is unchanged") {
        init_numbered_changer(ts, {{0, "T0"}, {1, "T1"}, {2, "T2"}});
        for (int n : {2, 0, 1}) {
            ts.update_from_status({{"toolchanger", {{"tool_number", n}}}});
            CHECK(ts.active_tool_index() == n);
        }
    }

    SECTION("names out of number order: the number picks the tool, not the position") {
        // [tool Right] numbered 0 sorts after [tool Left] by name.
        init_numbered_changer(ts, {{0, "Right"}, {1, "Left"}});
        ts.update_from_status({{"toolchanger", {{"tool_number", 1}}}});
        REQUIRE(ts.active_tool() != nullptr);
        CHECK(ts.active_tool()->name == "Left");
    }
}

TEST_CASE_METHOD(ToolStateFixture, "ToolState: detect_state parsed from status",
                 "[tool][tool-state]") {
    lv_init_safe();
    ToolState& ts = fresh_tool_state(toolchanger_hw(1));

    // klipper-toolchanger spells DETECT_PRESENT "mounted"; forks that copied the older
    // wording send "present".
    const std::pair<const char*, DetectState> rows[] = {
        {"mounted", DetectState::PRESENT},
        {"absent", DetectState::ABSENT},
        {"unavailable", DetectState::UNAVAILABLE},
        {"present", DetectState::PRESENT},
    };
    for (const auto& row : rows) {
        INFO(row.first);
        ts.update_from_status({{"tool T0", {{"detect_state", row.first}}}});
        CHECK(ts.tools()[0].detect_state == row.second);
    }
}

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolState: request_tool_change answers without the printer when it can",
                 "[tool][tool-state][tool-change]") {
    using nlohmann::json;
    const json two_extruders = json::array({"extruder", "extruder1", "heater_bed", "gcode_move"});
    const json changer = json::array(
        {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed", "gcode_move"});
    struct Row {
        const char* name;
        json objects;
        int tool;
        const char* error; // substring of the error; nullptr = success
    };
    const Row rows[] = {
        {"a tool past the end", two_extruders, 5, "Invalid"},
        {"a negative tool", changer, -1, "Invalid"},
        {"the tool already active", two_extruders, 0, nullptr},
        {"another tool with no API", two_extruders, 1, "No API"},
    };
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    for (const auto& row : rows) {
        INFO(row.name);
        ts.deinit_subjects();
        ts.init_subjects(false);
        helix::PrinterDiscovery hw;
        hw.parse_objects(row.objects);
        ts.init_tools(hw);

        bool succeeded = false;
        std::optional<std::string> error;
        ts.request_tool_change(
            row.tool, nullptr, [&] { succeeded = true; },
            [&](const std::string& msg) { error = msg; });
        CHECK(succeeded == (row.error == nullptr));
        if (row.error) {
            REQUIRE(error.has_value());
            CHECK(error->find(row.error) != std::string::npos);
        } else {
            CHECK_FALSE(error.has_value());
        }
    }
    ts.deinit_subjects();
}

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolState: a changer's tool change goes to the backend that manages the tool",
                 "[tool][tool-state][tool-change][toolchanger]") {
    enum class Backend { Changer, NoSlots, None };
    const std::pair<const char*, Backend> rows[] = {
        {"tool changer backend", Backend::Changer},
        {"backend with no slots", Backend::NoSlots},
        {"no backend", Backend::None},
    };
    lv_init_safe();
    for (const auto& row : rows) {
        INFO(row.first);
        ToolState& ts = fresh_tool_state(toolchanger_hw(3));
        AmsState::instance().deinit_subjects();
        AmsState::instance().init_subjects(true);

        helix::test::ToolChangerHelper* changer = nullptr;
        if (row.second == Backend::Changer) {
            auto owned = std::make_unique<helix::test::ToolChangerHelper>(3);
            owned->feed_status("ready", 0);
            changer = owned.get();
            AmsState::instance().set_backend(std::move(owned));
        } else if (row.second == Backend::NoSlots) {
            auto mock = std::make_unique<AmsBackendMock>(0);
            mock->set_operation_delay(0);
            AmsState::instance().set_backend(std::move(mock));
        } else {
            AmsState::instance().set_backend(nullptr);
        }

        // With no API, the gcode fallback reports the missing connection.
        bool succeeded = false;
        std::string error;
        ts.request_tool_change(
            1, nullptr, [&] { succeeded = true; }, [&](const std::string& msg) { error = msg; });

        if (changer) {
            CHECK(succeeded);
            CHECK(error.empty());
            REQUIRE(changer->sent().size() == 1);
            CHECK(changer->sent()[0].find("T1") != std::string::npos);
            changer->feed_status("ready", 1);
            helix::ui::UpdateQueue::instance().drain();
            CHECK(changer->get_system_info().current_slot == 1);
            changer->stop();
        } else {
            CHECK_FALSE(succeeded);
            CHECK(error.find("No API") != std::string::npos);
        }
        AmsState::instance().deinit_subjects();
    }
}

TEST_CASE_METHOD(ToolStateFixture, "ToolState offsets: a frame seeds every axis as persisted",
                 "[tool][tool-state][tool-offsets]") {
    // The first value seen is the config value, so a fresh connect must not
    // claim unsaved work - on any axis.
    lv_init_safe();
    ToolState& ts = fresh_tool_state(toolchanger_hw());

    ts.update_from_status(
        {{"tool T0",
          {{"gcode_x_offset", 1.5}, {"gcode_y_offset", -0.25}, {"gcode_z_offset", 0.1}}}});

    CHECK(ts.tool_offset_known(0, Axis::X));
    CHECK(ts.tool_offset_mm(0, Axis::X) == Catch::Approx(1.5f));
    CHECK(ts.tool_offset_mm(0, Axis::Y) == Catch::Approx(-0.25f));
    CHECK(ts.tool_offset_mm(0, Axis::Z) == Catch::Approx(0.1f));
    // Seeded, not dirty.
    CHECK(ts.dirty_tool_indices().empty());
    CHECK(subj(ts.get_any_tool_offset_dirty_subject()) == 0);
}

TEST_CASE_METHOD(ToolStateFixture, "ToolState offsets: a local X change dirties X and only X",
                 "[tool][tool-state][tool-offsets]") {
    lv_init_safe();
    ToolState& ts = fresh_tool_state(toolchanger_hw());
    ts.update_from_status(
        {{"tool T1", {{"gcode_x_offset", 0.0}, {"gcode_y_offset", 0.0}, {"gcode_z_offset", 0.0}}}});

    ts.set_tool_offset_local(1, Axis::X, 500);

    CHECK(ts.tool_offset_mm(1, Axis::X) == Catch::Approx(0.5f));
    CHECK(ts.dirty_tool_indices() == std::vector<int>{1});
    // Only X: the save affordance must not offer to flush axes that never
    // moved.
    CHECK(ts.tool_offset_dirty(1, Axis::X));
    CHECK_FALSE(ts.tool_offset_dirty(1, Axis::Y));
    CHECK_FALSE(ts.tool_offset_dirty(1, Axis::Z));
    CHECK(subj(ts.get_any_tool_offset_dirty_subject()) == 1);

    // Saving the tool clears every axis of it.
    ts.mark_tool_offsets_saved(1);
    CHECK(ts.dirty_tool_indices().empty());
    CHECK_FALSE(ts.tool_offset_dirty(1, Axis::X));
    CHECK(subj(ts.get_any_tool_offset_dirty_subject()) == 0);
}

// Several nozzles taking turns on one extruder and heater (Bondtech INDX):
// separate heads to every tool surface, one heated head to every heater
// surface, and one name for the nozzle the readout shows.

TEST_CASE_METHOD(SharedHeaterFixture, "Shared heater: the label names the mounted nozzle",
                 "[tool_state][nozzle_label]") {
    apply(topology(6, 2, /*share=*/true));
    auto& ts = ToolState::instance();
    CHECK(ts.names_mounted_nozzle());
    CHECK(ts.nozzle_label() == "Nozzle 3");
    CHECK(ts.display_label_for_extruder("extruder") == ts.tools()[2].display_label);
    CHECK(ts.tool_name_for_extruder("extruder") == "T2");

    apply(topology(6, -1, /*share=*/true));
    CHECK(ts.active_tool_index() == -1);
    CHECK(ts.nozzle_label() == "Nozzle");
    CHECK(ts.display_label_for_extruder("extruder").empty());
    CHECK(ts.tool_name_for_extruder("extruder").empty());
}

TEST_CASE_METHOD(SharedHeaterFixture, "Shared heater: only the mounted nozzle reads the heater",
                 "[tool_state][shared_heater]") {
    apply(topology(4, 2, /*share=*/true));
    auto& ts = ToolState::instance();
    CHECK(ts.head_reads_heater(2));
    CHECK_FALSE(ts.head_reads_heater(0));
    CHECK_FALSE(ts.head_reads_heater(3));

    // Nothing mounted: no nozzle is hot, but the heater still has a stand-in.
    apply(topology(4, -1, /*share=*/true));
    for (int i = 0; i < 4; ++i) {
        CHECK_FALSE(ts.head_reads_heater(i));
    }
    REQUIRE(ts.heated_heads().size() == 1);
    CHECK(ts.heated_heads()[0].holds_tool(0));
}
