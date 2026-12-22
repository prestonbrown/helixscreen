// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "sensor_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

TEST_CASE_METHOD(LVGLTestFixture, "SensorState tracks sensors", "[sensor_state]") {
    auto& state = SensorState::instance();
    const std::vector<SensorInfo> sensors = {
        {"tasmota_power", "Tasmota Power Meter", "MQTT", {"power", "voltage", "current", "energy"}},
        {"temp_probe", "Chamber Probe", "DS18B20", {"temperature"}},
    };
    state.set_sensors(sensors);

    CHECK(state.sensor_ids().size() == 2);
    CHECK(state.energy_sensor_ids() == std::vector<std::string>{"tasmota_power"});
    CHECK(SensorState::is_energy_sensor(sensors[0]));
    CHECK_FALSE(SensorState::is_energy_sensor(sensors[1]));

    SubjectLifetime lt;
    for (const auto& sensor : sensors) {
        for (const auto& key : sensor.value_keys) {
            auto* subject = state.get_value_subject(sensor.id, key, lt);
            REQUIRE(subject != nullptr);
            CHECK(lv_subject_get_int(subject) == 0);
        }
    }
    CHECK(state.get_value_subject("nonexistent", "power", lt) == nullptr);
    CHECK(state.get_value_subject("tasmota_power", "nonexistent", lt) == nullptr);

    const auto info = state.get_sensor_info("tasmota_power");
    REQUIRE(info.has_value());
    CHECK(info->friendly_name == "Tasmota Power Meter");
    CHECK(info->type == "MQTT");
    CHECK(info->value_keys.size() == 4);
    CHECK_FALSE(state.get_sensor_info("nonexistent").has_value());

    // A re-discovery replaces the sensors, and deinit clears them.
    state.set_sensors({{"new_sensor", "New Sensor", "BME280", {"humidity"}}});
    CHECK(state.sensor_ids().size() == 1);
    CHECK(state.get_value_subject("tasmota_power", "power", lt) == nullptr);
    CHECK(state.get_value_subject("new_sensor", "humidity", lt) != nullptr);

    state.deinit_subjects();
    CHECK(state.sensor_ids().empty());
    CHECK(state.get_value_subject("new_sensor", "humidity", lt) == nullptr);
}

TEST_CASE("SensorState stores centi-units and formats them", "[sensor_state]") {
    struct Row {
        const char* key;
        double value;
        int stored;
        const char* text;
    };
    const Row rows[] = {
        {"power", 15.2, 1520, "15.2 W"},
        {"power", 0.0, 0, "0.0 W"},
        {"voltage", 230.1, 23010, "230 V"},
        // Current is stored in centi-milliamps and shown in mA or A.
        {"current", 0.065, 6500, "65.0 mA"},
        {"current", 1.2, 120000, "1.20 A"},
        {"current", 0.001, 100, "1.0 mA"},
        {"energy", 42.5, 4250, "42.5 kWh"},
    };
    for (const Row& row : rows) {
        INFO(row.key << " " << row.value);
        CHECK(SensorState::to_centi_units(row.key, row.value) == row.stored);
        CHECK(SensorState::format_value(row.key, row.stored) == row.text);
    }
}

namespace {

/// Mock API wired to a mock client, subscribed to notify_sensor_update.
struct SensorStateFeed {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState printer_state;
    std::unique_ptr<MoonrakerAPIMock> api;

