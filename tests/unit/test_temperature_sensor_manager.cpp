// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/sensor_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "device_display_name.h"
#include "notice.h"
#include "printer_discovery.h"
#include "temp_graph_series_policy.h"
#include "temperature_sensor_manager.h"
#include "temperature_sensor_types.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::sensors;
using json = nlohmann::json;

// Test Access

namespace helix::sensors {
class TemperatureSensorManagerTestAccess {
  public:
    static void reset(TemperatureSensorManager& obj) {
        SensorManagerTestAccess::reconcile(obj, {});
        obj.set_sync_mode(true);
        obj.deinit_subjects();
    }

    static size_t temp_subject_count(TemperatureSensorManager& obj) {
        return obj.temp_subjects_.size();
    }

    static size_t target_subject_count(TemperatureSensorManager& obj) {
        return obj.target_subjects_.size();
    }
};
} // namespace helix::sensors

// Test Fixture

class TemperatureSensorTestFixture : public LVGLTestFixture {
  public:
    TemperatureSensorTestFixture() {
        // Reset state for test isolation first (clears subjects)
        TemperatureSensorManagerTestAccess::reset(mgr());

        // Initialize subjects after reset
        mgr().init_subjects();
    }

    ~TemperatureSensorTestFixture() {
        // Refreshes the test queued run while the subjects are alive.
        helix::ui::UpdateQueue::instance().drain_until_empty();
        // Reset after each test
        TemperatureSensorManagerTestAccess::reset(mgr());
    }

  protected:
    TemperatureSensorManager& mgr() {
        return TemperatureSensorManager::instance();
    }

    // Helper to discover standard test sensors
    void discover_test_sensors() {
        std::vector<std::string> sensors = {"temperature_sensor mcu_temp",
                                            "temperature_sensor raspberry_pi",
                                            "temperature_fan exhaust_fan"};
        mgr().discover(helix::test::discovery_of(sensors));
    }

    // Helper to simulate Moonraker status update for a temperature sensor
    void update_sensor_temp(const std::string& klipper_name, float temperature, float target = 0.0f,
                            float speed = 0.0f) {
        json status;
        status[klipper_name]["temperature"] = temperature;
        if (target > 0.0f) {
            status[klipper_name]["target"] = target;
        }
        if (speed > 0.0f) {
            status[klipper_name]["speed"] = speed;
        }
        mgr().update_from_status(status);
    }

  private:
};

TEST_CASE_METHOD(TemperatureSensorTestFixture, "TemperatureSensorManager - discovery",
                 "[temperature][discovery]") {
    lv_subject_t* count = mgr().count_subject();
    REQUIRE(lv_subject_get_int(count) == 0);

    // The real heaters, switches, weights and unrelated objects are no sensors.
    mgr().discover(helix::test::discovery_of(
        {"temperature_sensor mcu_temp", "temperature_fan exhaust_fan", "extruder", "extruder1",
         "heater_bed", "filament_switch_sensor runout", "temperature_sensor cutValue",
         "temperature_sensor weightValue", "temperature_sensor filamentValue"}));
    std::map<std::string, TemperatureSensorConfig> found;
    for (const auto& c : mgr().get_sensors())
        found[c.klipper_name] = c;
    REQUIRE(found.size() == 2);
    CHECK(lv_subject_get_int(count) == 2);
    const auto& mcu = found.at("temperature_sensor mcu_temp");
    CHECK(mcu.sensor_name == "mcu_temp");
    CHECK(mcu.type == TemperatureSensorType::TEMPERATURE_SENSOR);
    CHECK(mcu.enabled);
    const auto& fan = found.at("temperature_fan exhaust_fan");
    CHECK(fan.sensor_name == "exhaust_fan");
    CHECK(fan.type == TemperatureSensorType::TEMPERATURE_FAN);

    mgr().discover(helix::test::discovery_of({"temperature_sensor raspberry_pi"}));
    REQUIRE(mgr().sensor_count() == 1);
    CHECK(mgr().get_sensors()[0].sensor_name == "raspberry_pi");
    CHECK(lv_subject_get_int(count) == 1);

    mgr().discover({});
    CHECK(mgr().sensor_count() == 0);
    CHECK(lv_subject_get_int(count) == 0);
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - names give each sensor its role and sort place",
                 "[temperature][roles][sorting]") {
    struct Row {
        const char* name;
        TemperatureSensorRole role;
        int priority;
    };
    const Row rows[] = {
        {"random_sensor", TemperatureSensorRole::AUXILIARY, 100},
        {"mcu_temp", TemperatureSensorRole::MCU, 10},
        {"chamber_temp", TemperatureSensorRole::CHAMBER, 0},
        {"raspberry_pi", TemperatureSensorRole::HOST, 20},
        {"host_temp", TemperatureSensorRole::HOST, 20},
        {"my_raspberry_sensor", TemperatureSensorRole::HOST, 20},
    };
    std::vector<std::string> objects;
    for (const Row& row : rows)
        objects.push_back(std::string("temperature_sensor ") + row.name);
    mgr().discover(helix::test::discovery_of(objects));

    const auto sorted = mgr().get_sensors_sorted();
    REQUIRE(sorted.size() == std::size(rows));
    for (size_t i = 1; i < sorted.size(); ++i)
        CHECK(sorted[i - 1].priority <= sorted[i].priority);
    for (const Row& row : rows) {
        INFO(row.name);
        const auto it = std::find_if(sorted.begin(), sorted.end(),
                                     [&](const auto& c) { return c.sensor_name == row.name; });
        REQUIRE(it != sorted.end());
        CHECK(it->role == row.role);
        CHECK(it->priority == row.priority);
    }
}

