// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_state.cpp
 * @brief Tests for ToolInfo and the ToolState singleton
 */

#include "../helix_test_fixture.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "printer_discovery.h"
#include "tool_state.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

} // namespace

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolInfo: effective_heater is the heater, else the extruder, else \"extruder\"",
                 "[tool][tool-state]") {
    struct Row {
        std::optional<std::string> heater, extruder;
        const char* want;
    };
    const Row rows[] = {
        {"heater_generic chamber", "extruder1", "heater_generic chamber"},
        {std::nullopt, "extruder1", "extruder1"},
        {std::nullopt, std::nullopt, "extruder"},
    };
    for (const auto& row : rows) {
        INFO(row.want);
        ToolInfo info;
        info.heater_name = row.heater;
        info.extruder_name = row.extruder;
        CHECK(info.effective_heater() == row.want);
    }
}

TEST_CASE_METHOD(ToolStateFixture, "ToolState: init_tools builds the tools of each new printer",
                 "[tool][tool-state]") {
    lv_init_safe();

    // Three tools on two extruders.
    helix::PrinterDiscovery changer;
    changer.parse_objects(nlohmann::json::array(
        {"toolchanger", "tool T0", "tool T1", "tool T2", "extruder", "extruder1", "gcode_move"}));
    ToolState& ts = fresh_tool_state(changer);

    REQUIRE(ts.tool_count() == 3);
    CHECK(ts.tools()[0].name == "T0");
    CHECK(ts.tools()[1].name == "T1");
    CHECK(ts.tools()[2].name == "T2");
    CHECK(ts.extruder_name_for_tool(0) == "extruder");
    CHECK(ts.extruder_name_for_tool(1) == "extruder1");
    CHECK(ts.extruder_name_for_tool(2).empty());
    CHECK(ts.extruder_name_for_tool(3).empty());
    CHECK(ts.extruder_name_for_tool(-1).empty());
    CHECK(subj(ts.get_extruder_count_subject()) == 2);

    // Another printer: one implicit tool, and the carriage is never empty.
    helix::PrinterDiscovery plain;
    plain.parse_objects(nlohmann::json::array({"extruder", "gcode_move"}));
    const int version = subj(ts.get_tools_version_subject());
    ts.init_tools(plain);

    CHECK(ts.tool_count() == 1);
    CHECK(subj(ts.get_tools_version_subject()) == version + 1);
    CHECK(subj(ts.get_extruder_count_subject()) == 1);
    CHECK(ts.active_tool() != nullptr);
}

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

TEST_CASE_METHOD(ToolStateFixture, "ToolState: update_from_status with no tools is safe",
                 "[tool][tool-state]") {
    lv_init_safe();

    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);

    // No init_tools called, tools_ is empty
    const int before = ts.active_tool_index();
    nlohmann::json status = {{"toolchanger", {{"tool_number", 1}}}};
    ts.update_from_status(status);

    // With no tools there is nothing for tool_number to select.
    REQUIRE(ts.active_tool_index() == before);
}

namespace {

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

} // namespace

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

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolState: without a numbers list, tool_number is the tool's position",
                 "[tool][tool-state][tool-number]") {
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);

    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "gcode_move"}));
    ts.init_tools(hw);

    ts.update_from_status({{"toolchanger", {{"tool_number", 1}}}});
    REQUIRE(ts.active_tool_index() == 1);

    ts.update_from_status({{"toolchanger", {{"tool_number", 7}}}});
    CHECK(ts.active_tool_index() == -1);
    CHECK(ts.active_tool() == nullptr);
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

