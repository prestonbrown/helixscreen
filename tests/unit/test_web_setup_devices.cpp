// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_devices.cpp
 * @brief Web Setup's devices: fan names and sensor roles and switches, as the Fans and
 *        Sensors pages show them, changed through those pages' functions, all or nothing,
 *        with a revert that puts exclusive roles back where they were.
 */

#include "ui_settings_sensors.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_sensor_managers.h"
#include "filament_sensor_manager.h"
#include "web_setup_devices.h"
#include "web_setup_settings.h"

#include <map>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

constexpr const char* kRunout = "filament_switch_sensor runout";

struct DevicesFixture : LVGLUITestFixture {
    ScopedSensorManagers sensors{every_kind_discovery()};
    std::map<std::string, std::string> custom;
    std::string printer = "p1";
    DevicesEndpoint endpoint{make_env()};

    DevicesEndpoint::Env make_env() {
        DevicesEndpoint::Env env = app_devices_env();
        env.fans = [this] {
            std::vector<DevicesEndpoint::Fan> out;
            for (const char* object : {"fan", "heater_fan hotend_fan"}) {
                const auto it = custom.find(object);
                out.push_back({object,
                               it == custom.end() || it->second.empty() ? object : it->second,
                               "Part", std::string(object) == "fan"});
            }
            return out;
        };
        env.fan_custom_name = [this](const std::string& o) {
            const auto it = custom.find(o);
            return it == custom.end() ? std::string() : it->second;
        };
        env.rename_fan = [this](const std::string& o, const std::string& n) { custom[o] = n; };
        env.printer_id = [this] { return printer; };
        return env;
    }

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        ScopedSensorManagers::drain();
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }

    static uint8_t runout_role() {
        sensors::SensorEntry e;
        REQUIRE(FilamentSensorManager::instance().find(kRunout, e));
        return e.role;
    }
};