TEST_CASE_METHOD(TemperatureSensorTestFixture, "TemperatureSensorManager - state updates",
                 "[temperature][state]") {
    discover_test_sensors();
    lv_subject_t* temp = mgr().get_temp_subject("temperature_fan exhaust_fan");
    REQUIRE(temp != nullptr);

    mgr().update_from_status({{"temperature_fan exhaust_fan",
                               {{"temperature", 25.5}, {"target", 40.0}, {"speed", 0.65}}},
                              {"temperature_sensor unknown", {{"temperature", 50.0}}}});

    auto state = mgr().get_sensor_state("temperature_fan exhaust_fan");
    REQUIRE(state.has_value());
    CHECK(state->temperature == Catch::Approx(25.5f));
    CHECK(state->target == Catch::Approx(40.0f));
    CHECK(state->speed == Catch::Approx(0.65f));
    CHECK(lv_subject_get_int(temp) == 255); // decidegrees
    CHECK(mgr().sensor_count() == 3);
}

// heater_generic objects

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - heater_generic is a sensor with a target",
                 "[temperature][heater_generic]") {
    mgr().discover(helix::test::discovery_of(
        {"heater_generic filament_dryer", "temperature_sensor mcu_temp"}));

    auto state_of = [&](const std::string& name) {
        for (const auto& c : mgr().get_sensors())
            if (c.klipper_name == name)
                return std::optional<TemperatureSensorConfig>(c);
        return std::optional<TemperatureSensorConfig>();
    };
    auto dryer = state_of("heater_generic filament_dryer");
    REQUIRE(dryer.has_value());
    REQUIRE(dryer->type == TemperatureSensorType::HEATER_GENERIC);
    REQUIRE(dryer->sensor_name == "filament_dryer");
    REQUIRE(dryer->role == TemperatureSensorRole::AUXILIARY);
    REQUIRE(klipper_object_has_target("heater_generic filament_dryer"));
    REQUIRE(klipper_object_has_target("temperature_fan exhaust"));
    REQUIRE_FALSE(klipper_object_has_target("temperature_sensor mcu_temp"));

    update_sensor_temp("heater_generic filament_dryer", 48.5f, 55.0f);

    SubjectLifetime temp_lt;
    SubjectLifetime target_lt;
    lv_subject_t* temp = mgr().get_temp_subject("heater_generic filament_dryer", temp_lt);
    lv_subject_t* target = mgr().get_target_subject("heater_generic filament_dryer", target_lt);
    REQUIRE(temp != nullptr);
    REQUIRE(target != nullptr);
    REQUIRE(target_lt);
    REQUIRE(lv_subject_get_int(temp) == 485);
    REQUIRE(lv_subject_get_int(target) == 550);
    REQUIRE(mgr().get_target_subject("heater_generic nope", target_lt) == nullptr);
}