TEST_CASE_METHOD(ToolStateFixture, "ToolState: toolhead.extruder names the active tool",
                 "[tool][tool-state][active-extruder]") {
    using nlohmann::json;
    const json changer = json::array(
        {"toolchanger", "tool T0", "tool T1", "extruder", "extruder1", "heater_bed", "gcode_move"});
    const json two_extruders = json::array({"extruder", "extruder1", "heater_bed", "gcode_move"});
    struct Row {
        const char* name;
        json objects;
        json status;
        int seeded;
        int active;
    };
    const Row rows[] = {
        {"an extruder mapped to T1",
         two_extruders,
         {{"toolhead", {{"extruder", "extruder1"}}}},
         0,
         1},
        {"an extruder no tool owns",
         two_extruders,
         {{"toolhead", {{"extruder", "extruder_unknown"}}}},
         0,
         0},
        {"the implicit single tool",
         json::array({"extruder", "heater_bed", "fan", "gcode_move"}),
         {{"toolhead", {{"extruder", "extruder"}}}},
         0,
         0},
        // klipper-toolchanger's tool_number is the mount authority: toolhead.extruder
        // keeps naming the last extruder used after the tool is parked.
        {"a changer's tool_number over toolhead.extruder",
         changer,
         {{"toolchanger", {{"tool_number", 0}}}, {"toolhead", {{"extruder", "extruder1"}}}},
         -1,
         0},
        {"a changer ignores toolhead.extruder alone",
         changer,
         {{"toolhead", {{"extruder", "extruder1"}}}},
         -1,
         -1},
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
        REQUIRE(ts.active_tool_index() == row.seeded);

        ts.update_from_status(row.status);
        CHECK(ts.active_tool_index() == row.active);
        CHECK(lv_subject_get_int(ts.get_active_tool_subject()) == row.active);
    }
    ts.deinit_subjects();
}

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolState: an empty klipper-toolchanger carriage mounts no tool (#2058)",
                 "[tool][tool-state][active-extruder][empty-carriage]") {
    using nlohmann::json;
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1",
                                  "heater_bed", "gcode_move"}));
    ts.init_tools(hw);

    // Nothing is known to be mounted until the first frame says so.
    REQUIRE(ts.active_tool_index() == -1);
    CHECK(ts.active_tool() == nullptr);
    CHECK(lv_subject_get_int(ts.get_active_tool_subject()) == -1);
    for (const auto& tool : ts.tools()) {
        CHECK_FALSE(tool.active);
    }

    // Klipper names "extruder" with nothing on the carriage.
    ts.update_from_status(
        {{"toolchanger", {{"tool_number", -1}}}, {"toolhead", {{"extruder", "extruder"}}}});
    CHECK(ts.active_tool_index() == -1);
    CHECK(lv_subject_get_int(ts.get_active_tool_subject()) == -1);

    ts.update_from_status(
        {{"toolchanger", {{"tool_number", 1}}}, {"toolhead", {{"extruder", "extruder1"}}}});
    CHECK(ts.active_tool_index() == 1);
    CHECK(lv_subject_get_int(ts.get_active_tool_subject()) == 1);

    // A delta carrying only toolhead.extruder does not remount a tool.
    ts.update_from_status({{"toolhead", {{"extruder", "extruder"}}}});
    CHECK(ts.active_tool_index() == 1);

    ts.update_from_status(
        {{"toolchanger", {{"tool_number", -1}}}, {"toolhead", {{"extruder", "extruder"}}}});
    CHECK(ts.active_tool_index() == -1);
    CHECK(ts.active_tool() == nullptr);

    // A backend handing the carriage back leaves it empty: the changer reports
    // an empty carriage itself.
    ts.set_backend_active_tool(-1);
    ts.clear_backend_active_tool();
    CHECK(ts.active_tool_index() == -1);

    ts.deinit_subjects();
}

TEST_CASE_METHOD(ToolStateFixture, "ToolState: without klipper-toolchanger the head is never empty",
                 "[tool][tool-state][active-extruder][empty-carriage]") {
    lv_init_safe();
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "extruder1", "heater_bed", "gcode_move"}));
    ToolState& ts = fresh_tool_state(hw);
    REQUIRE(ts.active_tool_index() == 0);
    CHECK(ts.tools()[0].active);

    ts.update_from_status({{"toolhead", {{"extruder", "extruder1"}}}});
    CHECK(ts.active_tool_index() == 1);
    ts.update_from_status({{"toolhead", {{"extruder", "extruder"}}}});
    CHECK(ts.active_tool_index() == 0);

    ts.set_backend_active_tool(-1);
    ts.clear_backend_active_tool();
    CHECK(ts.active_tool_index() == 0);
}

