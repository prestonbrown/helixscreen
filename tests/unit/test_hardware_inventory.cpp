// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../fake_moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../ui_test_utils.h"
#include "accel_sensor_types.h"
#include "ams_types.h"
#include "config.h"
#include "hardware_fingerprint.h"
#include "hardware_inventory.h"
#include "hardware_object_table.h"
#include "humidity_sensor_types.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "probe_sensor_types.h"
#include "tool_state.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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

} // namespace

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

// The hardware fingerprint gates the side effects of discovery: a reconnect with unchanged
// hardware skips them.

namespace {

/// The baseline hardware plus @p extra, without the object @p drop.
PrinterDiscovery discovery(std::initializer_list<const char*> extra = {},
                           const char* drop = nullptr) {
    nlohmann::json objects = nlohmann::json::array();
    for (const char* o :
         {"extruder", "heater_bed", "heater_generic chamber", "fan", "heater_fan hotend_fan",
          "controller_fan controller_fan", "temperature_sensor chamber_sensor", "neopixel case_led",
          "gcode_macro HELIX_BED_MESH_IF_NEEDED", "gcode_macro CLEAN_NOZZLE", "bed_mesh", "probe",
          "quad_gantry_level"}) {
        if (drop == nullptr || std::string(o) != drop) {
            objects.push_back(o);
        }
    }
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    hw.set_hostname("voron-350");
    hw.set_mcu("stm32f446");
    hw.set_kinematics("corexy");
    return hw;
}

} // namespace

TEST_CASE("Hardware fingerprint is order-independent", "[hardware_fingerprint]") {
    // Klipper doesn't guarantee a stable object-list order across reconnects.
    PrinterDiscovery shuffled;
    shuffled.parse_objects(nlohmann::json::array(
        {"quad_gantry_level", "probe", "bed_mesh", "gcode_macro CLEAN_NOZZLE",
         "gcode_macro HELIX_BED_MESH_IF_NEEDED", "neopixel case_led",
         "temperature_sensor chamber_sensor", "controller_fan controller_fan",
         "heater_fan hotend_fan", "fan", "heater_generic chamber", "heater_bed", "extruder"}));
    shuffled.set_hostname("voron-350");
    shuffled.set_mcu("stm32f446");
    shuffled.set_kinematics("corexy");

    REQUIRE(compute_hardware_fingerprint(discovery()) == compute_hardware_fingerprint(shuffled));
}

TEST_CASE("Hardware fingerprint changes with every added or swapped object",
          "[hardware_fingerprint]") {
    // compute_hardware_fingerprint() names no filament system: each inventory list and
    // detection fact reaches it through filament_system_inventories() / _facts().
    const size_t plain = compute_hardware_fingerprint(discovery());
    for (const char* added : {"extruder1", "fan_generic aux_fan", "gcode_macro PURGE_LINE"}) {
        INFO(added);
        CHECK(compute_hardware_fingerprint(discovery({added})) != plain);
    }
    CHECK(compute_hardware_fingerprint(discovery({"z_tilt"}, "quad_gantry_level")) != plain);
    CHECK(compute_hardware_fingerprint(discovery(
              {"AFC", "AFC_stepper lane0", "AFC_stepper lane1", "AFC_hub AFC_hub"})) != plain);

    const size_t afc = compute_hardware_fingerprint(discovery({"AFC"}));
    for (const char* added : {"AFC_extruder extruder", "AFC_buffer TN", "AFC_unit Turtle_1",
                              "zmod_afclite", "filament_detect"}) {
        INFO(added);
        CHECK(compute_hardware_fingerprint(discovery({"AFC", added})) != afc);
    }
}

