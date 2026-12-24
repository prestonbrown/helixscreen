// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "print_status_chips.h"
#include "printer_fan_state.h"
#include "tool_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

OtherToolReading tool(const char* badge, int cur, int tgt, int start = 300) {
    return {badge, cur, tgt, start};
}

bool always(const std::string&) {
    return true;
}

/// A room that holds `n` bytes of text.
std::function<bool(const std::string&)> room(size_t n) {
    return [n](const std::string& t) { return t.size() <= n; };
}

ToolInfo tool_on(int index, const char* extruder) {
    ToolInfo t;
    t.index = index;
    t.name = "T" + std::to_string(index);
    t.extruder_name = extruder;
    return t;
}

} // namespace

TEST_CASE("other tools: too narrow, the heads that fit stay in order and the rest count",
          "[print_status_other_tools]") {
    const std::vector<OtherToolReading> t = {tool("1", 1500, 1500), tool("3", 1840, 2200),
                                             tool("4", 250, 0)};
    const std::string full = other_tools_chip(t, always).text;
    REQUIRE(full == "3 184 / 220° · 1 150°");
    const ChipContent c = other_tools_chip(t, room(full.size() - 1));
    CHECK(c.text == "3 184 / 220° · +1");
    CHECK(c.tone == ChipTone::Active);
    CHECK(c.progress_pct >= 0);
    // A room smaller than even that still shows the climbing head: a pre-heat is never hidden.
    CHECK(other_tools_chip(t, room(3)).text == "3 184 / 220° · +1");
    const ChipContent lone = other_tools_chip({tool("2", 1840, 2200)}, room(1));
    CHECK(lone.text == "2 184 / 220°");
    CHECK(lone.tone == ChipTone::Active);
}

TEST_CASE("other tools: without a count the heads that fit stay and the rest go unmentioned",
          "[print_status_other_tools]") {
    const std::vector<OtherToolReading> t = {tool("1", 1500, 1500), tool("2", 1100, 2000),
                                             tool("3", 1840, 2200)};
    const std::string two = "2 110 / 200° · 3 184 / 220°";
    CHECK(other_tools_chip(t, room(two.size()), false).text == two);
    CHECK(other_tools_chip(t, room(two.size() - 1), false).text == "2 110 / 200°");
    CHECK(other_tools_chip(t, room(3), false).text == "2 110 / 200°");
}

TEST_CASE("other tools: the budget is one climbing head at its widest and the count",
          "[print_status_other_tools]") {
    CHECK(other_tools_budget_text({tool("1", 0, 0), tool("10", 0, 0), tool("3", 0, 0)}) ==
          "10 999 / 999° · +2");
    CHECK(other_tools_budget_text({tool("2", 0, 0)}) == "2 999 / 999°");
    // The climbing form the chip falls back to always fits the budget.
    const std::vector<OtherToolReading> t = {tool("1", 250, 0), tool("2", 1840, 2200),
                                             tool("3", 250, 0)};
    const std::string budget = other_tools_budget_text(t);
    CHECK(other_tools_chip(t, room(budget.size())).text.size() <= budget.size());
}

TEST_CASE("other tools: configured names give way to numbers where they do not fit",
          "[print_status_other_tools]") {
    OtherToolReading left = tool("Left Extruder Hotend", 1500, 1500);
    left.number = "2";
    const std::vector<OtherToolReading> t = {left, tool("3", 250, 0)};
    CHECK(other_tools_chip(t, always).text == "Left Extruder Hotend 150°");
    const std::string numbered = "2 150°";
    CHECK(other_tools_chip(t, room(numbered.size())).text == numbered);
    // The budget measures the number, so a long name never widens the layout's room.
    CHECK(other_tools_budget_text(t) == "2 999 / 999° · +1");
}

TEST_CASE("other tools: each head is labeled in the printer's tool number style",
          "[print_status_other_tools][tool_style]") {
    const std::vector<ToolInfo> tools = {tool_on(0, "extruder"), tool_on(1, "extruder1"),
                                         tool_on(2, "extruder2"), tool_on(3, "extruder3")};
    const auto heads = physical_heads(tools);
    const auto others = other_heads(heads, 1, false);
    REQUIRE(others.size() == 3);
    const auto labels = [&](ui::ToolNumberStyle style) {
        std::vector<std::string> out;
        for (const OtherHead& head : others) {
            const OtherToolReading r =
                other_tool_label(style, head_identity(tools, heads, head.head, 1, false));
            // The fallback number is empty where it would only repeat the badge.
            CHECK(r.number.empty());
            out.push_back(r.badge);
        }
        return out;
    };
    CHECK(labels(ui::ToolNumberStyle::Gcode) == std::vector<std::string>{"T0", "T2", "T3"});
    CHECK(labels(ui::ToolNumberStyle::Physical) == std::vector<std::string>{"1", "3", "4"});
}

TEST_CASE("other tools: a configured name falls back to the number in the printer's style",
          "[print_status_other_tools][tool_style]") {
    const OtherToolReading gcode = other_tool_label(ui::ToolNumberStyle::Gcode, {"Left", 0});
    CHECK(gcode.badge == "Left");
    CHECK(gcode.number == "T0");
    const OtherToolReading physical = other_tool_label(ui::ToolNumberStyle::Physical, {"Left", 0});
    CHECK(physical.badge == "Left");
    CHECK(physical.number == "1");
}

// Test access helpers, keep test-only mutators out of the production API.
namespace helix {
class PrinterFanStateTestAccess {
  public:
    static void set_fans(PrinterFanState& state, std::vector<FanInfo> fans) {
        state.fans_ = std::move(fans);
    }
    static void refresh_primary_fans(PrinterFanState& state) {
        state.refresh_primary_fans_selection();
    }
};
} // namespace helix