TEST_CASE_METHOD(
    TemperatureSensorTestFixture,
    "TemperatureSensorManager - the chamber override moves CHAMBER only onto what exists",
    "[temperature][heater_generic][chamber][logging]") {
    using Role = TemperatureSensorRole;
    struct Row {
        const char* name;
        std::map<std::string, Role> roles; // the sensors discovered, and their roles after
        const char* sensor;
        const char* heater;
    };
    const Row rows[] = {
        // No "chamber" in the heater's name: only the override can tell it is the chamber's.
        {"a chamber choice that exists",
         {{"heater_generic enclosure_heat", Role::CHAMBER},
          {"temperature_sensor chamber", Role::CHAMBER},
          {"heater_generic filament_dryer", Role::AUXILIARY}},
         "temperature_sensor chamber",
         "heater_generic enclosure_heat"},
        // The incumbent is not demoted with nothing promoted.
        {"a choice that is gone",
         {{"temperature_fan chamber_fan", Role::CHAMBER},
          {"temperature_sensor mcu_temp", Role::MCU}},
         "temperature_sensor chamber_temp",
         ""},
        // The chamber heater still leaves the auxiliary list, or it is graphed twice.
        {"a gone sensor with a heater",
         {{"heater_generic enclosure_heat", Role::CHAMBER},
          {"temperature_sensor mcu_temp", Role::MCU}},
         "temperature_sensor gone",
         "heater_generic enclosure_heat"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        TemperatureSensorManagerTestAccess::reset(mgr());
        mgr().init_subjects();
        std::vector<std::string> objects;
        for (const auto& [object, role] : row.roles)
            objects.push_back(object);
        mgr().discover(helix::test::discovery_of(objects));

        helix::LogCapture log;
        mgr().apply_chamber_sensor_override(row.sensor, row.heater);

        for (const auto& c : mgr().get_sensors()) {
            INFO(c.klipper_name);
            CHECK(c.role == row.roles.at(c.klipper_name));
        }
        // A stale saved name holds on every discovery pass: debug, not news.
        if (std::string(row.name) == "a choice that is gone") {
            const auto levels = log.levels_for("Chamber override");
            REQUIRE(levels.size() == 1);
            CHECK(levels[0] == spdlog::level::debug);
        }
    }
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - a heater is named apart from a same-named sensor",
                 "[temperature][heater_generic]") {
    // Pickers and the settings list show display names only, so a chamber
    // heater and a chamber thermistor must not both read "Chamber ...".
    mgr().discover(helix::test::discovery_of(
        {"heater_generic chamber", "temperature_sensor chamber", "heater_generic filament_dryer"}));

    std::map<std::string, std::string> names;
    for (const auto& c : mgr().get_sensors())
        names[c.klipper_name] = c.display_name;

    CHECK(names["heater_generic chamber"] == "Chamber Heater");
    CHECK(names["heater_generic filament_dryer"] == "Filament Dryer Heater");
    CHECK(names["heater_generic chamber"] != names["temperature_sensor chamber"]);
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - sensors are listed by object kind, not by name",
                 "[temperature][discovery][humidity]") {
    mgr().discover(helix::test::discovery_of(
        {"extruder", "heater_bed", "heater_generic chamber", "heater_generic filament_dryer",
         "temperature_sensor extruder_board", "temperature_sensor heater_bed_ambient",
         "bme280 chamber", "aht20_f box"}));

    std::map<std::string, TemperatureSensorConfig> listed;
    for (const auto& c : mgr().get_sensors())
        listed[c.klipper_name] = c;
    std::set<std::string> names;
    for (const auto& [name, config] : listed)
        names.insert(name);
    // The real heaters stay out; a sensor merely named like one is in.
    CHECK(names == std::set<std::string>{"aht20_f box", "bme280 chamber", "heater_generic chamber",
                                         "heater_generic filament_dryer",
                                         "temperature_sensor extruder_board",
                                         "temperature_sensor heater_bed_ambient"});
    CHECK(mgr().get_temp_subject("temperature_sensor extruder_board") != nullptr);
    CHECK(mgr().get_temp_subject("extruder") == nullptr);
    // Humidity chips are temperature sensors.
    CHECK(listed["bme280 chamber"].type == TemperatureSensorType::TEMPERATURE_SENSOR);
    CHECK(listed["bme280 chamber"].role == TemperatureSensorRole::CHAMBER);
    CHECK(listed["aht20_f box"].role == TemperatureSensorRole::AUXILIARY);
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - a humidity chip's temperature names its chip",
                 "[temperature][display][humidity]") {
    auto name_of = [this](const std::string& klipper_name) {
        for (const auto& s : mgr().get_sensors()) {
            if (s.klipper_name == klipper_name) {
                return s.display_name;
            }
        }
        return std::string("<missing>");
    };

    // A chip alone still names its chip, on the Settings row too.
    mgr().discover(helix::test::discovery_of({"bme280 chamber"}));
    CHECK(name_of("bme280 chamber") == "Chamber Temperature (BME280)");
    CHECK(mgr().row(0).name == "Chamber Temperature (BME280)");

    // A thermistor keeps its plain name and reads apart from a chip of that name.
    mgr().discover(
        helix::test::discovery_of({"temperature_sensor chamber", "bme280 chamber", "aht20_f box"}));
    CHECK(name_of("temperature_sensor chamber") == "Chamber Temperature");
    CHECK(name_of("bme280 chamber") == "Chamber Temperature (BME280)");
    CHECK(name_of("aht20_f box") == "Box Temperature (AHT20-F)");
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - a bme280 status frame updates its temperature",
                 "[temperature][state][humidity]") {
    mgr().discover(helix::test::discovery_of({"bme280 chamber"}));

    json status;
    status["bme280 chamber"] = {{"temperature", 27.5}, {"humidity", 41.0}, {"pressure", 1002.0}};
    mgr().update_from_status(status);

    lv_subject_t* temp = mgr().get_temp_subject("bme280 chamber");
    REQUIRE(temp != nullptr);
    CHECK(lv_subject_get_int(temp) == 275);
    auto state = mgr().get_sensor_state("bme280 chamber");
    REQUIRE(state.has_value());
    CHECK(state->temperature == Catch::Approx(27.5f));
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - roles are by name, never offered, never exclusive",
                 "[temperature][roles]") {
    mgr().discover(helix::test::discovery_of({"tmc2240 stepper_x", "tmc2209 stepper_y",
                                              "temperature_sensor chamber",
                                              "temperature_sensor chamber_temp"}));

    CHECK(mgr().offered_roles().empty());

    std::map<std::string, TemperatureSensorConfig> by_name;
    for (const auto& c : mgr().get_sensors())
        by_name[c.klipper_name] = c;
    CHECK(by_name["tmc2240 stepper_x"].role == TemperatureSensorRole::STEPPER_DRIVER);
    CHECK(by_name["tmc2240 stepper_x"].priority == 30);
    // A driver without a temperature is no temperature sensor.
    CHECK(by_name.count("tmc2209 stepper_y") == 0);
    CHECK(by_name["temperature_sensor chamber"].role == TemperatureSensorRole::CHAMBER);
    CHECK(by_name["temperature_sensor chamber_temp"].role == TemperatureSensorRole::CHAMBER);

    // Setting CHAMBER on a third sensor does not take it from the others.
    mgr().discover(helix::test::discovery_of({"temperature_sensor a", "temperature_sensor b"}));
    mgr().set_role("temperature_sensor a", static_cast<uint8_t>(TemperatureSensorRole::CHAMBER));
    mgr().set_role("temperature_sensor b", static_cast<uint8_t>(TemperatureSensorRole::CHAMBER));
    for (const auto& c : mgr().get_sensors())
        CHECK(c.role == TemperatureSensorRole::CHAMBER);
}

// Per-sensor subject lifetime

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - a vanished sensor's subjects are removed and expire",
                 "[temperature][subjects][lifetime]") {
    mgr().discover(
        helix::test::discovery_of({"temperature_sensor keep", "temperature_sensor gone"}));

    SubjectLifetime gone_lt;
    SubjectLifetime keep_lt;
    REQUIRE(mgr().get_temp_subject("temperature_sensor gone", gone_lt) != nullptr);
    REQUIRE(mgr().get_temp_subject("temperature_sensor keep", keep_lt) != nullptr);
    REQUIRE(gone_lt);
    REQUIRE(*gone_lt);
    CHECK(TemperatureSensorManagerTestAccess::temp_subject_count(mgr()) == 2);
    CHECK(TemperatureSensorManagerTestAccess::target_subject_count(mgr()) == 2);

    mgr().discover(helix::test::discovery_of({"temperature_sensor keep"}));

    CHECK_FALSE(*gone_lt);
    CHECK(*keep_lt);
    CHECK(mgr().get_temp_subject("temperature_sensor gone") == nullptr);
    SubjectLifetime unused;
    CHECK(mgr().get_target_subject("temperature_sensor gone", unused) == nullptr);
    CHECK(TemperatureSensorManagerTestAccess::temp_subject_count(mgr()) == 1);
    CHECK(TemperatureSensorManagerTestAccess::target_subject_count(mgr()) == 1);
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - deinit expires every sensor lifetime before freeing",
                 "[temperature][subjects][lifetime]") {
    mgr().discover(helix::test::discovery_of({"heater_generic dryer"}));

    SubjectLifetime temp_lt;
    SubjectLifetime target_lt;
    REQUIRE(mgr().get_temp_subject("heater_generic dryer", temp_lt) != nullptr);
    REQUIRE(mgr().get_target_subject("heater_generic dryer", target_lt) != nullptr);
    REQUIRE(*temp_lt);
    CHECK(target_lt == temp_lt);

    mgr().deinit_subjects();

    CHECK_FALSE(*temp_lt);
    CHECK_FALSE(*target_lt);
    CHECK(mgr().get_temp_subject("heater_generic dryer") == nullptr);

    // Subjects come back on the next init for the sensors that remain.
    mgr().init_subjects();
    CHECK(mgr().get_temp_subject("heater_generic dryer") != nullptr);
}