    SensorStateFeed() {
        printer_state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, printer_state);
        SensorState::instance().subscribe(*api);
    }
    ~SensorStateFeed() {
        SensorState::instance().unsubscribe(*api);
    }
    void notify(const json& values) {
        client.dispatch_method_callback(
            "notify_sensor_update",
            {{"method", "notify_sensor_update"}, {"params", json::array({values})}});
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

const std::vector<SensorInfo> kTwoMeters = {
    {"meter_a", "Meter A", "INA219", {"power", "voltage"}},
    {"meter_b", "Meter B", "MQTT", {"power"}},
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "SensorState applies notify_sensor_update on the main thread",
                 "[sensor_state]") {
    SensorStateFeed feed;
    auto& state = SensorState::instance();
    state.set_sensors(kTwoMeters);

    SensorStateFeed::drain(); // set_sensors' own refresh must not mask the notify path
    SubjectLifetime lt;
    auto* power = state.get_value_subject("meter_a", "power", lt);
    REQUIRE(power != nullptr);

    feed.notify({{"meter_a", {{"power", 15.2}, {"voltage", 230.0}}}, {"ghost", {{"power", 1.0}}}});
    CHECK(lv_subject_get_int(power) == 0);
    SensorStateFeed::drain();
    CHECK(lv_subject_get_int(power) == 1520);
    CHECK(lv_subject_get_int(state.get_value_subject("meter_a", "voltage", lt)) == 23000);
    CHECK(state.get_value_subject("ghost", "power", lt) == nullptr);

    state.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "SensorState notify after deinit is dropped", "[sensor_state]") {
    SensorStateFeed feed;
    auto& state = SensorState::instance();
    state.set_sensors(kTwoMeters);

    feed.notify({{"meter_a", {{"power", 99.0}}}});
    state.deinit_subjects();
    SensorStateFeed::drain();

    CHECK(state.sensor_ids().empty());
    SubjectLifetime lt;
    CHECK(state.get_value_subject("meter_a", "power", lt) == nullptr);

    state.set_sensors(kTwoMeters);
    CHECK(lv_subject_get_int(state.get_value_subject("meter_a", "power", lt)) == 0);
    SensorStateFeed::drain();
    CHECK(lv_subject_get_int(state.get_value_subject("meter_a", "power", lt)) == 0);

    state.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "SensorState reconnect with fewer sensors removes their subjects",
                 "[sensor_state]") {
    auto& state = SensorState::instance();
    state.set_sensors(kTwoMeters);

    SubjectLifetime kept_lt;
    SubjectLifetime gone_lt;
    auto* kept = state.get_value_subject("meter_a", "power", kept_lt);
    REQUIRE(kept != nullptr);
    REQUIRE(state.get_value_subject("meter_b", "power", gone_lt) != nullptr);
    REQUIRE(state.get_value_subject("meter_a", "voltage", kept_lt) != nullptr);
    SubjectLifetime voltage_lt;
    state.get_value_subject("meter_a", "voltage", voltage_lt);

    state.set_sensors({{"meter_a", "Meter A", "INA219", {"power"}}});

    CHECK(state.sensor_ids() == std::vector<std::string>{"meter_a"});
    CHECK(state.sensor_count() == 1);
    CHECK_FALSE(*gone_lt);
    CHECK_FALSE(*voltage_lt);
    SubjectLifetime lt;
    CHECK(state.get_value_subject("meter_b", "power", lt) == nullptr);
    CHECK(state.get_value_subject("meter_a", "voltage", lt) == nullptr);
    CHECK(state.get_value_subject("meter_a", "power", lt) == kept);
    CHECK_FALSE(state.get_sensor_info("meter_b").has_value());

    state.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "SensorState set_sensors applies initial values at once",
                 "[sensor_state]") {
    auto& state = SensorState::instance();
    state.set_sensors(kTwoMeters, {{"meter_a", {{"power", 15.2}, {"voltage", 230.1}}},
                                   {"meter_b", {{"power", "n/a"}}}});

    SubjectLifetime lt;
    CHECK(lv_subject_get_int(state.get_value_subject("meter_a", "power", lt)) == 1520);
    CHECK(lv_subject_get_int(state.get_value_subject("meter_a", "voltage", lt)) == 23010);
    CHECK(lv_subject_get_int(state.get_value_subject("meter_b", "power", lt)) == 0);

    state.deinit_subjects();
}
