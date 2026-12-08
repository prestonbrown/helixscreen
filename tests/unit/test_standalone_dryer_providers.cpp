// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_standalone_dryer_providers.cpp
 * @brief The native provider table: the ff_vds row's subscription, status mapping and commands.
 */

#include "core/update_queue.h"
#include "printer_discovery.h"
#include "standalone_dryer_providers.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::standalone_dryer;
using nlohmann::json;

namespace {

PrinterDiscovery discovery_with_vds() {
    PrinterDiscovery hw;
    hw.set_printer_objects({"toolhead", "ff_vds"});
    return hw;
}

DryerReading read(const json& frame) {
    auto r = read_status("ff_vds", frame);
    REQUIRE(r.has_value());
    return *r;
}

const ZoneReading* zone(const DryerReading& r, const std::string& id) {
    for (const auto& [zid, z] : r.zones) {
        if (zid == id) {
            return &z;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("ff_vds subscribes its nine fields", "[standalone_dryer][providers]") {
    const json objects = required_status_objects(discovery_with_vds());
    REQUIRE(objects.contains("ff_vds"));
    CHECK(objects["ff_vds"].size() == 9);
    for (const char* f : {"connected", "error", "bootloader", "comm_fault", "max_temp",
                          "max_minutes", "config", "chamber_a", "chamber_b"}) {
        INFO(f);
        CHECK(std::find(objects["ff_vds"].begin(), objects["ff_vds"].end(), f) !=
              objects["ff_vds"].end());
    }

    PrinterDiscovery plain;
    plain.set_printer_objects({"toolhead"});
    CHECK(required_status_objects(plain).empty());
    CHECK(handles_object("ff_vds"));
    CHECK_FALSE(handles_object("ff_vds2"));
}

TEST_CASE("ff_vds registers one dryer with two chambers", "[standalone_dryer][providers]") {
    const auto dryers = native_dryers(discovery_with_vds());
    REQUIRE(dryers.size() == 1);
    const DryerSpec& s = dryers[0];
    CHECK(validate_spec(s).empty());
    REQUIRE(s.zones.size() == 2);
    CHECK(s.zones[0].id == "a");
    CHECK(s.zones[1].id == "b");
    CHECK(s.limits.min_temp_c == Catch::Approx(45.0f));
    CHECK(s.limits.max_temp_c == Catch::Approx(85.0f));
    CHECK(s.limits.min_minutes == 60);
    CHECK(s.limits.max_minutes == 2880);
    CHECK(s.supports_keep_dry);
    CHECK(s.keep_dry_off_stops_cycle);
}

TEST_CASE("ff_vds status maps to readings", "[standalone_dryer][providers]") {
    native_dryers(discovery_with_vds());

    SECTION("a drying chamber") {
        const auto r = read(json::parse(R"({"ff_vds":{"chamber_a":{"state":"drying",
            "temperature":52,"humidity":18,"remaining_minutes":300,"humidity_mode":true,
            "faults":[]}}})"));
        const ZoneReading* a = zone(r, "a");
        REQUIRE(a != nullptr);
        CHECK(a->active == true);
        CHECK(a->remaining_min == 300);
        CHECK(a->keep_dry == true);
        CHECK(a->temperature_c == Catch::Approx(52.0f));
        CHECK(zone(r, "b") == nullptr);
    }

    SECTION("keep-dry running has no end, a pause is inactive") {
        const auto r = read(json::parse(R"({"ff_vds":{
            "chamber_a":{"state":"dehumidifying"},"chamber_b":{"state":"paused",
            "remaining_minutes":90}}})"));
        CHECK(zone(r, "a")->active == true);
        CHECK(zone(r, "a")->remaining_min == -1);
        CHECK(zone(r, "b")->active == false);
        CHECK(zone(r, "b")->remaining_min == -1);
    }

    SECTION("fault names classify and de-duplicate") {
        const auto r = read(json::parse(R"({"ff_vds":{"chamber_a":{"state":"idle",
            "faults":["thermistor","fan","over_temperature","humidity_sensor"]}}})"));
        const auto& f = *zone(r, "a")->faults;
        REQUIRE(f.size() == 3);
        CHECK(f[0] == HeaterFault::SensorFault);
        CHECK(f[1] == HeaterFault::Other);
        CHECK(f[2] == HeaterFault::Overtemp);
    }

    SECTION("a comm fault is the dryer's, not a zone's") {
        const auto r = read(json::parse(R"({"ff_vds":{"comm_fault":true}})"));
        REQUIRE(r.dryer_faults.has_value());
        REQUIRE(r.dryer_faults->size() == 1);
        CHECK((*r.dryer_faults)[0] == HeaterFault::CommsLoss);
        CHECK(r.zones.empty());

        const auto cleared = read(json::parse(R"({"ff_vds":{"comm_fault":false}})"));
        REQUIRE(cleared.dryer_faults.has_value());
        CHECK(cleared.dryer_faults->empty());

        const auto silent = read(json::parse(R"({"ff_vds":{"connected":true}})"));
        CHECK_FALSE(silent.dryer_faults.has_value());
    }

    SECTION("not connected and the bootloader are offline with a hint") {
        for (const char* frame : {R"({"ff_vds":{"connected":false,"error":"no port"}})",
                                  R"({"ff_vds":{"bootloader":true}})"}) {
            INFO(frame);
            const auto r = read(json::parse(frame));
            CHECK(r.offline == true);
            REQUIRE(r.setup_hint.has_value());
            CHECK_FALSE(r.setup_hint->empty());
        }
        const auto ok = read(json::parse(R"({"ff_vds":{"connected":true,"bootloader":false}})"));
        CHECK(ok.offline == false);
        // Back online clears the hint the offline frame set.
        REQUIRE(ok.setup_hint.has_value());
        CHECK(ok.setup_hint->empty());
    }

    SECTION("the stored settings become three presets") {
        const auto r = read(
            json::parse(R"({"ff_vds":{"config":{"E":55,"F":480,"G":65,"H":480,"I":80,"J":480}}})"));
        REQUIRE(r.presets.has_value());
        REQUIRE(r.presets->size() == 3);
        CHECK((*r.presets)[0].name == "PLA");
        CHECK((*r.presets)[0].temp_c == Catch::Approx(55.0f));
        CHECK((*r.presets)[2].temp_c == Catch::Approx(80.0f));
        CHECK((*r.presets)[1].duration_min == 480);

        const auto none = read(json::parse(R"({"ff_vds":{"config":null}})"));
        CHECK_FALSE(none.presets.has_value());
    }

    SECTION("a limit outside the declared range is ignored, the rest of the frame is kept") {
        const auto off = read(json::parse(R"({"ff_vds":{"max_temp":40,"connected":false}})"));
        CHECK_FALSE(off.max_temp_c.has_value());
        CHECK(off.offline == true);

        const auto fault = read(json::parse(
            R"({"ff_vds":{"max_minutes":10,"chamber_a":{"faults":["over_temperature"]}}})"));
        CHECK_FALSE(fault.max_minutes.has_value());
        REQUIRE(zone(fault, "a") != nullptr);
        REQUIRE(zone(fault, "a")->faults.has_value());
        CHECK((*zone(fault, "a")->faults)[0] == HeaterFault::Overtemp);
    }

    SECTION("limits narrow") {
        const auto r = read(json::parse(R"({"ff_vds":{"max_temp":80,"max_minutes":1440}})"));
        CHECK(r.max_temp_c == Catch::Approx(80.0f));
        CHECK(r.max_minutes == 1440);
    }
}

