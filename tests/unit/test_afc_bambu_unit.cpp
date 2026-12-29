// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_bambu_unit.cpp
 * @brief A Bambu AMS run through AFC (AFC_BambuAMS) reports its dryer and climate
 *        and dries with AFC_BAMBU_HEATER_START, and a lane behind a filament
 *        switch (AFC_BridgeBox_switch) loads into the head the user picks.
 */

#include "../lvgl_test_fixture.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "ams_dryer.h"
#include "ams_load_head_choice.h"
#include "ams_types.h"
#include "ams_unit_shell.h"
#include "core/update_queue.h"
#include "json_utils.h"
#include "test_helpers/afc_lane_feed.h"
#include "test_helpers/mock_client_subclass.h"
#include "test_helpers/mock_printer.h"
#include "test_helpers/registered_backend.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

class AfcBambuHelper : public AmsBackendAfc {
  public:
    using AmsBackendAfc::tag_lane_name;

    explicit AfcBambuHelper(const std::vector<std::string>& names,
                            IMoonrakerClient* client = nullptr, IMoonrakerAPI* api = nullptr)
        : AmsBackendAfc(api, client) {
        // As on_started(): the discovered lanes are slots before the first frame.
        set_discovered_lanes(names, {});
        helix::test::init_afc_lanes(*this, names);
        running_ = true;
    }

    void feed(const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    std::vector<std::string> gcodes;
    SharedCallback<void()> klipper_ok; ///< Klipper's ok to the last of gcodes
    AmsError execute_gcode(const std::string& gcode, SharedCallback<void()> on_complete,
                           SharedCallback<void(const MoonrakerError&)>, bool) override {
        gcodes.push_back(gcode);
        klipper_ok = std::move(on_complete);
        return AmsErrorHelper::success();
    }

    [[nodiscard]] AmsUnit unit(int index) const {
        return get_system_info().units.at(static_cast<size_t>(index));
    }
};

/// Answers a query that names the AFC object or a filament switch with what Klipper holds now.
class AfcStatusClient : public helix::testing::MockClientSubclass {
  public:
    nlohmann::json status;
    int queries = 0;