// MCU and host by sensor_type, stepper driver overtemperature

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - a sensor_type names the MCU and host sensors",
                 "[temperature][roles]") {
    PrinterDiscovery hw = helix::test::discovery_of(
        {"temperature_sensor EBBCan", "temperature_sensor cpu", "temperature_sensor hotbox",
         "temperature_sensor chamber_probe"});
    hw.parse_config_keys(
        {{"temperature_sensor EBBCan", {{"sensor_type", "temperature_mcu"}}},
         {"temperature_sensor cpu", {{"sensor_type", "Temperature_Host"}}},
         {"temperature_sensor hotbox", {{"sensor_type", "Generic 3950"}}},
         // A sensor_type never takes a name-derived CHAMBER away.
         {"temperature_sensor chamber_probe", {{"sensor_type", "temperature_mcu"}}}});
    mgr().discover(hw);

    std::map<std::string, TemperatureSensorRole> roles;
    for (const auto& c : mgr().get_sensors())
        roles[c.klipper_name] = c.role;
    CHECK(roles["temperature_sensor EBBCan"] == TemperatureSensorRole::MCU);
    CHECK(roles["temperature_sensor cpu"] == TemperatureSensorRole::HOST);
    CHECK(roles["temperature_sensor hotbox"] == TemperatureSensorRole::AUXILIARY);
    CHECK(roles["temperature_sensor chamber_probe"] == TemperatureSensorRole::CHAMBER);
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "TemperatureSensorManager - a driver overtemperature raises one notice per rise",
                 "[temperature][driver_overtemp]") {
    helix::test::ScopedNoticeCapture notices;

    mgr().discover(helix::test::discovery_of({"tmc2209 stepper_z", "tmc2240 stepper_x"}));
    auto frame = [this](const char* driver, json drv_status) {
        mgr().update_from_status({{driver, {{"drv_status", std::move(drv_status)}}}});
    };

    frame("tmc2209 stepper_z", {{"cs_actual", 16}});
    CHECK(notices.all().empty());

    frame("tmc2209 stepper_z", {{"cs_actual", 16}, {"otpw", 1}});
    REQUIRE(notices.all().size() == 1);
    CHECK(notices.all()[0].severity == helix::NoticeSeverity::WARNING);
    CHECK(notices.all()[0].message.find("stepper_z") != std::string::npos);

    // Staying hot, or a frame without drv_status, raises nothing more.
    frame("tmc2209 stepper_z", {{"cs_actual", 20}, {"otpw", 1}});
    mgr().update_from_status({{"tmc2240 stepper_x", {{"temperature", 61.0}}}});
    CHECK(notices.all().size() == 1);

    // Clearing re-arms it.
    frame("tmc2209 stepper_z", {{"cs_actual", 16}});
    frame("tmc2209 stepper_z", {{"t120", 1}});
    REQUIRE(notices.all().size() == 2);

    // A shutdown on top of the warning is worse, so it raises again, as an error.
    frame("tmc2209 stepper_z", {{"otpw", 1}, {"ot", 1}});
    REQUIRE(notices.all().size() == 3);
    CHECK(notices.all()[2].severity == helix::NoticeSeverity::ERROR);
    frame("tmc2209 stepper_z", {{"otpw", 1}});
    CHECK(notices.all().size() == 3);

    // A null drv_status (motors off) clears; the TMC2240 reports flags too.
    frame("tmc2209 stepper_z", nullptr);
    frame("tmc2209 stepper_z", {{"otpw", 1}});
    frame("tmc2240 stepper_x", {{"otpw", 1}});
    REQUIRE(notices.all().size() == 5);
    CHECK(notices.all()[4].message.find("stepper_x") != std::string::npos);

    // An object that is not a driver is never read for flags.
    mgr().update_from_status({{"temperature_sensor x", {{"drv_status", {{"ot", 1}}}}}});
    CHECK(notices.all().size() == 5);

    // Another printer with drivers of the same names: its hot driver notifies.
    mgr().discover(helix::test::discovery_of({"tmc2209 stepper_z", "tmc2240 stepper_x"}));
    frame("tmc2209 stepper_z", {{"otpw", 1}});
    CHECK(notices.all().size() == 6);

    // Subjects rebuilt for a new session start with no driver remembered as hot.
    mgr().deinit_subjects();
    mgr().init_subjects();
    frame("tmc2209 stepper_z", {{"otpw", 1}});
    CHECK(notices.all().size() == 7);
}

