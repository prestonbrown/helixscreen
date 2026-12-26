// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_lane_info_commands.cpp
 * @brief A lane edit sends its temperatures (AFC_SET_SPOOL_TEMP) and its vendor and
 *        filament name (SET_FILAMENT_INFO) to AFC when AFC registers those commands.
 */

#include "../lvgl_test_fixture.h"
#include "ams_backend_afc.h"
#include "moonraker_client_mock.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/script_lines.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {

class AfcLaneInfoHelper : public AmsBackendAfc {
  public:
    explicit AfcLaneInfoHelper(const std::vector<std::string>& names)
        : AmsBackendAfc(nullptr, nullptr) {
        set_discovered_lanes(names, {});
        nlohmann::json notification;
        notification["params"] =
            nlohmann::json::array({nlohmann::json{{"AFC", {{"units", {"Box_Turtle Turtle_1"}}}},
                                                  {"AFC_BoxTurtle Turtle_1",
                                                   {{"lanes", names},
                                                    {"extruders", {"extruder"}},
                                                    {"hubs", {"Turtle_1"}},
                                                    {"buffers", nlohmann::json::array()}}}},
                                   0.0});
        handle_status_update(notification);
        running_ = true;
    }

    void feed(const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    /// What HelixScreen's own lane record holds for @p slot.
    [[nodiscard]] const ams::FilamentSlotOverride& record(int slot) const {
        return overrides_.at(slot);
    }

    std::vector<std::string> gcodes;
    AmsError execute_gcode(const std::string& gcode) override {
        gcodes.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                           helix::SharedCallback<void(const MoonrakerError&)>,
                           bool = true) override {
        for (std::string& line : helix::test::script_lines(gcode)) {
            gcodes.push_back(std::move(line));
        }
        return AmsErrorHelper::success();
    }

    void help_lists(std::initializer_list<const char*> commands) {
        nlohmann::json result = nlohmann::json::object();
        for (const char* c : commands) {
            result[c] = "desc";
        }
        help_reply(nlohmann::json{{"result", result}});
    }
    void help_reply(const nlohmann::json& reply) {
        REQUIRE(apply_gcode_help_response(reply));
    }

    [[nodiscard]] bool sent_starting(const std::string& prefix) const {
        return std::any_of(gcodes.begin(), gcodes.end(),
                           [&](const std::string& g) { return g.rfind(prefix, 0) == 0; });
    }
};

} // namespace helix