TEST_CASE("ff_vds status of the wrong type reads as absent", "[standalone_dryer][providers]") {
    native_dryers(discovery_with_vds());
    const auto r = read(json::parse(
        R"({"ff_vds":{"chamber_a":"x","chamber_b":{"state":"drying","temperature":"hot"}}})"));
    CHECK(zone(r, "a") == nullptr);
    const ZoneReading* b = zone(r, "b");
    REQUIRE(b != nullptr);
    CHECK_FALSE(b->temperature_c.has_value());

    CHECK_FALSE(read_status("ff_vds", json::parse(R"({"extruder":{}})")).has_value());
}

TEST_CASE("ff_vds commands", "[standalone_dryer][providers]") {
    std::vector<std::string> sent;
    DryerControl c = native_control("ff_vds", [&sent](const std::string& s) {
        sent.push_back(s);
        return true;
    });
    REQUIRE(c.start);
    REQUIRE(c.stop);
    REQUIRE(c.set_keep_dry);

    CHECK(c.start("b", 55, 480).success());
    CHECK(c.stop("a").success());
    CHECK(c.set_keep_dry("a", false).success());
    REQUIRE(sent.size() == 3);
    CHECK(sent[0] == "VDS_DRY CHAMBER=B TEMP=55 MINUTES=480");
    CHECK(sent[1] == "VDS_STOP CHAMBER=A");
    CHECK(sent[2] == "VDS_AUTO_DEHUMIDIFY CHAMBER=A ENABLE=0");

    CHECK_FALSE(c.start("c", 55, 480).success());
    // The row refuses on its own what no dryer takes.
    CHECK_FALSE(c.start("a", 0, 480).success());
    CHECK_FALSE(c.start("a", 121, 480).success());
    CHECK_FALSE(c.start("a", 55, 0).success());
    CHECK_FALSE(c.start("a", 55, 2881).success());
    CHECK(sent.size() == 3);
    // The host ceilings themselves are taken.
    CHECK(c.start("a", 120, 2880).success());
    CHECK(sent.size() == 4);
}

