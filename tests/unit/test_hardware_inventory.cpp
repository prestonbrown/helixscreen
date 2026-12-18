// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../fake_moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../ui_test_utils.h"
#include "ams_types.h"
#include "config.h"
#include "hardware_inventory.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "tool_state.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::inventory;

namespace {

PrinterDiscovery discovery_of(const std::vector<std::string>& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(json(objects));
    return hw;
}

const Item* find_item(const std::vector<Item>& items, const std::string& name) {
    const auto it =
        std::find_if(items.begin(), items.end(), [&](const Item& i) { return i.name == name; });
    return it == items.end() ? nullptr : &*it;
}

std::vector<std::string> missing_names(const std::vector<Item>& items) {
    std::vector<std::string> out;
    for (const auto& i : items) {
        if (i.missing()) {
            out.push_back(i.name);
        }
    }
    return out;
}

} // namespace

TEST_CASE("Inventory: rows cover the hardware kinds and skip the rest", "[inventory]") {
    const auto hw =
        discovery_of({"extruder", "extruder1", "heater_bed", "heater_fan hotend_fan",
                      "fan_generic aux", "neopixel lights", "temperature_sensor chamber",
                      "stepper_x", "mcu", "filament_switch_sensor runout"});
    const auto items = discovered_items(hw);

    auto kind = [&](const std::string& name) -> std::optional<Kind> {
        for (const auto& d : items) {
            if (d.name == name) {
                return d.kind;
            }
        }
        return std::nullopt;
    };
    CHECK(kind("extruder1") == Kind::Extruder);
    CHECK(kind("heater_bed") == Kind::Heater);
    CHECK(kind("fan_generic aux") == Kind::Fan);
    CHECK(kind("neopixel lights") == Kind::Led);
    CHECK(kind("temperature_sensor chamber") == Kind::TemperatureSensor);
    CHECK(kind("filament_switch_sensor runout") == Kind::FilamentSensor);
    CHECK_FALSE(kind("stepper_x").has_value());
    CHECK_FALSE(kind("mcu").has_value());
}

TEST_CASE("Inventory: states persist across a config reload", "[inventory]") {
    Config config;
    setup_printer_data(config, {{"moonraker_host", "127.0.0.1"}});

    Inventory inv;
    inv.set("fan_generic aux", Stored::Acknowledged);
    inv.set("neopixel lights", Stored::Ignored);
    inv.set("extruder1", Stored::NotATool);
    inv.store(config);

    // What a save and reload carries: the JSON document itself.
    Config reloaded;
    ConfigTestAccess::data(reloaded) = ConfigTestAccess::data(config);
    ConfigTestAccess::active_printer_id(reloaded) = "default";

    const Inventory back = Inventory::load(reloaded);
    CHECK(back.stored("fan_generic aux") == Stored::Acknowledged);
    CHECK(back.stored("neopixel lights") == Stored::Ignored);
    CHECK(back.stored("extruder1") == Stored::NotATool);
    CHECK_FALSE(back.stored("extruder").has_value());
    CHECK(back.non_tool_extruders() == std::vector<std::string>{"extruder1"});
}

TEST_CASE("Inventory: a malformed map loads as empty", "[inventory]") {
    Config config;
    setup_printer_data(config, {{"hardware", {{"inventory", json::array({"fan"})}}}});
    CHECK(Inventory::load(config).entries().empty());
}

TEST_CASE("Inventory: a new object is recorded New once", "[inventory]") {
    Inventory inv;
    const std::vector<Discovered> present = {{"fan", Kind::Fan}, {"fan_generic aux", Kind::Fan}};
    const std::vector<std::string> in_use = {"fan"};

    CHECK(inv.record_discovery(present, in_use) == std::vector<std::string>{"fan_generic aux"});
    CHECK(inv.stored("fan") == Stored::Seen);
    CHECK(inv.record_discovery(present, in_use).empty());

    const auto items = inv.classify(present, in_use, PrinterDiscovery{});
    REQUIRE(find_item(items, "fan_generic aux") != nullptr);
    CHECK(find_item(items, "fan_generic aux")->state == State::New);
    CHECK(find_item(items, "fan")->state == State::InUse);
}

