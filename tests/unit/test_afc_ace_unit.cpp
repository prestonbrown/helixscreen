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
#include "json_utils.h"
#include "moonraker_client_mock.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_env.h"

#include <algorithm>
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
        gcodes.push_back(gcode);
        return AmsErrorHelper::success();
    }

    [[nodiscard]] AmsUnit unit(int index) const {
        return get_system_info().units.at(static_cast<size_t>(index));
    }

    /// The LANE_UNLOADs the eject queue sends, completed one at a time by
    /// complete_unload().
    std::vector<std::string> unloads;
    void complete_unload() {
        on_lane_unload_done();
    }

  protected:
    void dispatch_lane_unload(const std::string& lane_name, bool full) override {
        unloads.push_back(lane_unload_gcode(lane_name, full));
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

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: its lanes' load sensors stand at the hub",
                 "[afc][afc_ace][ams][sensor_bound]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle(nlohmann::json::object()));
    REQUIRE(afc.get_system_info().units.size() == 2);
    // The ACE's four lanes read `load` staged at the hub; the Box Turtle's at its own switch.
    for (int i = 0; i < 8; ++i) {
        CAPTURE(i);
        CHECK(afc.slot_has_load_sensor(i));
        CHECK(afc.load_sensor_at_hub(i) == (i < 4));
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

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: no ace_dryer, no dryer", "[afc][afc_ace][ams]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle(nlohmann::json::object()));

    CHECK_FALSE(helix::dryer_info(afc, 0).supported);
    CHECK_FALSE(afc.start_drying(50.0f, 60, -1, 0).success());
    CHECK(afc.gcodes.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: start and stop name the unit",
                 "[afc][afc_ace][ams]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle({{"ace_dryer", "stop"}, {"ace_temp", 25.0}}));

    REQUIRE(afc.start_drying(50.0f, 240, -1, 0).success());
    REQUIRE(afc.stop_drying(0).success());
    REQUIRE(afc.gcodes.size() == 2);
    CHECK(afc.gcodes[0] == "AFC_ACE_DRY UNIT=Ace_1 TEMP=50 DURATION=240");
    CHECK(afc.gcodes[1] == "AFC_ACE_DRY_STOP UNIT=Ace_1");

    SECTION("out of the ACE Pro's range is refused before anything is sent") {
        afc.gcodes.clear();
        CHECK_FALSE(afc.start_drying(80.0f, 240, -1, 0).success());
        CHECK(afc.gcodes.empty());
    }
    SECTION("the Box Turtle has no dryer to start") {
        afc.gcodes.clear();
        CHECK_FALSE(afc.start_drying(50.0f, 240, -1, 1).success());
        CHECK(afc.gcodes.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: start_drying refuses outside the ACE Pro's range",
                 "[afc][afc_ace][ams][dryer_request]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;
    afc.feed(ace_and_turtle({{"ace_dryer", "stop"}, {"ace_temp", 25.0}}));

    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInf = std::numeric_limits<float>::infinity();
    struct Request {
        float temp_c;
        int duration_min;
        const char* sent; // nullptr = refused, nothing sent
    };
    const Request rows[] = {
        {35.0f, 1, "AFC_ACE_DRY UNIT=Ace_1 TEMP=35 DURATION=1"},
        {55.0f, 720, "AFC_ACE_DRY UNIT=Ace_1 TEMP=55 DURATION=720"},
        {45.9f, 240, "AFC_ACE_DRY UNIT=Ace_1 TEMP=45 DURATION=240"},
        {34.9f, 60, nullptr},
        {55.1f, 60, nullptr},
        {kNaN, 60, nullptr},
        {kInf, 60, nullptr},
        {-kInf, 60, nullptr},
        {45.0f, 0, nullptr},
        {45.0f, -1, nullptr},
        {45.0f, 721, nullptr},
    };
    std::string mismatches;
    for (const Request& row : rows) {
        afc.gcodes.clear();
        const AmsError err = afc.start_drying(row.temp_c, row.duration_min, -1, 0);
        const bool as_expected =
            row.sent ? (err.success() && afc.gcodes == std::vector<std::string>{row.sent})
                     : (!err.success() && afc.gcodes.empty());
        if (!as_expected) {
            mismatches += std::to_string(row.temp_c) + "C " + std::to_string(row.duration_min) +
                          "min: " + (err.success() ? "accepted" : "refused") + ", " +
                          std::to_string(afc.gcodes.size()) + " sent\n";
        }
    }
    INFO(mismatches);
    CHECK(mismatches.empty());
    const AmsError cold = afc.start_drying(34.9f, 60, -1, 0);
    CHECK(cold.suggestion == "Set temperature between 35°C and 55°C");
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

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE mock: its dryer reads as the firmware's would",
                 "[afc][afc_ace][ams]") {
    // HELIX_MOCK_AMS=afc_ace starts mid cycle, 205 of 240 minutes left
    // (MOCK_ENVIRONMENT_VARIABLES.md); the backend must read the same.
    ScopedEnv mock_ams{"HELIX_MOCK_AMS", "afc_ace"};
    MoonrakerClientMock mock;
    nlohmann::json status;
    mock.send_jsonrpc("printer.objects.query",
                      {{"objects", {{"AFC", nullptr}, {"AFC_ACE Ace_1", nullptr}}}},
                      [&status](const nlohmann::json& reply) {
                          if (const auto* s = json_util::find_path(reply, "result", "status"))
                              status = *s;
                      });
    REQUIRE(status.contains("AFC_ACE Ace_1"));

    helix::test::RegisteredBackend<AfcAceHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcAceHelper& afc = *reg;
    afc.feed(status);
    const DryerInfo dryer = helix::dryer_info(afc, 0);
    REQUIRE(dryer.supported);
    CHECK(dryer.active);
    CHECK(dryer.duration_min == 240);
    CHECK(dryer.remaining_min == 205);
}

// Eject out of the unit: LANE_UNLOAD FULL=1, offered where the unit says it takes it

TEST_CASE("AFC unit object: supports_full_eject parses only where published",
          "[afc][afc_ace][full_eject]") {
    CHECK_FALSE(afc::parse_unit_object({{"lanes", {"lane1"}}}).supports_full_eject.has_value());
    CHECK(afc::parse_unit_object({{"supports_full_eject", true}}).supports_full_eject ==
          std::optional<bool>(true));
    CHECK(afc::parse_unit_object({{"supports_full_eject", false}}).supports_full_eject ==
          std::optional<bool>(false));
    // Moonraker sends only subscribed fields after the first snapshot.
    const auto fields = afc::unit_object_fields();
    CHECK(std::find(fields.begin(), fields.end(), "supports_full_eject") != fields.end());
}

TEST_CASE("AFC LANE_UNLOAD lines: FULL=1 only for the full eject", "[afc][full_eject]") {
    CHECK(AmsBackendAfc::lane_unload_gcode("lane1", false) == "LANE_UNLOAD LANE=lane1");
    CHECK(AmsBackendAfc::lane_unload_gcode("lane1", true) == "LANE_UNLOAD LANE=lane1 FULL=1");
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC full eject: offered per unit, as the unit publishes it",
                 "[afc][afc_ace][ams][full_eject]") {
    helix::test::RegisteredBackend<AfcAceHelper> reg{eight_lanes()};
    AfcAceHelper& afc = *reg;

    SECTION("an AFC that publishes nothing offers no full eject anywhere") {
        afc.feed(ace_and_turtle(nlohmann::json::object()));
        REQUIRE(afc.get_system_info().units.size() == 2);
        for (int i = 0; i < 8; ++i) {
            CAPTURE(i);
            CHECK_FALSE(afc.supports_full_eject(i));
        }
        const AmsError refused = afc.eject_lane_full(0);
        CHECK(refused.result == AmsResult::NOT_SUPPORTED);
        CHECK(afc.unloads.empty());
        // The plain eject is untouched.
        REQUIRE(afc.eject_lane(0).success());
        CHECK(afc.unloads == std::vector<std::string>{"LANE_UNLOAD LANE=lane1"});
    }

    SECTION("the ACE's lanes take it, the Box Turtle's do not") {
        afc.feed(ace_and_turtle({{"supports_full_eject", true}}));
        REQUIRE(afc.get_system_info().units.size() == 2);
        for (int i = 0; i < 8; ++i) {
            CAPTURE(i);
            CHECK(afc.supports_full_eject(i) == (i < 4));
        }
        CHECK_FALSE(afc.supports_full_eject(8));
        CHECK_FALSE(afc.supports_full_eject(-1));

        REQUIRE(afc.eject_lane_full(1).success());
        CHECK(afc.unloads == std::vector<std::string>{"LANE_UNLOAD LANE=lane2 FULL=1"});
        afc.complete_unload();

        const AmsError refused = afc.eject_lane_full(5);
        CHECK(refused.result == AmsResult::NOT_SUPPORTED);
        CHECK(afc.unloads.size() == 1);
    }

    SECTION("a later frame withdrawing it withdraws the offer") {
        afc.feed(ace_and_turtle({{"supports_full_eject", true}}));
        REQUIRE(afc.supports_full_eject(0));
        afc.feed({{"AFC_ACE Ace_1", {{"supports_full_eject", false}}}});
        CHECK_FALSE(afc.supports_full_eject(0));
    }

    SECTION("a queued full eject keeps FULL=1 behind a plain one") {
        afc.feed(ace_and_turtle({{"supports_full_eject", true}}));
        REQUIRE(afc.eject_lane(0).success());
        REQUIRE(afc.eject_lane_full(1).success());
        REQUIRE(afc.eject_lane(1).success());
        CHECK(afc.unloads == std::vector<std::string>{"LANE_UNLOAD LANE=lane1"});
        afc.complete_unload();
        afc.complete_unload();
        CHECK(afc.unloads == std::vector<std::string>{"LANE_UNLOAD LANE=lane1",
                                                      "LANE_UNLOAD LANE=lane2 FULL=1",
                                                      "LANE_UNLOAD LANE=lane2"});
        afc.complete_unload();
    }
}