TEST_CASE("The latch tokens name every command a row sends", "[standalone_dryer][providers]") {
    const auto tokens = command_tokens("ff_vds");
    for (const char* t : {"VDS_DRY", "VDS_STOP", "VDS_AUTO_DEHUMIDIFY"}) {
        INFO(t);
        CHECK(std::find(tokens.begin(), tokens.end(), t) != tokens.end());
    }
    CHECK(command_tokens("nothing").empty());
}

TEST_CASE("The registry offers latch tokens only for the native dryers this printer has",
          "[standalone_dryer][providers]") {
    auto& reg = StandaloneDryerRegistry::instance();
    PrinterDiscovery plain;
    plain.set_printer_objects({"toolhead"});
    reg.on_discovery(plain);
    CHECK(reg.native_command_tokens().empty());

    reg.on_discovery(discovery_with_vds());
    CHECK(reg.native_command_tokens().size() == 3);

    reg.reset_printer_scope();
    CHECK(reg.native_command_tokens().empty());
    // Each discovery queued a version bump; leave none behind for the next case.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE("A native command with nowhere to go is refused", "[standalone_dryer][providers]") {
    DryerControl none = native_control("ff_vds", nullptr);
    CHECK_FALSE(none.start("a", 55, 480).success());

    DryerControl refused = native_control("ff_vds", [](const std::string&) { return false; });
    CHECK_FALSE(refused.stop("a").success());
    CHECK_FALSE(refused.set_keep_dry("a", true).success());
}

TEST_CASE("A start the registry could not send records no target",
          "[standalone_dryer][providers]") {
    auto& reg = StandaloneDryerRegistry::instance();
    reg.set_gcode_sender(nullptr);
    reg.on_discovery(discovery_with_vds());
    const auto zones = reg.environment_zones(-1);
    REQUIRE(zones.size() == 2);
    const int h = zones[0].unit_index;

    DryerReading active;
    ZoneReading z;
    z.active = true;
    active.zones.emplace_back("a", z);
    REQUIRE(reg.update_dryer(kNativeOwner, "ff_vds", active).empty());

    CHECK_FALSE(reg.start_drying(55.0f, 480, -1, h).success());
    CHECK(reg.get_dryer_info(h).target_temp_c == Catch::Approx(0.0f));
    reg.reset_printer_scope();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE("A sent start is the target until the dryer reports one, and a switch drops the sender",
          "[standalone_dryer][providers]") {
    auto& reg = StandaloneDryerRegistry::instance();
    std::vector<std::string> sent;
    reg.set_gcode_sender([&sent](const std::string& script) {
        sent.push_back(script);
        return true;
    });
    reg.on_discovery(discovery_with_vds());
    int h = reg.environment_zones(-1).at(0).unit_index;

    DryerReading active;
    ZoneReading z;
    z.active = true;
    active.zones.emplace_back("a", z);
    REQUIRE(reg.update_dryer(kNativeOwner, "ff_vds", active).empty());

    // The longest cycle the dryer takes is accepted.
    REQUIRE(reg.start_drying(55.0f, 2880, -1, h).success());
    REQUIRE(sent.size() == 1);
    CHECK(reg.get_dryer_info(h).target_temp_c == Catch::Approx(55.0f));

    // The sender belonged to the printer the switch left.
    reg.reset_printer_scope();
    reg.on_discovery(discovery_with_vds());
    h = reg.environment_zones(-1).at(0).unit_index;
    CHECK_FALSE(reg.start_drying(55.0f, 480, -1, h).success());
    CHECK(sent.size() == 1);
    reg.reset_printer_scope();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}
