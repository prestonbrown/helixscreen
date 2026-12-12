// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_canvas.cpp
 * @brief An Elegoo CANVAS run by COSMOS's AFC fork: one AFC_canvas unit whose lanes
 *        are published three times over (AFC_canvas_lane, and the AFC_lane and
 *        AFC_stepper aliases), feeding a 4-way hub at the toolhead.
 *
 * tests/fixtures/afc_canvas_cc2.json is built from COSMOS's canvas.cfg and the fork's
 * get_status() methods; its provenance block names each source.
 */

#include "../lvgl_test_fixture.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_types.h"
#include "ams_unit_shell.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "printer_discovery.h"
#include "settings_manager.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/afc_wire.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

nlohmann::json canvas_fixture() {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string dir = pos != std::string::npos ? src.substr(0, pos) + "/tests/fixtures/"
                                                     : std::string("tests/fixtures/");
    std::ifstream f(dir + "afc_canvas_cc2.json");
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return j;
}

PrinterDiscovery discovered(const nlohmann::json& fixture) {
    PrinterDiscovery hw;
    hw.parse_objects(fixture["object_list"]);
    return hw;
}

} // namespace

namespace helix {

class AfcCanvasHelper : public AmsBackendAfc {
  public:
    /// Four lanes into @p hubs (a Box Turtle's by default), before any status.
    explicit AfcCanvasHelper(const std::vector<std::string>& hubs = {"Turtle_1"})
        : AmsBackendAfc(nullptr, nullptr) {
        const std::vector<std::string> lanes{"lane1", "lane2", "lane3", "lane4"};
        set_discovered_lanes(lanes, hubs);
        AfcTestAccess::initialize_slots(*this, lanes);
        running_ = true;
    }

    explicit AfcCanvasHelper(const PrinterDiscovery& hw) : AmsBackendAfc(nullptr, nullptr) {
        // As start() does: the discovered lanes become the slots before the first frame.
        set_discovered_lanes(hw.afc_lane_names(), hw.afc_hub_names());
        AfcTestAccess::initialize_slots(*this, hw.afc_lane_names());
        running_ = true;
    }
    ~AfcCanvasHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    std::vector<std::string> gcodes;
    AmsError execute_gcode(const std::string& gcode) override {
        gcodes.push_back(gcode);
        return AmsErrorHelper::success();
    }

    void feed(const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }

    /// The fixture's status, as Moonraker delivers it: only the subscribed objects.
    void feed_fixture(const PrinterDiscovery& hw) {
        const nlohmann::json status = canvas_fixture()["status"];
        nlohmann::json frame = nlohmann::json::object();
        const nlohmann::json subscribed = AmsBackendAfc::required_status_objects(hw);
        for (const auto& [key, fields] : subscribed.items()) {
            if (status.contains(key)) {
                frame[key] = status[key];
            }
        }
        feed(frame);
    }

    [[nodiscard]] size_t sent(std::string_view prefix) const {
        return static_cast<size_t>(
            std::count_if(gcodes.begin(), gcodes.end(),
                          [prefix](const std::string& g) { return g.rfind(prefix, 0) == 0; }));
    }

    [[nodiscard]] const helix::printer::DeviceAction* action(const std::string& id) const {
        actions_ = get_device_actions();
        for (const auto& a : actions_) {
            if (a.id == id) {
                return &a;
            }
        }
        return nullptr;
    }

  private:
    mutable std::vector<helix::printer::DeviceAction> actions_;
};

} // namespace helix

TEST_CASE("CANVAS: discovery counts each lane once and finds one unit", "[afc][afc_canvas]") {
    const auto hw = discovered(canvas_fixture());

    CHECK(hw.afc_lane_names() ==
          std::vector<std::string>{"CANVAS_1", "CANVAS_2", "CANVAS_3", "CANVAS_4"});
    CHECK(hw.afc_unit_object_names() == std::vector<std::string>{"AFC_canvas CANVAS_1"});
    CHECK(hw.afc_hub_names() == std::vector<std::string>{"toolhead_4way_hub"});
}