namespace {

SlotInfo edited_lane() {
    SlotInfo info;
    info.material = "PLA";
    info.color_rgb = 0x112233;
    info.nozzle_temp_min = 200;
    info.nozzle_temp_max = 220;
    info.bed_temp = 60;
    info.brand = "Overture's";
    info.spool_name = "Matte PLA";
    return info;
}

SlotInfo catalog_pick_lane() {
    SlotInfo info;
    info.material = "PETG";
    info.color_rgb = 0x112233;
    info.brand = "Aliz";
    info.catalog_id = "aliz-petg";
    info.product_name = "PETG";
    return info;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC lane edit: temps and vendor go to AFC when it has the commands",
                 "[afc][afc_lane_info]") {
    helix::test::RegisteredBackend<AfcLaneInfoHelper> reg{
        std::vector<std::string>{"lane1", "lane2"}};
    AfcLaneInfoHelper& afc = *reg;
    // The AFC mock's own help, so mock mode offers these commands too.
    ScopedEnv mock_ams{"HELIX_MOCK_AMS", "afc"};
    MoonrakerClientMock mock;
    nlohmann::json help;
    mock.send_jsonrpc("printer.gcode.help", nlohmann::json::object(),
                      [&help](const nlohmann::json& reply) { help = reply; });
    afc.help_reply(help);

    REQUIRE(afc.apply_user_edit(0, edited_lane()).success());
    CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                     "AFC_SET_SPOOL_TEMP LANE=lane1 EXTRUDER_TEMP=210 BED_TEMP=60") == 1);
    CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                     "SET_FILAMENT_INFO LANE=lane1 VENDOR=\"Overture's\" NAME=\"Matte PLA\"") == 1);
    // AFC holds vendor and name now, so HelixScreen's record does not.
    const auto& record = afc.record(0);
    CHECK(record.brand.empty());
    CHECK(record.spool_name.empty());

    SECTION("an edit that changes only the weight sends only the weight") {
        afc.feed({{"AFC_stepper lane1",
                   {{"material", "PLA"},
                    {"color", "#112233"},
                    {"spool_vendor", "Overture's"},
                    {"filament_name", "Matte PLA"},
                    {"extruder_temp", 210},
                    {"bed_temp", 60}}}});
        afc.gcodes.clear();
        SlotInfo weighed = edited_lane();
        weighed.remaining_weight_g = 500.0f;
        REQUIRE(afc.apply_user_edit(0, weighed).success());
        CHECK(afc.gcodes == std::vector<std::string>{"SET_WEIGHT LANE=lane1 WEIGHT=500"});
    }
    SECTION("an undo AFC has not caught up with still sends the old values") {
        afc.feed({{"AFC_stepper lane1", {{"material", "PLA"}, {"color", "#112233"}}}});
        const SlotInfo red = afc.get_slot_info(0);
        SlotInfo blue = red;
        blue.material = "PETG";
        blue.color_rgb = 0x0000FF;
        REQUIRE(afc.apply_user_edit(0, blue).success());
        afc.gcodes.clear();
        REQUIRE(afc.apply_user_edit(0, red).success());
        CHECK(afc.sent_starting("SET_COLOR LANE=lane1 COLOR=112233"));
        CHECK(afc.sent_starting("SET_MATERIAL LANE=lane1 MATERIAL=PLA"));
    }
    SECTION("an edit that empties the lane empties each field AFC held") {
        SlotInfo held = edited_lane();
        held.remaining_weight_g = 415.0f;
        REQUIRE(afc.apply_user_edit(0, held).success());
        afc.gcodes.clear();
        REQUIRE(afc.apply_user_edit(0, SlotInfo{}).success());
        CHECK(afc.gcodes == std::vector<std::string>{
                                "SET_COLOR LANE=lane1 COLOR=", "SET_MATERIAL LANE=lane1 MATERIAL=",
                                "SET_WEIGHT LANE=lane1 WEIGHT=0",
                                "AFC_SET_SPOOL_TEMP LANE=lane1 EXTRUDER_TEMP=0 BED_TEMP=0",
                                "SET_FILAMENT_INFO LANE=lane1 VENDOR= NAME="});
    }
    SECTION("a Spoolman-linked lane takes all four from Spoolman") {
        afc.gcodes.clear();
        SlotInfo linked = edited_lane();
        linked.spoolman_id = 7;
        linked.bed_temp = 70;
        linked.brand = "Elegoo";
        REQUIRE(afc.apply_user_edit(1, linked).success());
        CHECK(afc.sent_starting("SET_SPOOL_ID LANE=lane2 SPOOL_ID=7"));
        CHECK_FALSE(afc.sent_starting("AFC_SET_SPOOL_TEMP"));
        CHECK_FALSE(afc.sent_starting("SET_FILAMENT_INFO"));
    }
    SECTION("an unlink sends again what AFC's empty SET_SPOOL_ID wipes") {
        // A lane AFC filled from Spoolman spool 7. Unlinking keeps the vendor and
        // temperatures in the editor, but AFC's clear_values() wipes them.
        afc.feed({{"AFC_stepper lane2",
                   {{"spool_id", 7},
                    {"spool_vendor", "Elegoo"},
                    {"material", "PLA"},
                    {"color", "#112233"},
                    {"extruder_temp", 210},
                    {"bed_temp", 70}}}});
        const SlotInfo linked = afc.get_slot_info(1);
        REQUIRE(linked.spoolman_id == 7);
        SlotInfo unlinked = linked;
        unlinked.unlink_as_different_filament(linked);
        afc.gcodes.clear();
        REQUIRE(afc.apply_user_edit(1, unlinked).success());
        const auto at = [&](const std::string& prefix) {
            return std::find_if(afc.gcodes.begin(), afc.gcodes.end(),
                                [&](const std::string& g) { return g.rfind(prefix, 0) == 0; }) -
                   afc.gcodes.begin();
        };
        const long sent = static_cast<long>(afc.gcodes.size());
        const auto unlink = at("SET_SPOOL_ID LANE=lane2 SPOOL_ID=");
        const auto temps = at("AFC_SET_SPOOL_TEMP LANE=lane2 EXTRUDER_TEMP=210 BED_TEMP=70");
        const auto vendor = at("SET_FILAMENT_INFO LANE=lane2 VENDOR=\"Elegoo\" NAME=");
        REQUIRE(unlink < sent);
        CHECK((temps > unlink && temps < sent));
        CHECK((vendor > unlink && vendor < sent));
    }
    SECTION("a picked product sends its own print temperature, not its range's middle") {
        afc.gcodes.clear();
        SlotInfo info = edited_lane();
        info.nozzle_temp_min = 190;
        info.nozzle_temp_max = 240;
        info.nozzle_temp_recommended = 220;
        info.bed_temp = 55;
        REQUIRE(afc.apply_user_edit(1, info).success());
        CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                         "AFC_SET_SPOOL_TEMP LANE=lane2 EXTRUDER_TEMP=220 BED_TEMP=55") == 1);
    }
    SECTION("a catalog product picked on an unnamed lane is AFC's filament name") {
        afc.gcodes.clear();
        SlotInfo info = edited_lane();
        info.brand = "SUNLU";
        info.spool_name.clear();
        info.catalog_id = "sunlu-pla-plus-2-0";
        info.product_name = "PLA+ 2.0";
        REQUIRE(afc.apply_user_edit(1, info).success());
        CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                         "SET_FILAMENT_INFO LANE=lane2 VENDOR=\"SUNLU\" NAME=\"PLA+ 2.0\"") == 1);
    }
    SECTION("a vendor that cannot be sent stays in HelixScreen's record") {
        afc.gcodes.clear();
        SlotInfo info = edited_lane();
        info.brand = "Red #1";
        REQUIRE(afc.apply_user_edit(1, info).success());
        CHECK_FALSE(afc.sent_starting("SET_FILAMENT_INFO"));
        CHECK(afc.record(1).brand == "Red #1");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC lane edit: an AFC is sent only the commands it lists",
                 "[afc][afc_lane_info]") {
    helix::test::RegisteredBackend<AfcLaneInfoHelper> reg{std::vector<std::string>{"lane1"}};
    AfcLaneInfoHelper& afc = *reg;
    afc.help_lists({"AFC_TOOLHEAD_CALIBRATION"});

    REQUIRE(afc.apply_user_edit(0, catalog_pick_lane()).success());
    CHECK(afc.sent_starting("SET_MATERIAL LANE=lane1"));
    CHECK_FALSE(afc.sent_starting("AFC_SET_SPOOL_TEMP"));
    CHECK_FALSE(afc.sent_starting("SET_FILAMENT_INFO"));
    CHECK_FALSE(afc.sent_starting("SET_FILAMENT_ID"));

    REQUIRE(afc.apply_user_edit(0, edited_lane()).success());
    CHECK(afc.record(0).brand == "Overture's");
    CHECK(afc.record(0).spool_name == "Matte PLA");

    // Once AFC has the command, the record's vendor and name reach it on the next save
    // even when that save does not change them. It still has no SET_FILAMENT_ID.
    afc.help_lists({"AFC_TOOLHEAD_CALIBRATION", "SET_FILAMENT_INFO"});
    afc.gcodes.clear();
    REQUIRE(afc.apply_user_edit(0, edited_lane()).success());
    CHECK(afc.sent_starting("SET_FILAMENT_INFO LANE=lane1 VENDOR=\"Overture's\""));
    CHECK(afc.record(0).brand.empty());
    REQUIRE(afc.apply_user_edit(0, catalog_pick_lane()).success());
    CHECK_FALSE(afc.sent_starting("SET_FILAMENT_ID"));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC lane edit: the Orca filament id goes to AFC when AFC has SET_FILAMENT_ID",
                 "[afc][afc_lane_info]") {
    helix::test::RegisteredBackend<AfcLaneInfoHelper> reg{
        std::vector<std::string>{"lane1", "lane2"}};
    AfcLaneInfoHelper& afc = *reg;

    SECTION("a catalog pick sends its Orca id") {
        afc.help_lists({"AFC_TOOLHEAD_CALIBRATION", "SET_FILAMENT_ID"});
        REQUIRE(afc.apply_user_edit(0, catalog_pick_lane()).success());
        CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                         "SET_FILAMENT_ID LANE=lane1 FILAMENT_ID=OFocyw69") == 1);

        afc.gcodes.clear();
        REQUIRE(afc.apply_user_edit(0, catalog_pick_lane()).success());
        CHECK_FALSE(afc.sent_starting("SET_FILAMENT_ID"));
    }
    SECTION("a linked spool's own Orca id wins over the catalog's") {
        afc.help_lists({"AFC_TOOLHEAD_CALIBRATION", "SET_FILAMENT_ID"});
        SlotInfo info = catalog_pick_lane();
        info.spoolman_id = 7;
        info.spoolman_orca_filament_id = "OFspool01";
        REQUIRE(afc.apply_user_edit(0, info).success());
        CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                         "SET_FILAMENT_ID LANE=lane1 FILAMENT_ID=OFspool01") == 1);
    }
    SECTION("a pick that no longer names a product clears the id") {
        afc.help_lists({"AFC_TOOLHEAD_CALIBRATION", "SET_FILAMENT_ID"});
        REQUIRE(afc.apply_user_edit(0, catalog_pick_lane()).success());
        afc.gcodes.clear();
        SlotInfo plain = catalog_pick_lane();
        plain.catalog_id.clear();
        plain.product_name.clear();
        plain.material = "Unobtainium";
        REQUIRE(afc.apply_user_edit(0, plain).success());
        CHECK(std::count(afc.gcodes.begin(), afc.gcodes.end(),
                         "SET_FILAMENT_ID LANE=lane1 FILAMENT_ID=") == 1);
    }
    SECTION("a family's Generic preset is not sent: AFC's lane names its own for the type") {
        afc.help_lists({"AFC_TOOLHEAD_CALIBRATION", "SET_FILAMENT_ID"});
        SlotInfo generic = catalog_pick_lane();
        generic.catalog_id.clear();
        generic.product_name.clear();
        REQUIRE(afc.apply_user_edit(0, generic).success());
        CHECK_FALSE(afc.sent_starting("SET_FILAMENT_ID"));
    }
    SECTION("an unlink resends the id AFC's clear_values() wiped") {
        afc.help_lists({"AFC_TOOLHEAD_CALIBRATION", "SET_FILAMENT_ID"});
        SlotInfo linked = catalog_pick_lane();
        linked.spoolman_id = 7;
        linked.spoolman_orca_filament_id = "OFocyw69";
        REQUIRE(afc.apply_user_edit(0, linked).success());
        afc.gcodes.clear();
        SlotInfo unlinked = catalog_pick_lane();
        unlinked.spoolman_id = 0;
        REQUIRE(afc.apply_user_edit(0, unlinked).success());
        const auto unlink =
            std::find(afc.gcodes.begin(), afc.gcodes.end(), "SET_SPOOL_ID LANE=lane1 SPOOL_ID=");
        const auto sent = std::find(afc.gcodes.begin(), afc.gcodes.end(),
                                    "SET_FILAMENT_ID LANE=lane1 FILAMENT_ID=OFocyw69");
        REQUIRE(unlink != afc.gcodes.end());
        REQUIRE(sent != afc.gcodes.end());
        CHECK(unlink < sent);
    }
}