TEST_CASE("Inventory: what goes missing warns, by state", "[inventory]") {
    Inventory inv;
    inv.set("neopixel lights", Stored::Acknowledged);
    inv.set("fan_generic aux", Stored::Ignored);
    inv.set("extruder1", Stored::NotATool);
    inv.set("temperature_sensor box", Stored::New);
    inv.set("heater_fan hotend_fan", Stored::Seen);

    SECTION("Acknowledged, Not a tool and in use warn; Ignored and New do not") {
        const auto items = inv.classify({}, {"heater_fan hotend_fan"}, PrinterDiscovery{});
        auto missing = missing_names(items);
        std::sort(missing.begin(), missing.end());
        CHECK(missing ==
              std::vector<std::string>{"extruder1", "heater_fan hotend_fan", "neopixel lights"});
        CHECK(find_item(items, "temperature_sensor box") == nullptr);
    }

    SECTION("Re-pointing the role settles a Seen object") {
        const auto items = inv.classify({}, {}, PrinterDiscovery{});
        CHECK(find_item(items, "heater_fan hotend_fan") == nullptr);
    }

    SECTION("An object that comes back stops warning") {
        const auto items = inv.classify({{"neopixel lights", Kind::Led}}, {}, PrinterDiscovery{});
        CHECK_FALSE(find_item(items, "neopixel lights")->missing());
    }
}

TEST_CASE("Inventory: a Seen object whose role is dropped becomes Acknowledged", "[inventory]") {
    Inventory inv;
    inv.set("fan_generic aux", Stored::Seen);
    inv.record_discovery({{"fan_generic aux", Kind::Fan}}, {});
    CHECK(inv.stored("fan_generic aux") == Stored::Acknowledged);
}

TEST_CASE("Inventory: the missing notice gate hands each name out once per boot", "[inventory]") {
    MissingNoticeGate gate;
    CHECK(gate.take("/printers/a/", {"x", "y"}) == std::vector<std::string>{"x", "y"});
    CHECK(gate.take("/printers/a/", {"x", "y"}).empty());
    CHECK(gate.take("/printers/b/", {"x"}) == std::vector<std::string>{"x"});
    gate.reset();
    CHECK(gate.take("/printers/a/", {"x"}) == std::vector<std::string>{"x"});
}

TEST_CASE("Inventory: roles, LED strips and filament systems count as in use", "[inventory]") {
    Config config;
    setup_printer_data(config, {{"fans", {{"part", "fan"}, {"hotend", "heater_fan hotend_fan"}}},
                                {"leds", {{"strip", "neopixel lights"}}}});
    const auto hw = discovery_of({"fan", "heater_fan hotend_fan", "neopixel lights"});
    const auto in_use = in_use_names(&config, hw);
    for (const char* name : {"fan", "heater_fan hotend_fan", "neopixel lights"}) {
        CAPTURE(name);
        CHECK(std::find(in_use.begin(), in_use.end(), name) != in_use.end());
    }
}

namespace {
struct NotAToolFixture : public HelixTestFixture {
    ~NotAToolFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        ToolState::instance().deinit_subjects();
    }
};
} // namespace

TEST_CASE_METHOD(NotAToolFixture, "Inventory: an extruder marked Not a tool is no tool",
                 "[inventory][tool-state]") {
    lv_init_safe();
    ToolState& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);

    const json objects = json::array({"extruder", "extruder1", "heater_bed", "gcode_move"});

    PrinterDiscovery as_tools;
    as_tools.parse_objects(objects);
    REQUIRE(as_tools.tool_names().size() == 2);
    REQUIRE(as_tools.has_filament_system(AmsType::TOOL_CHANGER));

    PrinterDiscovery hw;
    hw.set_non_tool_extruders({"extruder1"});
    hw.parse_objects(objects);

    CHECK(hw.tool_names().empty());
    CHECK_FALSE(hw.has_filament_system(AmsType::TOOL_CHANGER));
    CHECK(std::find(hw.heaters().begin(), hw.heaters().end(), "extruder1") != hw.heaters().end());

    ts.init_tools(hw);
    REQUIRE(ts.tool_count() == 1);
    CHECK(ts.tools()[0].extruder_name.value_or("") == "extruder");
}