TEST_CASE("CANVAS: the subscription names each lane object once", "[afc][afc_canvas]") {
    const nlohmann::json objects =
        AmsBackendAfc::required_status_objects(discovered(canvas_fixture()));

    int lane_objects = 0;
    for (const auto& [key, fields] : objects.items()) {
        if (key.rfind("AFC_lane ", 0) == 0 || key.rfind("AFC_stepper ", 0) == 0 ||
            key.rfind("AFC_canvas_lane ", 0) == 0) {
            ++lane_objects;
        }
    }
    CHECK(lane_objects == 4);
    CHECK(objects.contains("AFC_canvas CANVAS_1"));
    CHECK(objects.contains("AFC_hub toolhead_4way_hub"));
}

namespace {

/// The objects COSMOS's boxturtle.cfg (meta-opencentauri/recipes-data/klipper-afc-addon/
/// files/boxturtle.cfg) registers: its lanes are `AFC_stepper laneN`, with no AFC_lane twin.
std::vector<std::string> box_turtle_objects() {
    return {"AFC",
            "AFC_extruder extruder",
            "mcu Turtle_1",
            "AFC_BoxTurtle Turtle_1",
            "temperature_sensor Turtle_1",
            "AFC_stepper lane1",
            "tmc2209 AFC_stepper lane1",
            "AFC_stepper lane2",
            "tmc2209 AFC_stepper lane2",
            "AFC_stepper lane3",
            "tmc2209 AFC_stepper lane3",
            "AFC_stepper lane4",
            "tmc2209 AFC_stepper lane4",
            "AFC_hub Turtle_1",
            "AFC_led AFC_Indicator",
            "AFC_buffer Turtle_1"};
}

/// The objects AFC-Klipper-Add-On's templates/AFC_Vivid_1.cfg registers: the drive and
/// selector motors are AFC_stepper objects, the lanes AFC_lane.
std::vector<std::string> vivid_objects() {
    return {"AFC",
            "AFC_vivid Vivid_1",
            "AFC_stepper Vivid_1_drive",
            "tmc2209 AFC_stepper Vivid_1_drive",
            "AFC_stepper Vivid_1_selector",
            "tmc2209 AFC_stepper Vivid_1_selector",
            "AFC_lane lane1",
            "AFC_lane lane2",
            "AFC_lane lane3",
            "AFC_lane lane4",
            "AFC_hub Vivid_1",
            "AFC_buffer Vivid_1_buffer",
            "AFC_extruder extruder",
            "AFC_led AFC_Indicator_1"};
}

/// Discovery over every unit's objects, each name once (units share AFC and the extruder).
PrinterDiscovery discovered_rig(const std::vector<std::vector<std::string>>& units) {
    nlohmann::json list = nlohmann::json::array();
    std::vector<std::string> seen;
    for (const auto& unit : units) {
        for (const auto& name : unit) {
            if (std::find(seen.begin(), seen.end(), name) == seen.end()) {
                seen.push_back(name);
                list.push_back(name);
            }
        }
    }
    PrinterDiscovery hw;
    hw.parse_objects(list);
    return hw;
}

std::vector<std::string> canvas_objects() {
    return canvas_fixture()["object_list"].get<std::vector<std::string>>();
}

/// The lane-carrying keys (AFC_lane / AFC_stepper / a unit's lane class) the AFC
/// subscription names, by the lane each one carries.
std::vector<std::string> subscribed_lane_keys(const PrinterDiscovery& hw) {
    const nlohmann::json objects = AmsBackendAfc::required_status_objects(hw);
    std::vector<std::string> out;
    for (const auto& [key, fields] : objects.items()) {
        if (key.rfind("AFC_lane ", 0) == 0 || key.rfind("AFC_stepper ", 0) == 0 ||
            afc::is_unit_lane_class_object(key)) {
            out.push_back(key);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

} // namespace

TEST_CASE("AFC discovery: a Box Turtle beside a CANVAS keeps both units' lanes, each once",
          "[afc][afc_canvas][printer_discovery]") {
    const auto hw = discovered_rig({box_turtle_objects(), canvas_objects()});

    CHECK(hw.afc_lane_names() == std::vector<std::string>{"CANVAS_1", "CANVAS_2", "CANVAS_3",
                                                          "CANVAS_4", "lane1", "lane2", "lane3",
                                                          "lane4"});
    CHECK(subscribed_lane_keys(hw) ==
          std::vector<std::string>{"AFC_lane CANVAS_1", "AFC_lane CANVAS_2", "AFC_lane CANVAS_3",
                                   "AFC_lane CANVAS_4", "AFC_stepper lane1", "AFC_stepper lane2",
                                   "AFC_stepper lane3", "AFC_stepper lane4"});
}

TEST_CASE("AFC discovery: a Box Turtle alone has its four AFC_stepper lanes",
          "[afc][afc_canvas][printer_discovery]") {
    const auto hw = discovered_rig({box_turtle_objects()});

    CHECK(hw.afc_lane_names() == std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"});
    CHECK(subscribed_lane_keys(hw) ==
          std::vector<std::string>{"AFC_stepper lane1", "AFC_stepper lane2", "AFC_stepper lane3",
                                   "AFC_stepper lane4"});
}

TEST_CASE("AFC discovery: a CANVAS alone subscribes each lane through AFC_lane only",
          "[afc][afc_canvas][printer_discovery]") {
    const auto hw = discovered_rig({canvas_objects()});

    CHECK(hw.afc_lane_names() ==
          std::vector<std::string>{"CANVAS_1", "CANVAS_2", "CANVAS_3", "CANVAS_4"});
    CHECK(subscribed_lane_keys(hw) ==
          std::vector<std::string>{"AFC_lane CANVAS_1", "AFC_lane CANVAS_2", "AFC_lane CANVAS_3",
                                   "AFC_lane CANVAS_4"});
}

TEST_CASE("AFC discovery: a ViViD's drive and selector motors are not lanes",
          "[afc][afc_canvas][printer_discovery]") {
    const auto hw = discovered_rig({vivid_objects()});

    CHECK(hw.afc_lane_names() == std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"});
}

TEST_CASE_METHOD(LVGLTestFixture, "CANVAS: the unit is one four-lane hub unit drawn as the CANVAS",
                 "[afc][afc_canvas][ams][tray]") {
    const auto hw = discovered(canvas_fixture());
    AfcCanvasHelper backend(hw);
    backend.feed_fixture(hw);

    const AmsSystemInfo info = backend.get_system_info();
    REQUIRE(info.units.size() == 1);
    const AmsUnit& unit = info.units[0];
    CHECK(unit.slot_count == 4);
    CHECK(unit.topology == PathTopology::HUB);
    CHECK(unit.has_hub_sensor);
    CHECK(info.current_slot == 0);
    CHECK(unit.slots.at(1).color_rgb == 0xE53935u);
    CHECK(unit.slots.at(2).material == "PETG");

    const auto* shell = helix::ui::tray::unit_shell_for(info, 0);
    REQUIRE(shell != nullptr);
    CHECK(std::string(shell->id) == "elegoo_canvas");
}

TEST_CASE_METHOD(LVGLTestFixture, "CANVAS: no control sends calibration or a bowden it cannot hold",
                 "[afc][afc_canvas]") {
    const auto hw = discovered(canvas_fixture());
    AfcCanvasHelper backend(hw);
    backend.feed_fixture(hw);

    // The hub sits 8 mm from the gears; the bowden slider starts at 100 mm. The row says
    // why it cannot be set, and no length reaches the hub.
    const auto* bowden = backend.action("bowden_length");
    REQUIRE(bowden != nullptr);
    CHECK_FALSE(bowden->enabled);
    CHECK(bowden->disable_reason.find('8') != std::string::npos);
    for (const float length : {100.0f, 450.0f}) {
        CHECK_FALSE(backend.execute_device_action("bowden_length", std::any(length)));
    }
    CHECK(backend.sent("SET_BOWDEN_LENGTH") == 0);
    // Its lanes have no espooler, so AFC registers no motor timer to reset.
    CHECK(backend.action("reset_motor") == nullptr);
    const auto* wizard = backend.action("calibration_wizard");
    REQUIRE(wizard != nullptr);
    CHECK_FALSE(wizard->enabled);
    CHECK_FALSE(wizard->disable_reason.empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "CANVAS: the --test rig is the fixture's machine",
                 "[afc][afc_canvas][mock]") {
    // HELIX_MOCK_AMS=canvas publishes the CANVAS objects canvas.cfg configures, aliases and all.
    const auto rig = helix::test::afc_rig("canvas");
    const auto fixture = discovered(canvas_fixture());
    CHECK(rig.discovery.afc_lane_names() == fixture.afc_lane_names());
    CHECK(rig.discovery.afc_unit_object_names() == fixture.afc_unit_object_names());
    CHECK(rig.discovery.afc_hub_names() == fixture.afc_hub_names());
    CHECK(rig.status.contains("AFC_canvas_lane CANVAS_1"));
    CHECK(rig.status.contains("AFC_stepper CANVAS_1"));

    helix::test::StartedAfc<> backend(rig);
    const AmsSystemInfo info = backend.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].slot_count == 4);
    const auto* shell = helix::ui::tray::unit_shell_for(info, 0);
    REQUIRE(shell != nullptr);
    CHECK(std::string(shell->id) == "elegoo_canvas");
}

TEST_CASE_METHOD(LVGLTestFixture, "CANVAS: lanes are numbered 1-4 as the unit prints them",
                 "[afc][afc_canvas][ams][lane-numbering]") {
    struct DefaultReset {
        ~DefaultReset() {
            SettingsManager::instance().set_lane_numbering_default(false);
        }
    } reset;
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    SECTION("a CANVAS counts from 1") {
        helix::test::RegisteredAfc<> canvas(helix::test::afc_rig("canvas"));
        ams.sync_from_backend();
        CHECK(helix::ui::lane_number(0) == 1);
    }
    SECTION("a Box Turtle keeps AFC's count from 0") {
        helix::test::RegisteredAfc<> turtle(helix::test::afc_rig("afc"));
        ams.sync_from_backend();
        CHECK(helix::ui::lane_number(0) == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC: no bowden length is sent before a hub states one",
                 "[afc][afc_canvas][device_actions]") {
    AfcCanvasHelper backend;

    const auto* bowden = backend.action("bowden_length");
    REQUIRE(bowden != nullptr);
    CHECK_FALSE(bowden->enabled);
    CHECK_FALSE(backend.execute_device_action("bowden_length", std::any(450.0f)));
    CHECK(backend.sent("SET_BOWDEN_LENGTH") == 0);

    // Once the hub states it, the slider sets it.
    backend.feed({{"AFC_hub Turtle_1", {{"state", false}, {"afc_bowden_length", 1285.0}}}});
    REQUIRE(backend.action("bowden_length")->enabled);
    CHECK(backend.execute_device_action("bowden_length", std::any(1300.0f)));
    CHECK(backend.sent("SET_BOWDEN_LENGTH HUB=Turtle_1 LENGTH=1300") == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AFC: a bowden length outside the slider's range is shown, not sent",
                 "[afc][afc_canvas][device_actions]") {
    AfcCanvasHelper backend;
    backend.feed({{"AFC_hub Turtle_1", {{"state", false}, {"afc_bowden_length", 50.0}}}});

    const auto* bowden = backend.action("bowden_length");
    REQUIRE(bowden != nullptr);
    CHECK_FALSE(bowden->enabled);
    CHECK(bowden->disable_reason.find("50") != std::string::npos);
    CHECK_FALSE(backend.execute_device_action("bowden_length", std::any(100.0f)));
    CHECK(backend.sent("SET_BOWDEN_LENGTH") == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC: each bowden slider shows and sets its own hub's length",
                 "[afc][afc_canvas][device_actions]") {
    // COSMOS can include canvas.cfg and boxturtle.cfg together: the CANVAS hub at the
    // toolhead (8 mm) and the Box Turtle's (450 mm), the Box Turtle's reported last.
    AfcCanvasHelper backend({"toolhead_4way_hub", "Turtle_1"});
    backend.feed({{"AFC_hub toolhead_4way_hub", {{"state", false}, {"afc_bowden_length", 8.0}}}});
    backend.feed({{"AFC_hub Turtle_1", {{"state", false}, {"afc_bowden_length", 450.0}}}});

    const auto* bowden = backend.action("bowden_length");
    REQUIRE(bowden != nullptr);
    CHECK_FALSE(bowden->enabled);
    CHECK_FALSE(backend.execute_device_action("bowden_length", std::any(450.0f)));
    CHECK(backend.sent("SET_BOWDEN_LENGTH HUB=toolhead_4way_hub") == 0);
}
