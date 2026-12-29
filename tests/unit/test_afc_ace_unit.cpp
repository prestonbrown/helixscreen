// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_ace_unit.cpp
 * @brief An ACE Pro unit run through AFC (AFC DEV's AFC_ACE / AFC_ACE2 objects)
 *        reports its dryer and climate, and its dryer is driven with AFC_ACE_DRY.
 */

#include "../lvgl_test_fixture.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "ams_dryer.h"
#include "ams_state.h"
#include "moonraker_client_mock.h"
#include "test_helpers/registered_backend.h"

#include <limits>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

class AfcAceHelper : public AmsBackendAfc {
  public:
    explicit AfcAceHelper(const std::vector<std::string>& names) : AmsBackendAfc(nullptr, nullptr) {
        // The unit objects build the slots from the discovered lanes.
        set_discovered_lanes(names, {});
        running_ = true;
    }

    void feed(const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    std::vector<std::string> gcodes;
    AmsError execute_gcode(const std::string& gcode) override {
        return execute_gcode(gcode, nullptr, nullptr, false);
    }
    AmsError execute_gcode(const std::string& gcode, SharedCallback<void()>,
                           SharedCallback<void(const MoonrakerError&)>, bool) override {
        gcodes.push_back(gcode);
        return AmsErrorHelper::success();
    }

    [[nodiscard]] AmsUnit unit(int index) const {
        return get_system_info().units.at(static_cast<size_t>(index));
    }
};

} // namespace helix

namespace {

nlohmann::json ace_and_turtle(const nlohmann::json& ace_fields) {
    nlohmann::json ace = {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                          {"extruders", {"extruder"}},
                          {"hubs", {"Ace_1"}},
                          {"buffers", nlohmann::json::array()}};
    ace.update(ace_fields);
    return {{"AFC", {{"units", {"ACE Ace_1", "Box_Turtle Turtle_1"}}}},
            {"AFC_ACE Ace_1", ace},
            {"AFC_BoxTurtle Turtle_1",
             {{"lanes", {"lane5", "lane6", "lane7", "lane8"}},
              {"extruders", {"extruder"}},
              {"hubs", {"Turtle_1"}},
              {"buffers", nlohmann::json::array()}}}};
}

const nlohmann::json kDrying = {{"ace_dryer", "drying"},    {"ace_dryer_target", 50},
                                {"ace_dryer_remain", 7200}, {"ace_dryer_duration", 240},
                                {"ace_temp", 44.5},         {"ace_humidity", 18.0}};

std::vector<std::string> eight_lanes() {
    return {"lane1", "lane2", "lane3", "lane4", "lane5", "lane6", "lane7", "lane8"};
}

} // namespace

TEST_CASE("AFC unit object: the ACE hardware fields parse only where published", "[afc][afc_ace]") {
    const auto plain = afc::parse_unit_object({{"lanes", {"lane1"}}});
    CHECK_FALSE(plain.ace.has_value());

    const auto ace = afc::parse_unit_object(kDrying);
    REQUIRE(ace.ace.has_value());
    CHECK(ace.ace->dryer_status == std::optional<std::string>("drying"));
    CHECK(ace.ace->dryer_target_c == std::optional<float>(50.0f));
    CHECK(ace.ace->dryer_remaining_min == std::optional<int>(120));
    CHECK(ace.ace->dryer_duration_min == std::optional<int>(240));
    CHECK(ace.ace->temperature_c == std::optional<float>(44.5f));
    CHECK(ace.ace->humidity_pct == std::optional<float>(18.0f));

    // A disconnected ACE publishes nulls: they state nothing.
    const auto offline = afc::parse_unit_object({{"ace_dryer", ""}, {"ace_temp", nullptr}});
    REQUIRE(offline.ace.has_value());
    CHECK_FALSE(offline.ace->temperature_c.has_value());
}

TEST_CASE("ACE dryer status words: AFC's idle words are not a cycle", "[afc][afc_ace]") {
    for (const char* idle : {"", "stop", "Stopped", "stopping", "idle", "off", "none"}) {
        CHECK_FALSE(afc::ace_dryer_running(idle));
    }
    CHECK(afc::ace_dryer_running("drying"));
    CHECK(afc::ace_dryer_running("heater_err"));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC ACE unit: its lanes' load sensors stand at the hub and keep their strand",
                 "[afc][afc_ace][ams][sensor_bound][pull_out]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle(nlohmann::json::object()));
    const AmsSystemInfo info = afc.get_system_info();
    REQUIRE(info.units.size() == 2);
    // The ACE's four lanes read `load` staged at the hub, and its spring-loaded feeders keep a
    // LANE_UNLOADed strand; a Box Turtle reads at its own switch and winds the strand off.
    for (int i = 0; i < 8; ++i) {
        CAPTURE(i);
        CHECK(afc.slot_has_load_sensor(i));
        CHECK(afc.load_sensor_at_hub(i) == (i < 4));
        const AmsUnit* unit = info.unit_for_slot(i);
        REQUIRE(unit != nullptr);
        CHECK(unit->unload_leaves_strand_gripped == (i < 4));
    }
    CHECK_FALSE(afc.load_sensor_at_hub(8));
    // Asked through the capability, as the path asks it.
    const helix::ILoadSensorPlace* place = afc.as<helix::ILoadSensorPlace>();
    REQUIRE(place != nullptr);
    CHECK(place->load_sensor_at_hub(0));
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: the dryer and climate reach the unit",
                 "[afc][afc_ace][ams]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle(kDrying));

    REQUIRE(afc.get_system_info().units.size() == 2);
    const DryerInfo dryer = helix::dryer_info(afc, 0);
    CHECK(dryer.supported);
    CHECK(dryer.active);
    CHECK(dryer.target_temp_c == 50.0f);
    CHECK(dryer.remaining_min == 120);
    CHECK(dryer.duration_min == 240);
    CHECK(dryer.current_temp_c == 44.5f);

    REQUIRE(afc.unit(0).environment.has_value());
    CHECK(afc.unit(0).environment->temperature_c == 44.5f);
    CHECK(afc.unit(0).environment->has_humidity);
    CHECK(afc.unit(0).environment->humidity_pct == 18.0f);
    CHECK(afc.traits().has_environment_sensors);

    // Two units: the header names the system.
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.sync_from_backend();
    CHECK(std::string(lv_subject_get_string(ams.get_ams_system_name_subject())) == "AFC");

    // The Box Turtle beside it has neither.
    CHECK_FALSE(helix::dryer_info(afc, 1).supported);
    CHECK_FALSE(afc.unit(1).environment.has_value());

    // A later delta carrying only the stop keeps the climate.
    afc.feed({{"AFC_ACE Ace_1", {{"ace_dryer", "stop"}}}});
    CHECK_FALSE(helix::dryer_info(afc, 0).active);
    CHECK(afc.unit(0).environment.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: an AFC that publishes ace_dry_rotate rotates",
                 "[afc][afc_ace][ams]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    DryingRequest request;
    request.temp_c = 50.0f;
    request.duration_min = 240;
    request.unit = 0;
    request.rotate = true;

    SECTION("without the key there is no rotation and nothing is sent") {
        afc.feed(ace_and_turtle({{"ace_dryer", "stop"}}));
        CHECK_FALSE(helix::dryer_info(afc, 0).supports_rotation);
        CHECK_FALSE(afc.as<IDryer>()->start_drying_request(request).success());
        CHECK(afc.gcodes.empty());
    }
    SECTION("with it, a rotating start sends ROTATE=1 and takes no gate selection") {
        afc.feed(ace_and_turtle({{"ace_dryer", "stop"}, {"ace_dry_rotate", false}}));
        CHECK(helix::dryer_info(afc, 0).supports_rotation);
        REQUIRE(afc.as<IDryer>()->start_drying_request(request).success());
        CHECK(afc.gcodes ==
              std::vector<std::string>{"AFC_ACE_DRY UNIT=Ace_1 TEMP=50 DURATION=240 ROTATE=1"});
        afc.gcodes.clear();
        request.gates = {0};
        CHECK_FALSE(afc.as<IDryer>()->start_drying_request(request).success());
        CHECK(afc.gcodes.empty());
    }
    SECTION("a rotating cycle says it rotates") {
        afc.feed(ace_and_turtle(
            {{"ace_dryer", "drying"}, {"ace_dryer_target", 50}, {"ace_dry_rotate", true}}));
        CHECK(helix::dryer_info(afc, 0).rotating);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC ACE unit: dryer commands name the unit, within the ACE Pro's range",
                 "[afc][afc_ace][ams][dryer_request]") {
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInf = std::numeric_limits<float>::infinity();
    struct Row {
        bool has_dryer; ///< the ACE publishes ace_dryer
        int unit;       ///< 1 is the Box Turtle
        float temp_c;
        int duration_min;
        const char* sent; ///< nullptr: refused, nothing sent
    };
    const Row rows[] = {
        {true, 0, 50.0f, 240, "AFC_ACE_DRY UNIT=Ace_1 TEMP=50 DURATION=240"},
        {true, 0, 35.0f, 1, "AFC_ACE_DRY UNIT=Ace_1 TEMP=35 DURATION=1"},
        {true, 0, 55.0f, 720, "AFC_ACE_DRY UNIT=Ace_1 TEMP=55 DURATION=720"},
        {true, 0, 45.9f, 240, "AFC_ACE_DRY UNIT=Ace_1 TEMP=45 DURATION=240"},
        {true, 0, 34.9f, 60, nullptr},
        {true, 0, 55.1f, 60, nullptr},
        {true, 0, 80.0f, 240, nullptr},
        {true, 0, kNaN, 60, nullptr},
        {true, 0, kInf, 60, nullptr},
        {true, 0, -kInf, 60, nullptr},
        {true, 0, 45.0f, 0, nullptr},
        {true, 0, 45.0f, -1, nullptr},
        {true, 0, 45.0f, 721, nullptr},
        {true, 1, 50.0f, 240, nullptr},
        {false, 0, 50.0f, 60, nullptr},
    };
    for (const Row& row : rows) {
        CAPTURE(row.has_dryer, row.unit, row.temp_c, row.duration_min);
        helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
        AfcAceHelper& afc = *reg;
        nlohmann::json fields = nlohmann::json::object();
        if (row.has_dryer) {
            fields = {{"ace_dryer", "stop"}, {"ace_temp", 25.0}};
        }
        afc.feed(ace_and_turtle(fields));
        CHECK(helix::dryer_info(afc, 0).supported == row.has_dryer);

        const AmsError err =
            afc.as<IDryer>()->start_drying(row.temp_c, row.duration_min, -1, row.unit);
        CHECK(err.success() == (row.sent != nullptr));
        CHECK(afc.gcodes ==
              (row.sent ? std::vector<std::string>{row.sent} : std::vector<std::string>{}));
    }

    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle({{"ace_dryer", "stop"}, {"ace_temp", 25.0}}));
    CHECK(afc.as<IDryer>()->start_drying(34.9f, 60, -1, 0).suggestion ==
          "Set temperature between 35°C and 55°C");
    REQUIRE(afc.as<IDryer>()->stop_drying(0).success());
    CHECK(afc.gcodes == std::vector<std::string>{"AFC_ACE_DRY_STOP UNIT=Ace_1"});
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: the subscription carries the climate",
                 "[afc][afc_ace][ams]") {
    // An idle ACE 2 Pro under AFC DEV, as the V0 rig publishes it, cut down to the
    // fields the subscription asks for: Moonraker sends nothing else after the
    // first snapshot.
    const nlohmann::json published = {{"lanes", {"lane0", "lane1", "lane2", "lane3"}},
                                      {"extruders", {"extruder"}},
                                      {"hubs", {"Ace2_1_hub"}},
                                      {"buffers", nlohmann::json::array()},
                                      {"ace_connected", true},
                                      {"ace_status", "ready"},
                                      {"ace_temp", 28},
                                      {"ace_humidity", 39},
                                      {"ace_dryer", "stop"},
                                      {"ace_dryer_target", 0},
                                      {"ace_dryer_remain", 0},
                                      {"ace_dryer_duration", 0}};
    const auto subscribed =
        AmsBackendAfc::required_status_objects(std::vector<std::string>{"AFC", "AFC_ACE2 Ace2_1"});
    nlohmann::json delivered = nlohmann::json::object();
    for (const auto& field : subscribed.at("AFC_ACE2 Ace2_1")) {
        const auto key = field.get<std::string>();
        if (published.contains(key)) {
            delivered[key] = published[key];
        }
    }

    helix::test::RegisteredBackend<AfcAceHelper> reg{
        std::vector<std::string>{"lane0", "lane1", "lane2", "lane3"}};
    AfcAceHelper& afc = *reg;
    afc.feed({{"AFC", {{"units", {"ACE2 Ace2_1"}}}}, {"AFC_ACE2 Ace2_1", delivered}});

    REQUIRE(afc.get_system_info().units.size() == 1);
    CHECK(helix::dryer_info(afc, 0).supported);
    REQUIRE(afc.unit(0).environment.has_value());
    CHECK(afc.unit(0).environment->temperature_c == 28.0f);
    CHECK(afc.unit(0).environment->humidity_pct == 39.0f);
    CHECK(afc.traits().has_environment_sensors);

    // One named unit: the AMS panel's header names it rather than the system.
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.sync_from_backend();
    CHECK(std::string(lv_subject_get_string(ams.get_ams_system_name_subject())) == "Ace2 1");
    // The dryer page titles the box the same way.
    const auto zones = afc.get_environment_zones(-1);
    REQUIRE(zones.size() == 1);
    CHECK(zones[0].label == "Ace2 1");
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC: AFC_RFID_scan lists the lanes Scan Spool Tag reads",
                 "[afc][afc_rfid][ams]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    auto* rfid = afc.as<IRfidScan>();
    REQUIRE(rfid != nullptr);

    SECTION("an AFC without the object offers no scan") {
        afc.feed(ace_and_turtle({{"ace_dryer", "stop"}}));
        CHECK_FALSE(rfid->rfid_scan_ready(1).has_value());
        CHECK_FALSE(rfid->scan_rfid_tag(1).success());
        CHECK(afc.gcodes.empty());
    }
    SECTION("a listed lane scans by name; a busy one says so; an unlisted one has none") {
        nlohmann::json frame = ace_and_turtle({{"ace_dryer", "stop"}});
        frame["AFC_RFID_scan"] = {{"lanes", {{"lane2", true}, {"lane6", false}}}};
        afc.feed(frame);
        CHECK(rfid->rfid_scan_ready(1) == std::optional<bool>{true});
        CHECK(rfid->rfid_scan_ready(5) == std::optional<bool>{false});
        CHECK_FALSE(rfid->rfid_scan_ready(0).has_value());
        REQUIRE(rfid->scan_rfid_tag(1).success());
        CHECK_FALSE(rfid->scan_rfid_tag(0).success());
        CHECK(afc.gcodes == std::vector<std::string>{"AFC_RFID_SCAN LANE=lane2"});

        // A later frame replaces the list: lane6 became ready, lane2 left.
        afc.feed({{"AFC_RFID_scan", {{"lanes", {{"lane6", true}}}}}});
        CHECK(rfid->rfid_scan_ready(5) == std::optional<bool>{true});
        CHECK_FALSE(rfid->rfid_scan_ready(1).has_value());
    }
    SECTION("the subscription asks for its lanes") {
        const auto objects = AmsBackendAfc::required_status_objects(
            std::vector<std::string>{"AFC", "AFC_RFID_scan", "AFC_ACE Ace_1"});
        REQUIRE(objects.contains("AFC_RFID_scan"));
        CHECK(objects["AFC_RFID_scan"] == nlohmann::json::array({"lanes"}));
    }
}