TEST_CASE("Inventory: the client's Not a tool list outlives a cache clear",
          "[inventory][discovery]") {
    MoonrakerClientMock client;
    client.set_non_tool_extruders({"extruder1"});
    client.clear_discovery_cache();
    client.parse_objects(json::array({"extruder", "extruder1", "heater_bed"}));
    CHECK(client.hardware().tool_names().empty());
}

TEST_CASE("Inventory: each row offers what its state allows", "[inventory]") {
    using A = RowAction;
    auto actions = [](Kind kind, State state, bool present) {
        const RowActions a = row_actions(Item{"x", kind, state, present}, true);
        return std::pair<A, A>{a.primary, a.secondary};
    };
    CHECK(actions(Kind::Fan, State::New, true) == std::pair<A, A>{A::SetUp, A::Ignore});
    CHECK(actions(Kind::Extruder, State::New, true) == std::pair<A, A>{A::AskTool, A::Ignore});
    CHECK(actions(Kind::Led, State::Acknowledged, false) == std::pair<A, A>{A::SetUp, A::Ignore});
    CHECK(actions(Kind::FilamentSystem, State::Acknowledged, false) ==
          std::pair<A, A>{A::None, A::Ignore});
    CHECK(actions(Kind::Fan, State::InUse, true) == std::pair<A, A>{A::None, A::None});
    CHECK(actions(Kind::Extruder, State::Acknowledged, true) ==
          std::pair<A, A>{A::NotATool, A::Ignore});
    CHECK(actions(Kind::Fan, State::Ignored, false) == std::pair<A, A>{A::Watch, A::None});
    CHECK(actions(Kind::Extruder, State::NotATool, true) == std::pair<A, A>{A::IsATool, A::None});

    // Where the printer numbers its own tools, an extruder is never asked about.
    const RowActions own = row_actions(Item{"extruder1", Kind::Extruder, State::Acknowledged, true},
                                       /*not_a_tool_applies=*/false);
    CHECK(own.primary == A::None);
}

TEST_CASE("Inventory: Not a tool applies only to tools counted from extruders",
          "[inventory][tool-state]") {
    CHECK(not_a_tool_applies(discovery_of({"extruder", "extruder1"})));
    // klipper-toolchanger numbers its tools; a mark there would shift the mapping.
    const auto changer =
        discovery_of({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1"});
    CHECK_FALSE(not_a_tool_applies(changer));

    PrinterDiscovery hw;
    hw.set_non_tool_extruders({"extruder1"});
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1"}));
    CHECK(hw.tool_extruder_names() == std::vector<std::string>{"extruder", "extruder1"});
}

namespace {
struct RecordingClient : public helix::test::FakeMoonrakerClient {
    std::vector<std::vector<std::string>> pushes;
    void set_non_tool_extruders(std::vector<std::string> names) override {
        pushes.push_back(std::move(names));
    }
};
} // namespace

TEST_CASE("Inventory: a discovery gets the active printer's Not a tool marks",
          "[inventory][discovery]") {
    Config config;
    ConfigTestAccess::data(config) = {
        {"config_version", 3},
        {"active_printer_id", "a"},
        {"printers",
         {{"a", {{"hardware", {{"inventory", {{"extruder1", "not_a_tool"}}}}}}},
          {"b", {{"hardware", {{"inventory", json::object()}}}}}}}};
    ConfigTestAccess::active_printer_id(config) = "a";
    RecordingClient client;

    push_non_tool_extruders(client, config);
    ConfigTestAccess::active_printer_id(config) = "b";
    push_non_tool_extruders(client, config);

    REQUIRE(client.pushes.size() == 2);
    CHECK(client.pushes[0] == std::vector<std::string>{"extruder1"});
    // Printer b keeps its extruder1 a tool: a's mark does not follow the switch.
    CHECK(client.pushes[1].empty());
}