TEST_CASE_METHOD(ToolStateFixture,
                 "ToolState: without a toolchanger each extruder is a tool, T0 taking the fan",
                 "[tool][tool-state][multi-extruder]") {
    const std::vector<std::vector<std::string>> extruder_sets = {
        {"extruder"}, {"extruder", "extruder1"}, {"extruder", "extruder1", "extruder2"}};
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    for (const auto& extruders : extruder_sets) {
        INFO(extruders.size() << " extruder(s)");
        ts.deinit_subjects();
        ts.init_subjects(false);
        nlohmann::json objects = nlohmann::json::array({"heater_bed", "fan", "gcode_move"});
        for (const auto& e : extruders)
            objects.push_back(e);
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        ts.init_tools(hw);

        const int n = static_cast<int>(extruders.size());
        REQUIRE(ts.tool_count() == n);
        CHECK(ts.is_multi_tool() == (n > 1));
        CHECK(lv_subject_get_int(ts.get_tool_count_subject()) == n);
        for (int i = 0; i < n; ++i) {
            const auto& tool = ts.tools()[static_cast<size_t>(i)];
            INFO("T" << i);
            CHECK(tool.name == "T" + std::to_string(i));
            CHECK(tool.extruder_name.value() == extruders[static_cast<size_t>(i)]);
            CHECK(tool.active == (i == 0));
            CHECK(tool.fan_name.has_value() == (i == 0));
        }
        CHECK(ts.tools()[0].fan_name.value() == "fan");
    }
    ts.deinit_subjects();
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

TEST_CASE_METHOD(ToolStateFixture, "ToolState offsets: an axis is known only once reported",
                 "[tool][tool-state][tool-offsets]") {
    lv_init_safe();
    ToolState& ts = fresh_tool_state(toolchanger_hw());

    for (Axis axis : kAllAxes) {
        CAPTURE(axis_letter(axis));
        CHECK(subj(ts.get_per_tool_axis_supported_subject(axis)) == 1);
        CHECK_FALSE(ts.tool_offset_known(0, axis));
        CHECK(ts.tool_offset_mm(0, axis) == 0.0f);
    }
    CHECK(subj(ts.get_any_tool_offset_dirty_subject()) == 0);

    ts.update_from_status({{"tool T0", {{"gcode_x_offset", 1.5}, {"gcode_z_offset", 0.1}}},
                           {"tool T1", {{"gcode_z_offset", -0.2}}}});
    REQUIRE(ts.tool_offset_known(0, Axis::X));

    // The previous tool's X must not sit on screen beside the new tool's Z.
    ts.update_from_status({{"toolchanger", {{"tool_number", 1}}}});
    REQUIRE(ts.active_tool_index() == 1);
    CHECK_FALSE(ts.tool_offset_known(1, Axis::X));
    CHECK(ts.tool_offset_mm(1, Axis::X) == 0.0f);
    CHECK(ts.tool_offset_known(1, Axis::Z));
    CHECK(ts.tool_offset_mm(1, Axis::Z) == Catch::Approx(-0.2f));

    // A frame that carries only Z leaves X, its dirty flag and its baseline alone.
    ts.set_tool_offset_local(0, Axis::X, 1750);
    REQUIRE(ts.tool_offset_dirty(0, Axis::X));
    ts.update_from_status({{"tool T0", {{"gcode_z_offset", 0.15}}}});
    CHECK(ts.tool_offset_mm(0, Axis::X) == Catch::Approx(1.75f));
    CHECK(ts.tool_offset_dirty(0, Axis::X));
    CHECK(ts.tool_offset_mm(0, Axis::Z) == Catch::Approx(0.15f));
    // The printer moved Z from its seed, so it is unsaved too.
    CHECK(ts.tool_offset_dirty(0, Axis::Z));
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

TEST_CASE_METHOD(ToolStateFixture, "ToolState offsets: a topology rebuild carries every axis",
                 "[tool][tool-state][tool-offsets]") {
    // set_ams_topology() rebuilds tools_ from the backend's view; the offsets
    // and their bookkeeping are facts about the toolhead and must survive it.
    lv_init_safe();
    ToolState& ts = fresh_tool_state(toolchanger_hw(4));
    ts.update_from_status(
        {{"tool T1",
          {{"gcode_x_offset", 1.5}, {"gcode_y_offset", -0.25}, {"gcode_z_offset", 0.1}}}});
    ts.set_tool_offset_local(1, Axis::Y, -500);

    ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};
    ts.set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(ts.tools().size() == 4);
    CHECK(ts.tool_offset_mm(1, Axis::X) == Catch::Approx(1.5f));
    CHECK(ts.tool_offset_mm(1, Axis::Y) == Catch::Approx(-0.5f));
    CHECK(ts.tool_offset_dirty(1, Axis::Y));
    CHECK_FALSE(ts.tool_offset_dirty(1, Axis::X));
    CHECK(ts.tool_offset_known(1, Axis::Z));
}