TEST_CASE_METHOD(TemperatureSensorTestFixture,
                 "Temp graph: driver, MCU and host series start off until the user chooses them",
                 "[temperature][temp_graph_overlay]") {
    mgr().discover(
        helix::test::discovery_of({"tmc2240 stepper_x", "tmc2209 stepper_z",
                                   "temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
                                   "temperature_sensor hotbox", "temperature_sensor chamber"}));
    const auto sensors = mgr().get_sensors_sorted();

    std::map<std::string, TempGraphSensorGroup> graphed;
    for (const auto& s : temp_graph_sensor_series(sensors))
        graphed[s.sensor->klipper_name] = s.group;
    // The chamber is the graph's own chamber series; a driver with no reading has none.
    CHECK(graphed == std::map<std::string, TempGraphSensorGroup>{
                         {"tmc2240 stepper_x", TempGraphSensorGroup::StepperDriver},
                         {"temperature_sensor mcu_temp", TempGraphSensorGroup::Mcu},
                         {"temperature_sensor raspberry_pi", TempGraphSensorGroup::Host},
                         {"temperature_sensor hotbox", TempGraphSensorGroup::Auxiliary}});

    // Every group starts hidden; an opt-in shows only its own group, in every view.
    using G = TempGraphSensorGroup;
    for (G g : {G::StepperDriver, G::Mcu, G::Host, G::Auxiliary})
        CHECK_FALSE(temp_graph_sensor_default_visible(g, {}));
    CHECK(temp_graph_sensor_default_visible(G::StepperDriver, {false, false, true}));
    CHECK_FALSE(temp_graph_sensor_default_visible(G::Mcu, {false, false, true}));
    CHECK(temp_graph_sensor_default_visible(G::Mcu, {true, false, false}));
    CHECK(temp_graph_sensor_default_visible(G::Host, {false, true, false}));
    CHECK_FALSE(temp_graph_sensor_default_visible(G::Auxiliary, {true, true, true}));

    // Drivers turned on in one view, then off in another: reopening the first view
    // re-applies its session toggles, but the remembered setting wins for drivers.
    struct Chip {
        std::string klipper_name;
        bool is_sensor;
        G group;
        bool visible;
    };
    std::vector<Chip> chips{{"tmc2240 stepper_x", true, G::StepperDriver, false},
                            {"temperature_sensor hotbox", true, G::Auxiliary, false}};
    temp_graph_restore_session_toggles(
        chips, {{"tmc2240 stepper_x", true}, {"temperature_sensor hotbox", true}});
    CHECK_FALSE(chips[0].visible);
    CHECK(chips[1].visible);
}

TEST_CASE("Temp graph: a chamber sensor chip is told apart from the chamber heater chip",
          "[temperature][temp_graph_overlay]") {
    // The chamber heater series comes first and keeps the plain name.
    const auto both =
        temp_graph_chip_labels({"Chamber", "Bed", "Chamber Temperature"}, "{} Sensor");
    REQUIRE(both.size() == 3);
    CHECK(both[0] == "Chamber");
    CHECK(both[2] != both[0]);
    CHECK(both[2].find("Chamber") == 0);

    // No collision, no rewording: a lone chamber series and an unrelated sensor.
    const auto alone = temp_graph_chip_labels({"Chamber", "Hotbox Temperature"}, "{} Sensor");
    CHECK(alone[0] == "Chamber");
    CHECK(alone[1] == "Hotbox");

    // A sensor that already carries its chip type never collides.
    const auto chip =
        temp_graph_chip_labels({"Chamber", "Chamber Temperature (BME280)"}, "{} Sensor");
    CHECK(chip[1] == "Chamber Temperature (BME280)");
}