    helix::RequestId send_jsonrpc(
        const std::string& method, const nlohmann::json& params,
        helix::SharedCallback<void(const nlohmann::json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        const auto* objects = json_util::find_member(params, "objects");
        if (method == "printer.objects.query" && objects &&
            (objects->contains("AFC") || objects->contains("AFC_BridgeBox_switch Switch_1"))) {
            ++queries;
            if (success_cb) {
                success_cb({{"result", {{"status", status}}}});
            }
            return 0;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }
};

} // namespace helix

namespace {

std::vector<std::string> eight_lanes() {
    return {"lane1", "lane2", "lane3", "lane4", "lane5", "lane6", "lane7", "lane8"};
}

/// An AMS 2 Pro drying on extruder and a first-generation AMS beside it, as
/// AFC_BambuAMS.py publishes them.
nlohmann::json pro_and_ams(const nlohmann::json& pro_fields) {
    nlohmann::json pro = {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                          {"extruders", {"extruder"}},
                          {"hubs", nlohmann::json::array()},
                          {"buffers", nlohmann::json::array()},
                          {"has_heater", true},
                          {"dry_max_temp", 65},
                          {"drying", false},
                          {"dry_target", nullptr},
                          {"dry_remaining", nullptr},
                          {"dry_minutes", nullptr},
                          {"dry_rotate", nullptr},
                          {"temperature", 27.0},
                          {"humidity", 31}};
    pro.update(pro_fields);
    return {{"AFC", {{"units", {"BambuAMS Bambu_AMS_1", "BambuAMS Bambu_AMS_2"}}}},
            {"AFC_BambuAMS Bambu_AMS_1", pro},
            {"AFC_BambuAMS Bambu_AMS_2",
             {{"lanes", {"lane5", "lane6", "lane7", "lane8"}},
              {"extruders", {"extruder"}},
              {"hubs", nlohmann::json::array()},
              {"buffers", nlohmann::json::array()},
              {"has_heater", false},
              {"dry_max_temp", 0},
              {"drying", false},
              {"temperature", 24.0},
              {"humidity", 22}}}};
}

const nlohmann::json kDrying = {{"drying", true},     {"dry_target", 55}, {"dry_remaining", 3601},
                                {"dry_minutes", 240}, {"dry_rotate", 1},  {"temperature", 51.5}};

} // namespace

TEST_CASE("AFC unit object: a Bambu AMS's dryer parses, and null clears the cycle",
          "[afc][afc_bambu]") {
    CHECK_FALSE(afc::parse_unit_object({{"lanes", {"lane1"}}}).bambu.has_value());

    const auto drying = afc::parse_unit_object(kDrying);
    REQUIRE(drying.bambu.has_value());
    CHECK(drying.bambu->drying == std::optional<bool>(true));
    CHECK(drying.bambu->dry_target_c == afc::Clearable<float>(55.0f));
    // Seconds round up to the minute; the length is published in minutes.
    CHECK(drying.bambu->dry_remaining_min == afc::Clearable<int>(61));
    CHECK(drying.bambu->dry_duration_min == afc::Clearable<int>(240));
    CHECK(drying.bambu->temperature_c == afc::Clearable<float>(51.5f));

    const auto idle = afc::parse_unit_object({{"dry_target", nullptr}, {"dry_remaining", nullptr}});
    REQUIRE(idle.bambu.has_value());
    CHECK(idle.bambu->dry_target_c == afc::Clearable<float>(std::optional<float>{}));
    CHECK(idle.bambu->dry_remaining_min == afc::Clearable<int>(std::optional<int>{}));
    CHECK_FALSE(idle.bambu->dry_duration_min.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC Bambu AMS: the dryer and climate reach the unit",
                 "[afc][afc_bambu][ams]") {
    helix::test::RegisteredBackend<AfcBambuHelper> reg{eight_lanes()};
    AfcBambuHelper& afc = *reg;
    afc.feed(pro_and_ams(kDrying));
    REQUIRE(afc.get_system_info().units.size() == 2);

    const DryerInfo dryer = helix::dryer_info(afc, 0);
    CHECK(dryer.supported);
    CHECK(dryer.active);
    CHECK(dryer.target_temp_c == 55.0f);
    CHECK(dryer.remaining_min == 61);
    CHECK(dryer.duration_min == 240);
    CHECK(dryer.max_temp_c == 65.0f);
    CHECK(dryer.current_temp_c == 51.5f);
    CHECK(dryer.supports_rotation);
    CHECK(dryer.rotating);
    CHECK_FALSE(dryer.supports_gate_selection);
    REQUIRE(afc.unit(0).environment.has_value());
    CHECK(afc.unit(0).environment->humidity_pct == 31.0f);

    // The AMS beside it has a climate and no heater.
    CHECK_FALSE(helix::dryer_info(afc, 1).supported);
    REQUIRE(afc.unit(1).environment.has_value());
    CHECK(afc.unit(1).environment->humidity_pct == 22.0f);
    CHECK(afc.traits().has_environment_sensors);

    // The end of the cycle clears it; the climate stays.
    afc.feed({{"AFC_BambuAMS Bambu_AMS_1",
               {{"drying", false}, {"dry_target", nullptr}, {"dry_remaining", nullptr}}}});
    const DryerInfo idle = helix::dryer_info(afc, 0);
    CHECK_FALSE(idle.active);
    CHECK(idle.target_temp_c == 0.0f);
    CHECK(idle.remaining_min == 0);
    CHECK_FALSE(idle.rotating);
    CHECK(afc.unit(0).environment.has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC Bambu AMS: the reported model reaches the unit",
                 "[afc][afc_bambu][ams]") {
    helix::test::RegisteredBackend<AfcBambuHelper> reg{eight_lanes()};
    AfcBambuHelper& afc = *reg;
    afc.feed(pro_and_ams({{"ams_model", "ams2"}}));
    REQUIRE(afc.get_system_info().units.size() == 2);
    CHECK(afc.unit(0).model == "ams2");
    // A unit that has not sent one reports none.
    CHECK(afc.unit(1).model.empty());
    // A later frame with only the model changes it.
    afc.feed({{"AFC_BambuAMS Bambu_AMS_2", {{"ams_model", "AMS1"}}}});
    CHECK(afc.unit(1).model == "ams1");
    // A frame without the model keeps it.
    afc.feed({{"AFC_BambuAMS Bambu_AMS_1", {{"humidity", 40}}}});
    CHECK(afc.unit(0).model == "ams2");

    // A BMCU is listed as an AMS; its firmware is what says otherwise. The humidity it
    // sends has no sensor behind it.
    REQUIRE(afc.unit(1).environment.has_value());
    afc.feed(
        {{"AFC_BambuAMS Bambu_AMS_2", {{"fw_version", "11.00.00.06"}, {"fw_model", "AMS08"}}}});
    CHECK(afc.unit(1).model == "bmcu");
    CHECK_FALSE(afc.unit(1).environment.has_value());
    afc.feed({{"AFC_BambuAMS Bambu_AMS_2", {{"fw_version", "01.00.07.00"}}}});
    CHECK(afc.unit(1).model == "ams1");
    CHECK(afc.unit(1).environment.has_value());
    afc.feed({{"AFC_BambuAMS Bambu_AMS_2", {{"fw_version", "10.40.00.01"}}}});
    CHECK(afc.unit(1).model == "bmcu");
    // Another unit took its place and has not answered yet.
    afc.feed({{"AFC_BambuAMS Bambu_AMS_2", {{"fw_version", nullptr}, {"fw_model", nullptr}}}});
    CHECK(afc.unit(1).model == "ams1");
}

TEST_CASE("AFC Bambu AMS: the drawing is the reported model's", "[afc][afc_bambu][ams][unit-art]") {
    struct Row {
        const char* name;
        const char* model;
        int lanes;
        const char* drawn;
    };
    const Row rows[] = {
        {"BambuAMS Bambu_AMS_1", "ams2", 4, "ams_2_pro"},
        {"BambuAMS Bambu_AMS_1", "ams1", 4, "ams"},
        {"BambuAMS Bambu_AMS_1", "boxed", 4, "ams"},
        {"BambuAMS Bambu_AMS_1", "lite", 4, "ams_lite"},
        {"BambuAMS AMS_HT", "ht", 1, "ams_ht"},
        {"BambuAMS Bambu_AMS_1", "bmcu", 4, "bmcu"},
        // The instance name is the user's: a turtle or an OpenAMS in it names nothing.
        {"BambuAMS Turtle_openams", "ams2", 4, "ams_2_pro"},
        // With no model, the single-lane unit is the AMS HT and the rest the AMS.
        {"BambuAMS Bambu_AMS_1", "", 4, "ams"},
        {"BambuAMS AMS_HT", "", 1, "ams_ht"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name, row.model, row.lanes);
        AmsSystemInfo info;
        info.type = AmsType::AFC;
        AmsUnit unit;
        unit.name = row.name;
        unit.model = row.model;
        unit.slot_count = row.lanes;
        info.units.push_back(unit);
        const helix::ui::tray::UnitShell* shell = helix::ui::tray::unit_shell_for(info, 0);
        CHECK(std::string(shell ? shell->id : "none") == row.drawn);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC Bambu AMS: drying commands name the unit",
                 "[afc][afc_bambu][ams]") {
    helix::test::RegisteredBackend<AfcBambuHelper> reg{eight_lanes()};
    AfcBambuHelper& afc = *reg;
    afc.feed(pro_and_ams(nlohmann::json::object()));

    SECTION("start and stop") {
        REQUIRE(afc.as<IDryer>()->start_drying(55.0f, 480, -1, 0).success());
        REQUIRE(afc.as<IDryer>()->stop_drying(0).success());
        CHECK(afc.gcodes ==
              std::vector<std::string>{"AFC_BAMBU_HEATER_START UNIT=Bambu_AMS_1 TEMP=55 TIME=480",
                                       "AFC_BAMBU_HEATER_STOP UNIT=Bambu_AMS_1"});
    }
    SECTION("a rotating start turns every spool, and takes no gate selection") {
        DryingRequest request;
        request.temp_c = 60.0f;
        request.duration_min = 120;
        request.unit = 0;
        request.rotate = true;
        REQUIRE(afc.as<IDryer>()->start_drying_request(request).success());
        CHECK(afc.gcodes ==
              std::vector<std::string>{
                  "AFC_BAMBU_HEATER_START UNIT=Bambu_AMS_1 TEMP=60 TIME=120 ROTATE=1"});
        afc.gcodes.clear();
        request.gates = {0};
        CHECK_FALSE(afc.as<IDryer>()->start_drying_request(request).success());
        CHECK(afc.gcodes.empty());
    }
    SECTION("outside the unit's range, or on the AMS with no heater, nothing is sent") {
        CHECK_FALSE(afc.as<IDryer>()->start_drying(70.0f, 60, -1, 0).success());
        CHECK_FALSE(afc.as<IDryer>()->start_drying(30.0f, 60, -1, 0).success());
        CHECK_FALSE(afc.as<IDryer>()->start_drying(50.0f, 60, -1, 1).success());
        CHECK_FALSE(afc.as<IDryer>()->stop_drying(1).success());
        CHECK(afc.gcodes.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC filament switch: a lane behind it loads into the head picked",
                 "[afc][afc_switch][ams]") {
    helix::testing::ShutdownFirst<AfcStatusClient> client;
    MockPrinter printer;
    const auto print_is = [&](const char* state) {
        printer.state.update_from_status(
            {{"print_stats", {{"state", state}}}, {"toolhead", {{"homed_axes", "xyz"}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    print_is("paused");
    helix::test::RegisteredBackend<AfcBambuHelper> reg{eight_lanes(), &client, &printer.api};
    AfcBambuHelper& afc = *reg;
    nlohmann::json frame = pro_and_ams(nlohmann::json::object());
    frame["AFC"]["extruders"] = {"extruder", "extruder1"};
    frame["AFC_BambuAMS Bambu_AMS_2"]["extruders"] = {"extruder1"};
    for (int i = 1; i <= 8; ++i) {
        frame["AFC_lane lane" + std::to_string(i)] = {
            {"extruder", i <= 4 ? "extruder" : "extruder1"},
            {"prep", true},
            {"load", true},
            {"status", "Ready"}};
    }
    // The AMS 2 Pro's lanes run through the switch; the AMS's do not.
    nlohmann::json switch_lanes = nlohmann::json::object();
    for (int i = 1; i <= 4; ++i) {
        switch_lanes["lane" + std::to_string(i)] = "extruder";
    }
    frame["AFC_BridgeBox_switch Switch_1"] = {{"answering", true},
                                              {"calibrated", true},
                                              {"outlets", {{"A", "extruder"}, {"B", "extruder1"}}},
                                              {"lanes", switch_lanes}};

    // The switch's own fields are what the subscription asks it for.
    const auto subscribed = AmsBackendAfc::required_status_objects(
        std::vector<std::string>{"AFC", "AFC_BridgeBox_switch Switch_1"});
    CHECK(subscribed.at("AFC_BridgeBox_switch Switch_1") ==
          nlohmann::json({"answering", "calibrated", "outlets", "lanes"}));

    afc.feed(frame);
    REQUIRE(afc.filament_head_count() == 2);
    REQUIRE(afc.head_for_slot(0) == 0);
    // The sidebar reaches the choice through the capability, not the class.
    auto* chooser = afc.as<helix::ILoadHeadChoice>();
    REQUIRE(chooser != nullptr);
    CHECK(chooser->load_heads_for_slot(0) == std::vector<int>{0, 1});
    CHECK(chooser->load_heads_for_slot(4).empty());

    SECTION("the other head loads only once AFC shows the lane there, in a print still paused") {
        const std::string assign =
            "AFC_BRIDGEBOX_SWITCH_ASSIGN LANE=lane1 EXTRUDER=extruder1 UNLOAD=1";
        const bool moved = GENERATE(true, false);
        const bool resumed = GENERATE(false, true);
        CAPTURE(moved, resumed);
        REQUIRE(chooser->load_into_head(0, 1).success());
        REQUIRE(afc.gcodes == std::vector<std::string>{assign});
        client.status = {{"AFC_BridgeBox_switch Switch_1",
                          {{"lanes", {{"lane1", moved ? "extruder1" : "extruder"}}}}},
                         {"pause_resume", {{"is_paused", !resumed}}}};
        afc.klipper_ok(); // to the assign
        afc.klipper_ok(); // to the M400, which a Resume from any screen comes before
        helix::ui::UpdateQueue::instance().drain();
        if (moved && !resumed) {
            CHECK(afc.gcodes == std::vector<std::string>{assign, "M400", "CHANGE_TOOL LANE=lane1"});
            CHECK(afc.get_system_info().action == AmsAction::LOADING);
        } else {
            CHECK(afc.gcodes == std::vector<std::string>{assign, "M400"});
            CHECK(afc.get_system_info().action == AmsAction::ERROR);
        }
    }
    SECTION("the head it feeds now loads it as it is") {
        REQUIRE(chooser->load_into_head(0, 0).success());
        CHECK(afc.gcodes == std::vector<std::string>{"CHANGE_TOOL LANE=lane1"});
    }
    SECTION("a refused load takes its head with it: the next load goes where the lane feeds") {
        afc.feed({{"AFC_lane lane1", {{"prep", false}, {"load", false}, {"status", "None"}}}});
        REQUIRE_FALSE(chooser->load_into_head(0, 1).success());
        REQUIRE(afc.gcodes.empty());
        afc.feed({{"AFC_lane lane1", {{"prep", true}, {"load", true}, {"status", "Loaded"}}}});
        REQUIRE(afc.load_filament(0).success());
        CHECK(afc.gcodes == std::vector<std::string>{"CHANGE_TOOL LANE=lane1"});
    }
    SECTION("an uncalibrated switch offers no choice") {
        afc.feed({{"AFC_BridgeBox_switch Switch_1", {{"calibrated", false}}}});
        CHECK(chooser->load_heads_for_slot(0).empty());
        CHECK_FALSE(chooser->load_into_head(0, 1).success());
        CHECK(afc.gcodes.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC unit claimed live: a lane keeps its slot while units join and leave",
                 "[afc][afc_live_unit][ams]") {
    helix::test::RegisteredBackend<AfcBambuHelper> reg{eight_lanes()};
    AfcBambuHelper& afc = *reg;
    const nlohmann::json none = nlohmann::json::array();
    const nlohmann::json first = {"lane1", "lane2", "lane3", "lane4"};
    const nlohmann::json second = {"lane5", "lane6", "lane7", "lane8"};
    const auto slot_of = [&](const std::string& lane) {
        for (int i = 0; i < afc.get_system_info().total_slots; ++i) {
            if (afc.tag_lane_name(i) == lane) {
                return i;
            }
        }
        return -1;
    };
    // The spare bay BridgeBox keeps for a unit plugged in later: its object and
    // its lanes' objects exist from startup, AFC.units and AFC.lanes leave it out.
    nlohmann::json boot = {
        {"AFC", {{"units", {"BambuAMS AMS_2"}}, {"lanes", second}, {"extruders", {"extruder"}}}},
        {"AFC_BambuAMS AMS_2", {{"lanes", second}, {"extruders", {"extruder"}}, {"hubs", none}}},
        {"AFC_BambuAMS AMS_1", {{"lanes", none}, {"extruders", {"extruder"}}, {"hubs", none}}}};
    for (int i = 1; i <= 8; ++i) {
        boot["AFC_lane lane" + std::to_string(i)] = {
            {"extruder", "extruder"}, {"prep", i > 4}, {"load", i > 4}, {"status", "None"}};
    }
    boot["AFC_lane lane5"]["material"] = "PETG";
    afc.feed(boot);
    REQUIRE(afc.get_system_info().units.size() == 1);
    REQUIRE(afc.get_system_info().total_slots == 4);
    REQUIRE(slot_of("lane5") == 0);
    CHECK(afc.get_slot_info(0).material == "PETG");

    // The claim: AMS_1 takes its lanes and joins. AMS_2's object did not change, so
    // Moonraker sends nothing for it.
    afc.feed({{"AFC", {{"units", {"BambuAMS AMS_1", "BambuAMS AMS_2"}}, {"lanes", eight_lanes()}}},
              {"AFC_BambuAMS AMS_1", {{"lanes", first}}},
              {"AFC_lane lane1", {{"prep", true}, {"load", true}, {"status", "Loaded"}}}});
    REQUIRE(afc.get_system_info().units.size() == 2);
    CHECK(afc.get_system_info().present_slot_count() == 8);
    CHECK(slot_of("lane5") == 0);
    CHECK(slot_of("lane1") == 4);

    // AMS_2 is unplugged: AFC wipes its lanes, then the unit is out of the lists.
    afc.feed({{"AFC", {{"units", {"BambuAMS AMS_1"}}, {"lanes", first}}},
              {"AFC_BambuAMS AMS_2", {{"lanes", none}}},
              {"AFC_lane lane5", {{"load", false}, {"material", ""}, {"map", none}}}});
    CHECK(afc.get_system_info().slot_absent(0));
    CHECK(afc.get_system_info().present_slots() == std::vector<int>{4, 5, 6, 7});
    CHECK(slot_of("lane1") == 4);
    CHECK_FALSE(afc.load_filament(0).success());
    CHECK(afc.gcodes.empty());

    afc.feed({{"AFC", {{"units", {"BambuAMS AMS_1", "BambuAMS AMS_2"}}, {"lanes", eight_lanes()}}},
              {"AFC_BambuAMS AMS_2", {{"lanes", second}}},
              {"AFC_lane lane5", {{"prep", true}, {"load", true}, {"status", "Loaded"}}}});
    CHECK(afc.get_system_info().present_slot_count() == 8);
    CHECK(slot_of("lane5") == 0);
    CHECK(slot_of("lane1") == 4);
    CHECK(afc.load_filament(0).success());
    CHECK(afc.gcodes == std::vector<std::string>{"CHANGE_TOOL LANE=lane5"});

    // A Klipper restart reads the config again: AMS_2 has a lane less, and it is gone.
    afc.on_klipper_restarted();
    afc.feed({{"AFC", {{"units", {"BambuAMS AMS_1", "BambuAMS AMS_2"}}}},
              {"AFC_BambuAMS AMS_1", {{"lanes", first}}},
              {"AFC_BambuAMS AMS_2", {{"lanes", {"lane5", "lane6", "lane7"}}}}});
    CHECK(afc.get_system_info().total_slots == 7);
    CHECK(slot_of("lane8") == -1);
    CHECK(slot_of("lane1") == 0);

    // Both unplugged, said by AFC's own object alone: nothing is left on screen.
    afc.feed({{"AFC", {{"units", none}, {"lanes", none}}}});
    CHECK(afc.get_system_info().present_slot_count() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC unit claimed live: what landed before AFC.units named it is fetched",
                 "[afc][afc_live_unit][ams]") {
    const bool first_unit = GENERATE(false, true);
    CAPTURE(first_unit);
    helix::testing::ShutdownFirst<AfcStatusClient> client;
    helix::test::RegisteredBackend<AfcBambuHelper> reg{eight_lanes(), &client};
    AfcBambuHelper& afc = *reg;
    const nlohmann::json four = {"lane1", "lane2", "lane3", "lane4"};
    const nlohmann::json spare = {"lane5", "lane6", "lane7", "lane8"};
    const nlohmann::json none = nlohmann::json::array();
    const nlohmann::json before =
        first_unit ? nlohmann::json{{"units", none}, {"lanes", none}}
                   : nlohmann::json{{"units", {"BambuAMS AMS_1"}}, {"lanes", four}};
    const nlohmann::json ams_1 = {{"lanes", first_unit ? none : four}, {"extruders", {"extruder"}}};
    afc.feed({{"AFC", before},
              {"AFC_BambuAMS AMS_1", ams_1},
              {"AFC_BambuAMS AMS_2", {{"lanes", none}, {"has_heater", true}}}});
    REQUIRE(afc.get_system_info().total_slots == (first_unit ? 0 : 4));

    // Klipper after the claim, as a full query returns it.
    client.status = {
        {"AFC", {{"units", {"BambuAMS AMS_1", "BambuAMS AMS_2"}}, {"lanes", eight_lanes()}}},
        {"AFC_BambuAMS AMS_1", ams_1},
        {"AFC_BambuAMS AMS_2",
         {{"lanes", spare},
          {"extruders", {"extruder"}},
          {"has_heater", true},
          {"dry_max_temp", 65},
          {"ams_model", "ams2"}}},
        {"AFC_lane lane5", {{"material", "PETG"}}}};

    if (first_unit) {
        client.status["AFC"] = {{"units", {"BambuAMS AMS_2"}}, {"lanes", spare}};
    }

    // The claim's frames in the order that loses them: the unit's object first,
    // while AFC.units does not name it, and its lane's state with it.
    afc.feed(
        {{"AFC_BambuAMS AMS_2", {{"lanes", spare}}}, {"AFC_lane lane5", {{"material", "PETG"}}}});
    afc.feed({{"AFC", client.status["AFC"]}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE(client.queries > 0);
    const AmsSystemInfo info = afc.get_system_info();
    REQUIRE(info.units.size() == (first_unit ? 1 : 2));
    CHECK(info.total_slots == (first_unit ? 4 : 8));
    const AmsUnit& claimed = info.units.back();
    REQUIRE(claimed.slots.size() == 4);
    CHECK(claimed.slots[0].material == "PETG");
    CHECK(claimed.model == "ams2");
    CHECK(helix::dryer_info(afc, claimed.unit_index).supported);
}
