// SPDX-License-Identifier: GPL-3.0-or-later

#include "accel_sensor_types.h"
#include "hardware_object_table.h"
#include "humidity_sensor_types.h"
#include "probe_sensor_types.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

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