namespace {
FanInfo fan(const char* name, FanType type, int speed = 0, bool ever_ran = false) {
    const bool commandable = type == FanType::PART_COOLING || type == FanType::GENERIC_FAN ||
                             type == FanType::OUTPUT_PIN_FAN;
    return FanInfo{name, name, type, speed, commandable, std::nullopt, ever_ran};
}
} // namespace

// controller_fan and temperature_fan are auto-controlled by Klipper, so they can never be the
// M106 part fan.
TEST_CASE_METHOD(HelixTestFixture, "classify_primary_fans: which fan takes each slot",
                 "[fan_state][drift]") {
    const auto part = [](int speed = 0, bool ran = false) {
        return fan("fan", FanType::PART_COOLING, speed, ran);
    };
    const auto hotend = [](int speed = 0) {
        return fan("heater_fan hotend_fan", FanType::HEATER_FAN, speed);
    };
    const auto board = [](int speed) {
        return fan("controller_fan board", FanType::CONTROLLER_FAN, speed);
    };
    const auto chamber = fan("temperature_fan chamber", FanType::TEMPERATURE_FAN);
    const auto pin = [](int speed) {
        return fan("output_pin fan0", FanType::OUTPUT_PIN_FAN, speed);
    };
    const auto nevermore = fan("fan_generic nevermore", FanType::GENERIC_FAN, 40);

    struct Row {
        const char* name;
        std::vector<FanInfo> fans;
        std::string part, hotend, aux;
    };
    const Row rows[] = {
        {"one of each",
         {part(50), hotend(80), nevermore},
         "fan",
         "heater_fan hotend_fan",
         "fan_generic nevermore"},
        {"a part fan alone", {part(50)}, "fan", "", ""},
        {"first part fan, not extras",
         {part(), fan("fan_generic part2", FanType::PART_COOLING)},
         "fan",
         "",
         ""},
        {"no fans", {}, "", "", ""},
        {"lone controller fan", {board(0)}, "", "", "controller_fan board"},
        {"lone temperature fan", {chamber}, "", "", "temperature_fan chamber"},
        {"lone generic fan", {nevermore}, "fan_generic nevermore", "", ""},
        {"lone named pin fan", {pin(80)}, "output_pin fan0", "", ""},
        // A bare "fan" stuck at 0% beside the real, named part fan.
        {"named fan over a stuck bare fan",
         {pin(80), part(), board(30)},
         "output_pin fan0",
         "",
         "controller_fan board"},
        {"heater fan discovered first",
         {hotend(100), part(60)},
         "fan",
         "heater_fan hotend_fan",
         ""},
        // #1124, Sovol SV08.
        {"bare fan over idle auto fans",
         {board(30), chamber, part(), hotend()},
         "fan",
         "heater_fan hotend_fan",
         "controller_fan board"},
        {"running bare fan", {board(40), part(100)}, "fan", "", "controller_fan board"},
        {"idle commandable fan leaves bare fan", {part(), pin(0)}, "fan", "", "output_pin fan0"},
        {"running commandable fan takes a stale bare fan's slot",
         {part(), pin(90)},
         "output_pin fan0",
         "",
         ""},
        // It has run and is momentarily off (first layer, bridge).
        {"a part fan that has run keeps the slot",
         {part(0, true), nevermore},
         "fan",
         "",
         "fan_generic nevermore"},
        {"commandable aux over auto-controlled",
         {chamber, part(100), nevermore, fan("temperature_fan MCU_fan", FanType::TEMPERATURE_FAN),
          hotend()},
         "fan",
         "heater_fan hotend_fan",
         "fan_generic nevermore"},
    };
    PrinterFanState state;
    for (const auto& row : rows) {
        CAPTURE(row.name);
        PrinterFanStateTestAccess::set_fans(state, row.fans);
        const auto picked = state.classify_primary_fans();
        CHECK(picked.part == row.part);
        CHECK(picked.hotend == row.hotend);
        CHECK(picked.aux == row.aux);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "primary_fans_version bumps when the part-fan selection changes (#1124)",
                 "[fan_state][drift]") {
    // The print-status compact row re-binds on primary_fans_version. It must tick
    // when a fan start/stop changes which fan owns the part slot.
    PrinterFanState state;
    state.init_subjects(false);
    auto* ver = state.get_primary_fans_version_subject();
    REQUIRE(ver != nullptr);

    std::vector<FanInfo> idle;
    idle.push_back({"fan", "Part", FanType::PART_COOLING, 0, true, std::nullopt});
    idle.push_back({"output_pin fan0", "Fan 0", FanType::OUTPUT_PIN_FAN, 0, true, std::nullopt});
    PrinterFanStateTestAccess::set_fans(state, idle);
    PrinterFanStateTestAccess::refresh_primary_fans(state);
    int v_idle = lv_subject_get_int(ver);
    REQUIRE(state.classify_primary_fans().part == "fan");

    // The commandable fan spins up → part slot must move to it and version tick.
    std::vector<FanInfo> running;
    running.push_back({"fan", "Part", FanType::PART_COOLING, 0, true, std::nullopt});
    running.push_back(
        {"output_pin fan0", "Fan 0", FanType::OUTPUT_PIN_FAN, 90, true, std::nullopt});
    PrinterFanStateTestAccess::set_fans(state, running);
    PrinterFanStateTestAccess::refresh_primary_fans(state);
    REQUIRE(lv_subject_get_int(ver) > v_idle);
    REQUIRE(state.classify_primary_fans().part == "output_pin fan0");
}
