// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_types.h"
#include "../../include/power_device_parse.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

// The parser MoonrakerAPI::get_power_devices() runs on every device_power reply
// (src/api/moonraker_api_power.cpp). Called directly rather than restated here,
// so a change to the shape rules cannot pass this file by.
using helix::parse_power_devices;

TEST_CASE("Power device parsing reads each named array element", "[power][parsing][moonraker]") {
    // Moonraker returns devices as an array, not an object; the "device" field names
    // each one (prestonbrown/helixscreen#466).
    struct Row {
        const char* name;
        const char* reply;
        const char* devices; ///< "device|type|status|locked;" per parsed device
    };
    const Row rows[] = {
        {"named elements", R"({"result": {"devices": [
             {"device": "Printer", "status": "on", "type": "homeassistant",
              "locked_while_printing": true},
             {"device": "Automatic Power Off", "status": "off", "type": "klipper_device",
              "locked_while_printing": false}]}})",
         "Printer|homeassistant|on|1;Automatic Power Off|klipper_device|off|0;"},
        {"empty list", R"({"result": {"devices": []}})", ""},
        {"no name, or an empty one", R"({"result": {"devices": [
             {"device": "valid_device", "status": "on", "type": "gpio"},
             {"status": "off", "type": "gpio"},
             {"device": "", "status": "off", "type": "gpio"}]}})",
         "valid_device|gpio|on|0;"},
        {"no result", R"({"error": "not found"})", ""},
        // nlohmann's .value() throws on a null, which would lose every device in the reply.
        {"null fields", R"({"result": {"devices": [
             {"device": "printer", "status": null, "type": null, "locked_while_printing": null},
             {"device": "lamp", "status": "on", "type": "gpio"}]}})",
         "printer|unknown|off|0;lamp|gpio|on|0;"},
        // Iterating an object hands back keys, so devices would be named after them.
        {"object instead of a list",
         R"({"result": {"devices": {"printer": {"status": "on", "type": "gpio"}}}})", ""},
        {"elements that are not objects", R"({"result": {"devices": ["printer", 42, null,
             {"device": "lamp", "status": "on", "type": "gpio"}]}})",
         "lamp|gpio|on|0;"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::string got;
        for (const auto& d : parse_power_devices(json::parse(row.reply))) {
            got += d.device + "|" + d.type + "|" + d.status + "|" +
                   (d.locked_while_printing ? "1;" : "0;");
        }
        CHECK(got == row.devices);
    }
}

// bound_services from server.config (prestonbrown/helixscreen#2076)

TEST_CASE("Power devices bound to Klipper are read from server.config",
          "[power][parsing][moonraker]") {
    using helix::parse_klipper_bound_power_devices;
    using Names = std::vector<std::string>;

    SECTION("only sections naming a Klipper service count") {
        const json reply = json::parse(R"({"result": {"config": {
            "power": {},
            "power printer": {"bound_services": ["klipper"]},
            "power light": {"bound_services": ["crowsnest"]},
            "power spare": {"type": "gpio"},
            "power old": {"bound_service": "klipper"},
            "powerline": {"bound_services": ["klipper"]},
            "job_queue": {"bound_services": ["klipper"]}
        }}})");
        auto bound = parse_klipper_bound_power_devices(reply);
        std::sort(bound.begin(), bound.end());
        CHECK(bound == Names{"old", "printer"});
    }
    SECTION("malformed replies read as unbound") {
        for (const char* text :
             {R"({})", R"({"result": []})", R"({"result": {"config": 3}})",
              R"({"result": {"config": {"power a": {"bound_services": "klipper"}}}})",
              R"({"result": {"config": {"power a": {"bound_services": [1, null]}}}})",
              R"({"result": {"config": {"power a": 7}}})"}) {
            CAPTURE(text);
            CHECK(parse_klipper_bound_power_devices(json::parse(text)).empty());
        }
    }
    SECTION("service names") {
        using helix::is_klipper_service_name;
        CHECK(is_klipper_service_name("klipper"));
        CHECK(is_klipper_service_name("klipper.service"));
        CHECK(is_klipper_service_name("klipper-1"));
        CHECK(is_klipper_service_name("klipper-1.service"));
        CHECK_FALSE(is_klipper_service_name("klipper_mcu"));
        CHECK_FALSE(is_klipper_service_name("klipperscreen"));
        CHECK_FALSE(is_klipper_service_name("moonraker"));
        CHECK_FALSE(is_klipper_service_name(""));
    }
}