const json* section(const json& j, const std::string& slug) {
    for (const auto& s : j["sensors"]["sections"]) {
        if (s["slug"] == slug) {
            return &s;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(DevicesFixture,
                 "web devices: GET shows the Sensors page's sections, role labels and switches",
                 "[web_setup][web_devices]") {
    int status = 0;
    const json j = call(SetupRoute::GetDevices, "", status);
    REQUIRE(status == 200);
    CHECK(j["fans"]["rows"].size() == 2);
    const json* filament = section(j, "filament");
    REQUIRE(filament != nullptr);
    // The role labels the page's sensor_row declares for the section.
    CHECK((*filament)["roles"] == json::array({"None", "Runout", "Toolhead", "Entry"}));
    CHECK((*filament)["switch"]["key"] == "monitoring");
    CHECK((*filament)["switch"]["label"] ==
          *xml_node_text(read_ui_xml, "sensors_overlay", "switch_master_label"));
    const json* input = section(j, "input");
    REQUIRE(input != nullptr);
    CHECK((*input)["switch"]["key"] == "door_check");
}

TEST_CASE_METHOD(DevicesFixture,
                 "web devices: a role and a switch change through the page's functions, and "
                 "revert puts them back",
                 "[web_setup][web_devices]") {
    auto& filament = FilamentSensorManager::instance();
    const uint8_t role_before = runout_role();
    const auto offered = filament.offered_roles();
    REQUIRE(offered.size() > 2);
    REQUIRE(offered[2] != role_before);
    const bool monitoring_before = filament.is_master_enabled();

    int status = 0;
    const std::string body =
        json{{"sensors", {{"roles", {{kRunout, 2}}}, {"monitoring", !monitoring_before}}},
             {"fans", {{"fan", "Part cooling"}}}}
            .dump();
    call(SetupRoute::ApplyDevices, body, status);
    REQUIRE(status == 200);
    CHECK(runout_role() == offered[2]);
    CHECK(filament.is_master_enabled() == !monitoring_before);
    CHECK(custom["fan"] == "Part cooling");

    call(SetupRoute::RevertDevices, "", status);
    CHECK(status == 200);
    CHECK(runout_role() == role_before);
    CHECK(filament.is_master_enabled() == monitoring_before);
    CHECK(custom["fan"].empty());
}

TEST_CASE_METHOD(DevicesFixture, "web devices: one change outside the page's rules refuses all",
                 "[web_setup][web_devices]") {
    const uint8_t role_before = runout_role();
    std::string many = R"({"fans":{)";
    for (size_t i = 0; i <= kMaxDeviceChanges; ++i) {
        many += (i ? "," : "") + std::string("\"fan ") + std::to_string(i) + "\":\"x\"";
    }
    many += "}}";
    const std::vector<std::pair<const char*, std::string>> refused = {
        {"an unknown sensor", R"({"sensors":{"roles":{"filament_switch_sensor nope":1}}})"},
        {"a role past the offered ones",
         R"({"sensors":{"roles":{"filament_switch_sensor runout":9}}})"},
        {"a switch as text", R"({"sensors":{"toggles":{"filament_switch_sensor runout":"on"}}})"},
        {"an unknown fan", R"({"fans":{"fan nope":"x"}})"},
        {"a fan name with a control character", "{\"fans\":{\"fan\":\"a\\u0007b\"}}"},
        {"too many changes", many},
    };
    int status = 0;
    for (const auto& [what, body] : refused) {
        CAPTURE(what);
        // A valid change rides along, so all-or-nothing is what keeps it out.
        json j = json::parse(body, nullptr, false);
        REQUIRE(j.is_object());
        j["sensors"]["monitoring"] = !FilamentSensorManager::instance().is_master_enabled();
        const bool monitoring = FilamentSensorManager::instance().is_master_enabled();
        const json answer = call(SetupRoute::ApplyDevices, j.dump(), status);
        CHECK(status == 400);
        if (std::string(what) == "too many changes") {
            CHECK(answer["error"].get<std::string>().find("at most") != std::string::npos);
        }
        CHECK(FilamentSensorManager::instance().is_master_enabled() == monitoring);
    }
    CHECK(runout_role() == role_before);
    CHECK(custom.empty());
}

TEST_CASE_METHOD(DevicesFixture, "web devices: a revert belongs to the printer it was made on",
                 "[web_setup][web_devices]") {
    int status = 0;
    call(SetupRoute::ApplyDevices, R"({"fans":{"fan":"Part cooling"}})", status);
    REQUIRE(status == 200);
    printer = "p2";
    call(SetupRoute::RevertDevices, "", status);
    CHECK(status == 409);
    CHECK(custom["fan"] == "Part cooling");
}

TEST_CASE_METHOD(DevicesFixture,
                 "web devices: revert leaves what the screen changed since, and says so",
                 "[web_setup][web_devices]") {
    auto& filament = FilamentSensorManager::instance();
    const uint8_t role_before = runout_role();
    const bool monitoring_before = filament.is_master_enabled();
    int status = 0;
    const std::string body =
        json{{"sensors", {{"roles", {{kRunout, 2}}}, {"monitoring", !monitoring_before}}},
             {"fans", {{"fan", "Part cooling"}}}}
            .dump();
    call(SetupRoute::ApplyDevices, body, status);
    REQUIRE(status == 200);

    // The screen, after the browser: another role, the switch back, another name.
    REQUIRE(settings::apply_sensor_role(filament, kRunout, 3));
    const uint8_t screen_role = runout_role();
    REQUIRE(screen_role != role_before);
    settings::apply_filament_monitoring(monitoring_before);
    custom["fan"] = "Screen name";

    const json j = call(SetupRoute::RevertDevices, "", status);
    CHECK(status == 200);
    CHECK(runout_role() == screen_role);
    CHECK(custom["fan"] == "Screen name");
    std::set<std::string> changed;
    for (const auto& c : j["changed_on_device"]) {
        changed.insert(c.get<std::string>());
    }
    CHECK(changed == std::set<std::string>{kRunout, "fan", "monitoring"});
}

TEST_CASE_METHOD(DevicesFixture, "web devices: revert skips every sensor gone since",
                 "[web_setup][web_devices]") {
    int status = 0;
    call(SetupRoute::ApplyDevices, json{{"sensors", {{"roles", {{kRunout, 2}}}}}}.dump(), status);
    REQUIRE(status == 200);
    FilamentSensorManager::instance().discover(PrinterDiscovery{});
    ScopedSensorManagers::drain();
    const json j = call(SetupRoute::RevertDevices, "", status);
    CHECK(status == 200);
    CHECK(j["skipped"] == json::array({kRunout}));
}