TEST_CASE("Hardware fingerprint follows identity, not volatile fields", "[hardware_fingerprint]") {
    using Change = void (*)(PrinterDiscovery&);
    const Change none = [](PrinterDiscovery&) {};
    const Change kalico = [](PrinterDiscovery& hw) { hw.set_is_kalico(true); };
    const struct {
        const char* name;
        Change a, b;
        bool differs;
    } rows[] = {
        {"hostname", none, [](PrinterDiscovery& hw) { hw.set_hostname("voron-500"); }, true},
        {"kinematics", none, [](PrinterDiscovery& hw) { hw.set_kinematics("cartesian"); }, true},
        {"firmware", none, kalico, true},
        {"same firmware", kalico, kalico, false},
        // A firmware_restart reports a new software_version with no hardware change.
        {"software version",
         [](PrinterDiscovery& hw) { hw.set_software_version("v0.12.0-108-gabc1234"); },
         [](PrinterDiscovery& hw) { hw.set_software_version("v0.12.0-109-gdef5678"); }, false},
        // Filled in from bed_mesh bounds, which come and go across reconnects.
        {"build volume",
         [](PrinterDiscovery& hw) {
             BuildVolume v{};
             v.x_max = v.y_max = v.z_max = 350;
             hw.set_build_volume(v);
         },
         [](PrinterDiscovery& hw) {
             BuildVolume v{};
             v.x_max = v.y_max = v.z_max = 150;
             hw.set_build_volume(v);
         },
         false},
        // The raw list is for debugging; only the parsed components count.
        {"object list order",
         [](PrinterDiscovery& hw) { hw.set_printer_objects({"extruder", "fan"}); },
         [](PrinterDiscovery& hw) { hw.set_printer_objects({"fan", "extruder"}); }, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto a = discovery();
        auto b = discovery();
        row.a(a);
        row.b(b);
        CHECK((compute_hardware_fingerprint(a) != compute_hardware_fingerprint(b)) == row.differs);
    }
}

using namespace helix::hw;
using helix::sensors::AccelSensorType;
using helix::sensors::HumiditySensorType;
using helix::sensors::ProbeSensorType;

namespace {

ObjectClass obj(const char* name) {
    return classify_object(name);
}

} // namespace

TEST_CASE("hw table: names beside the keyword and LED rules stay unclassified",
          "[hw_object_table]") {
    CHECK(obj("output_pin relay").kind == ObjectKind::Unknown);
    CHECK(obj("neopixelx").kind == ObjectKind::Unknown);
}

TEST_CASE("hw table: humidity chips carry their chip index and display name", "[hw_object_table]") {
    const auto c = obj("aht20_f heater_box1");
    CHECK(c.kind == ObjectKind::HumidityChip);
    CHECK(c.chip == static_cast<uint8_t>(HumiditySensorType::AHT20_F));
    CHECK(chip_name(ObjectKind::HumidityChip, c.chip) == "AHT20-F");
    CHECK(obj("aht20 x").chip == static_cast<uint8_t>(HumiditySensorType::AHT20));
    CHECK(obj("temperature_oams oams1").chip ==
          static_cast<uint8_t>(HumiditySensorType::TEMPERATURE_OAMS));
    CHECK(obj("bme280").kind == ObjectKind::Unknown);
    const auto* found = helix::sensors::humidity_chip_for_object("aht20_f heater_box1");
    REQUIRE(found != nullptr);
    CHECK(found->type == HumiditySensorType::AHT20_F);
    CHECK(helix::sensors::humidity_chip_for_object("temperature_sensor x") == nullptr);
    for (const auto& chip : helix::sensors::humidity_sensor_chips()) {
        INFO(std::string(chip.klipper_prefix));
        CHECK(classify_object(std::string(chip.klipper_prefix) + "x").kind ==
              ObjectKind::HumidityChip);
        CHECK(chip_name(ObjectKind::HumidityChip, static_cast<uint8_t>(chip.type)) ==
              chip.display_name);
    }
}

TEST_CASE("hw table: probe list", "[hw_object_table]") {
    for (const char* n :
         {"probe", "bltouch", "smart_effector", "cartographer", "beacon", "probe_eddy_current x"}) {
        INFO(n);
        CHECK(obj(n).kind == ObjectKind::Probe);
        CHECK(classify_section(n, nlohmann::json::object()).kind == ObjectKind::Probe);
    }
    CHECK(obj("probe").chip == static_cast<uint8_t>(ProbeSensorType::STANDARD));
    CHECK(obj("beacon").chip == static_cast<uint8_t>(ProbeSensorType::BEACON));
    CHECK(obj("probe_eddy_current btt").chip ==
          static_cast<uint8_t>(ProbeSensorType::EDDY_CURRENT));
    CHECK(chip_name(ObjectKind::Probe, obj("bltouch").chip) == "BLTouch");

    // load_cell_probe and dockable_probe are config sections with no probe object name.
    const auto lcp = classify_section("load_cell_probe", nlohmann::json::object());
    CHECK(lcp.kind == ObjectKind::Probe);
    CHECK(lcp.chip == static_cast<uint8_t>(ProbeSensorType::LOADCELL));
    CHECK(classify_section("dockable_probe", nlohmann::json::object()).kind == ObjectKind::Probe);
    CHECK(obj("load_cell_probe").kind == ObjectKind::Unknown);
    CHECK(obj("dockable_probe").kind == ObjectKind::Unknown);

    // A U1 head's inductance coil is a probe config section, never a second probe object.
    const auto coil = classify_section("inductance_coil extruder", nlohmann::json::object());
    CHECK(coil.kind == ObjectKind::Probe);
    CHECK(coil.chip == static_cast<uint8_t>(ProbeSensorType::EDDY_CURRENT));
    CHECK(obj("inductance_coil extruder").kind == ObjectKind::Unknown);

    // Jacobean's K2 [prtouch] is the same: config behind the generic probe object.
    CHECK(classify_section("prtouch", nlohmann::json::object()).kind == ObjectKind::Probe);
    CHECK(obj("prtouch").kind == ObjectKind::Unknown);
}

TEST_CASE("hw table: accelerometer sections", "[hw_object_table]") {
    const nlohmann::json empty = nlohmann::json::object();
    const auto adxl = classify_section("adxl345 bed", empty);
    CHECK(adxl.kind == ObjectKind::Accelerometer);
    CHECK(adxl.instance == "bed");
    CHECK(adxl.chip == static_cast<uint8_t>(AccelSensorType::ADXL345));
    CHECK(classify_section("adxl345", empty).kind == ObjectKind::Accelerometer);
    CHECK(classify_section("icm20948 x", empty).chip ==
          static_cast<uint8_t>(AccelSensorType::ICM20948));
    CHECK(chip_name(ObjectKind::Accelerometer, adxl.chip) == "ADXL345");
    CHECK(classify_section("adxl3450", empty).kind == ObjectKind::Unknown);
    // Accelerometers have no get_status(), so objects.list never names one.
    CHECK(obj("adxl345 bed").kind == ObjectKind::Unknown);
}

TEST_CASE("hw table: Beacon sections are accelerometers only when they say so",
          "[hw_object_table]") {
    const struct {
        const char* section;
        nlohmann::json body;
        ObjectKind kind;
    } rows[] = {
        {"resonance_tester", {{"accel_chip", "beacon"}}, ObjectKind::Accelerometer},
        {"resonance_tester", {{"accel_chip_y", "beacon x"}}, ObjectKind::Accelerometer},
        {"resonance_tester", {{"accel_chip", "beaconx"}}, ObjectKind::Unknown},
        {"resonance_tester", {{"accel_chip", 5}}, ObjectKind::Unknown},
        {"resonance_tester", nlohmann::json::object(), ObjectKind::Unknown},
        {"resonance_tester", nlohmann::json(), ObjectKind::Unknown},
        {"beacon", {{"x_offset", 1}}, ObjectKind::Probe},
        {"beacon", {{"accel_scale", 1}}, ObjectKind::Accelerometer},
        {"beacon", {{"accel_axes_map", "x,y,z"}}, ObjectKind::Accelerometer},
    };
    for (const auto& row : rows) {
        INFO(row.section << " " << row.body.dump());
        CHECK(classify_section(row.section, row.body).kind == row.kind);
    }
    CHECK(classify_section("beacon", {{"accel_scale", 1}}).chip ==
          static_cast<uint8_t>(AccelSensorType::LIS2DW));
}

namespace {

std::vector<std::string> fields_of(ObjectKind kind) {
    std::vector<std::string> out;
    for (const auto field : status_fields(kind)) {
        out.emplace_back(field);
    }
    return out;
}

} // namespace

TEST_CASE("hw table: value-carrying temperature_sensor objects are not temperature sensors",
          "[hw_object_table]") {
    // Matched in any case: a config section written in lowercase names an object of that case.
    for (const char* name :
         {"temperature_sensor cutValue", "temperature_sensor weightValue",
          "temperature_sensor filamentValue", "temperature_sensor cutvalue",
          "temperature_sensor weightvalue", "temperature_sensor filamentvalue"}) {
        INFO(name);
        CHECK(obj(name).kind == ObjectKind::ValueSensor);
        CHECK(classify_section(name, nlohmann::json::object()).kind == ObjectKind::ValueSensor);
        CHECK(fields_of(obj(name).kind).empty());
    }
    for (const char* name :
         {"temperature_sensor chamber_temp", "temperature_sensor weight_shelf"}) {
        INFO(name);
        CHECK(obj(name).kind == ObjectKind::TemperatureSensor);
        CHECK(classify_section(name, nlohmann::json::object()).kind ==
              ObjectKind::TemperatureSensor);
    }
}

TEST_CASE("hw table: pcb_fan is electronics cooling, other fan_generic stay user fans",
          "[hw_object_table]") {
    CHECK(obj("fan_generic pcb_fan").kind == ObjectKind::ControllerFan);
    CHECK(classify_section("fan_generic pcb_fan", nlohmann::json::object()).kind ==
          ObjectKind::ControllerFan);
    CHECK(obj("fan_generic chamber_fan").kind == ObjectKind::GenericFan);
    CHECK(obj("fan_generic fanM106").kind == ObjectKind::GenericFan);
}
