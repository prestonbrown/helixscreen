// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief Unit tests for AFC config-backed device actions
 *
 * Tests for AFC configuration file integration with device actions:
 * - Hub & Cutter settings (from AFC.cfg)
 * - Purge & Wipe settings (from AFC.cfg [AFC] poop/wipe + [AFC_poop] purge_length)
 * - Purge/wipe toggles via G-code (AFC_TOGGLE_MACRO)
 * - Tip method from AFC.cfg
 */

#include "../lvgl_test_fixture.h"
#include "afc_config_manager.h"
#include "afc_defaults.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "klipper_config_parser.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "test_helpers/afc_lane_feed.h"
#include "test_helpers/afc_test_access.h"

#include <algorithm>
#include <any>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::printer;

// Sample AFC.cfg content for tests — includes [AFC] poop/wipe and [AFC_poop] purge_length
static const char* kSampleAfcCfg = R"(
[AFC]
tool_start: direct
poop: True
wipe: False

[AFC_poop]
purge_length: 100

[AFC_hub Turtle_1]
cut: True
cut_dist: 42.5
afc_bowden_length: 450
assisted_retract: False
)";

namespace helix {

/**
 * @brief Test helper to access AmsBackendAfc private config members
 */
class AmsBackendAfcConfigHelper {
  public:
    static void set_configs_loaded(AmsBackendAfc& backend, bool loaded) {
        AfcTestAccess::configs_loaded(backend) = loaded;
    }

    static void create_configs(AmsBackendAfc& backend) {
        AfcTestAccess::afc_config(backend) = std::make_unique<AfcConfigManager>(nullptr);
    }

    static void load_test_configs(AmsBackendAfc& backend) {
        create_configs(backend);
        AfcTestAccess::afc_config(backend)->load_from_string(kSampleAfcCfg, "AFC/AFC.cfg");
        AfcTestAccess::configs_loaded(backend) = true;
    }

    static void set_tip_method(AmsBackendAfc& backend, TipMethod method) {
        AfcTestAccess::system_info(backend).tip_method = method;
    }
};
} // namespace helix

namespace {
/// Records what the backend would send to the printer.
class GcodeCapture : public AmsBackendAfc {
  public:
    GcodeCapture() : AmsBackendAfc(nullptr, nullptr) {}
    AmsError execute_gcode(const std::string& gcode) override {
        sent.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> /*on_complete*/,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool /*silent*/) override {
        sent.push_back(gcode);
        refuse = std::move(on_error);
        return AmsErrorHelper::success();
    }
    std::vector<std::string> sent;
    helix::SharedCallback<void(const MoonrakerError&)> refuse; ///< The last command's on_error
};
} // namespace

// Helper to find action by ID
static const DeviceAction* find_action(const std::vector<DeviceAction>& actions,
                                       const std::string& id) {
    auto it = std::find_if(actions.begin(), actions.end(),
                           [&id](const DeviceAction& a) { return a.id == id; });
    return it != actions.end() ? &(*it) : nullptr;
}

namespace {

/// A backend whose AFC.cfg was fetched from a mock printer.
struct ConfigFetchFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    AmsBackendAfc backend{nullptr, nullptr};

    ConfigFetchFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        // A config root holding other files: AFC's own answer 404.
        api->transfers_mock().set_config_files({{"printer.cfg", "[printer]\n"}});
    }

    std::vector<DeviceAction> fetch() {
        AfcTestAccess::afc_config(backend) = std::make_unique<AfcConfigManager>(api.get());
        AfcTestAccess::afc_config(backend)->load("AFC/AFC.cfg", nullptr);
        AmsBackendAfcConfigHelper::set_configs_loaded(backend, true);
        return backend.get_device_actions();
    }

    [[nodiscard]] size_t downloads_of(const std::string& path) const {
        const auto& all = api->transfers_mock().config_downloads();
        return static_cast<size_t>(std::count(all.begin(), all.end(), path));
    }
};

constexpr const char* kConfigBackedIds[] = {
    "hub_cut_enabled", "hub_cut_dist", "hub_bowden_length", "assisted_retract",
    "purge_enabled",   "purge_length", "brush_enabled"};

} // namespace

TEST_CASE_METHOD(ConfigFetchFixture, "A printer with no AFC.cfg drops the settings it would hold",
                 "[ams][afc][device_actions][config]") {
    // COSMOS keeps AFC's config read-only beside Klipper's: the fetch finds no file.
    const auto actions = fetch();

    CHECK(downloads_of("AFC/AFC.cfg") == 1);
    size_t present = 0;
    for (const char* id : kConfigBackedIds) {
        present += find_action(actions, id) != nullptr ? 1 : 0;
    }
    CHECK(present == 0);
    // Actions that need no config file stay.
    CHECK(find_action(actions, "calibration_wizard") != nullptr);
}

TEST_CASE_METHOD(ConfigFetchFixture,
                 "A failed AFC.cfg fetch is retried once, then its settings say so",
                 "[ams][afc][device_actions][config]") {
    api->transfers_mock().set_config_file_error("AFC/AFC.cfg",
                                                MoonrakerError::timeout("download_file", 5000));
    const auto actions = fetch();

    CHECK(downloads_of("AFC/AFC.cfg") == 2);
    const auto* purge = find_action(actions, "purge_length");
    REQUIRE(purge != nullptr);
    CHECK_FALSE(purge->enabled);
    CHECK(purge->disable_reason == "Could not read the AFC config");
}

TEST_CASE("Purge and brush toggles send their AFC_TOGGLE_MACRO command",
          "[ams][afc][device_actions][config]") {
    GcodeCapture backend;
    AmsBackendAfcConfigHelper::load_test_configs(backend);

    CHECK(backend.execute_device_action("purge_enabled", std::any(false)).success());
    CHECK(backend.execute_device_action("brush_enabled", std::any(true)).success());
    CHECK(backend.sent ==
          std::vector<std::string>{"AFC_TOGGLE_MACRO POOP=0", "AFC_TOGGLE_MACRO WIPE=1"});

    // AFC publishes neither, so the switches hold what was sent until AFC refuses it.
    const auto shown = [&](const char* id) {
        const auto actions = backend.get_device_actions();
        const auto* a = find_action(actions, id);
        return a != nullptr && std::any_cast<bool>(a->current_value);
    };
    CHECK_FALSE(shown("purge_enabled"));
    CHECK(shown("brush_enabled"));
    backend.refuse(MoonrakerError::timeout("printer.gcode.script", 1000));
    CHECK(shown("brush_enabled"));
    MoonrakerError refused;
    refused.type = MoonrakerErrorType::JSON_RPC_ERROR;
    backend.refuse(refused);
    CHECK_FALSE(shown("brush_enabled"));
}

TEST_CASE("AFC tip method follows AFC.cfg, and is none when it does not load",
          "[ams][afc][device_actions][config][tip_method]") {
    AmsBackendAfc backend(nullptr, nullptr);
    CHECK(backend.get_system_info().tip_method == TipMethod::NONE); // before AFC.cfg

    struct Case {
        const char* name;
        const char* cfg;
        TipMethod want;
    };
    const Case cases[] = {
        {"tool_cut", "[AFC]\ntool_cut: True\nform_tip: False\n", TipMethod::CUT},
        {"hub cut", "[AFC]\ntool_cut: False\n[AFC_hub Turtle_1]\ncut: True\n", TipMethod::CUT},
        {"form_tip", "[AFC]\ntool_cut: False\nform_tip: True\n", TipMethod::TIP_FORM},
        {"cut wins over form_tip", "[AFC]\ntool_cut: True\nform_tip: True\n", TipMethod::CUT},
        {"both off", "[AFC]\ntool_cut: False\nform_tip: False\n", TipMethod::NONE},
    };
    for (const Case& c : cases) {
        AmsBackendAfcConfigHelper::set_tip_method(backend, TipMethod::CUT);
        AmsBackendAfcConfigHelper::create_configs(backend);
        AfcTestAccess::afc_config(backend)->load_from_string(c.cfg, "AFC/AFC.cfg");
        AfcTestAccess::update_tip_method_from_config(backend);
        CAPTURE(c.name);
        CHECK(backend.get_system_info().tip_method == c.want);
    }

    // A failed load: the method is unknown again.
    AmsBackendAfcConfigHelper::set_tip_method(backend, TipMethod::CUT);
    AmsBackendAfcConfigHelper::create_configs(backend);
    AfcTestAccess::update_tip_method_from_config(backend);
    CHECK(backend.get_system_info().tip_method == TipMethod::NONE);
}

TEST_CASE("Speed multipliers scale each lane's configured speed into AFC's own units",
          "[ams][afc][device_actions][config]") {
    GcodeCapture backend;
    helix::test::init_afc_lanes(backend, {"lane1", "lane2"});
    const auto offered = [&](const char* id) {
        const auto actions = backend.get_device_actions();
        const auto* a = find_action(actions, id);
        return a != nullptr && a->enabled;
    };
    // Without the lanes' speeds a multiplier has no mm/s to become.
    CHECK_FALSE(offered("speed_fwd"));
    CHECK_FALSE(offered("speed_rev"));

    // lane1 takes its unit's speed over [AFC]'s, lane2 its own.
    AfcTestAccess::apply_configfile_topology(
        backend, AmsBackendAfc::parse_configfile_topology(nlohmann::json::parse(R"({
            "result": {"status": {"configfile": {"settings": {
                "afc": {"long_moves_speed": 100.0, "rev_long_moves_speed_factor": 0.9},
                "afc_boxturtle turtle_1": {"long_moves_speed": 80.0,
                                           "rev_long_moves_speed_factor": 0.9},
                "afc_stepper lane1": {"unit": "Turtle_1:1"},
                "afc_stepper lane2": {"unit": "Turtle_1:2", "long_moves_speed": 300.0}}}}}})",
                                                                                nullptr, false)));

    const auto actions = backend.get_device_actions();
    const auto* fwd = find_action(actions, "speed_fwd");
    const auto* rev = find_action(actions, "speed_rev");
    REQUIRE(fwd != nullptr);
    REQUIRE(rev != nullptr);
    // AFC takes 50 to 500 mm/s, and lane1 at 80 and lane2 at 300 both stay inside it.
    CHECK(fwd->min_value == Catch::Approx(0.625f));
    CHECK(fwd->max_value == Catch::Approx(500.0f / 300.0f));
    CHECK(std::any_cast<float>(rev->current_value) == Catch::Approx(0.9f));

    REQUIRE(backend.execute_device_action("speed_fwd", std::any(1.5f)).success());
    REQUIRE(backend.execute_device_action("speed_rev", std::any(1.1f)).success());
    CHECK_FALSE(backend.execute_device_action("speed_rev", std::any(1.5f)).success());
    CHECK(backend.sent ==
          std::vector<std::string>{"SET_LONG_MOVE_SPEED LANE=lane1 FWD_SPEED=120.0\n"
                                   "SET_LONG_MOVE_SPEED LANE=lane2 FWD_SPEED=450.0",
                                   "SET_LONG_MOVE_SPEED LANE=lane1 RWD_FACTOR=1.10\n"
                                   "SET_LONG_MOVE_SPEED LANE=lane2 RWD_FACTOR=1.10"});
}

TEST_CASE("AFC default sections and actions are consistent", "[defaults][afc]") {
    std::set<std::string> sections;
    for (const auto& s : afc_default_sections()) {
        INFO("section: " << s.id);
        CHECK(sections.insert(s.id).second);
    }

    std::set<std::string> actions;
    for (const auto& a : afc_default_actions()) {
        INFO("action: " << a.id);
        CHECK(actions.insert(a.id).second);
        CHECK(sections.count(a.section) == 1);
        if (a.type == ActionType::SLIDER) {
            CHECK(a.min_value < a.max_value);
            CHECK(a.current_value.has_value());
        }
    }
}

// Realistic AFC.cfg content for test fixtures
static const std::string kAfcCfgContent = R"(# AFC Configuration
[AFC]
tool_start: extruder
tool_end: extruder
default_material_temps: PLA:210, ABS:250, PETG:235

[AFC_hub Turtle_1]
afc_bowden_length: 450
cut: True
cut_dist: 40
assisted_retract: False

[AFC_stepper lane1]
extruder: extruder
hub: Turtle_1

[AFC_stepper lane2]
extruder: extruder
hub: Turtle_1
)";

// Dirty tracking

TEST_CASE("AfcConfigManager write_key that fails puts the file's values back", "[afc_config]") {
    AfcConfigManager mgr(nullptr); // no API: every write fails
    mgr.load_from_string(kAfcCfgContent, "AFC/AFC.cfg");

    bool answered = false;
    bool ok = true;
    mgr.write_key("AFC_hub Turtle_1", "cut_dist", "55", [&](bool success, const std::string&) {
        answered = true;
        ok = success;
    });

    CHECK(answered);
    CHECK_FALSE(ok);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 40);
    CHECK_FALSE(mgr.has_unsaved_changes());
}

// Discard changes

TEST_CASE("AfcConfigManager discard reverts to original content", "[afc_config]") {
    AfcConfigManager mgr(nullptr);

    // Load content
    mgr.load_from_string(kAfcCfgContent, "AFC/AFC.cfg");

    // Verify original values
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "afc_bowden_length") == 450);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 40);

    // Modify values
    mgr.parser().set("AFC_hub Turtle_1", "afc_bowden_length", "600");
    mgr.parser().set("AFC_hub Turtle_1", "cut_dist", "50");

    // Verify modifications took effect
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "afc_bowden_length") == 600);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 50);

    // Discard changes
    mgr.discard_changes();

    // Verify original values are restored
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "afc_bowden_length") == 450);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 40);
    CHECK_FALSE(mgr.has_unsaved_changes());
}

// AFC TD-1 scanner readings (td1_color / td1_td / td1_scan_time on a lane object)
// land in the slot's generic scan fields (#1151).

using json = nlohmann::json;

namespace {

class Td1Helper : public AmsBackendAfc {
  public:
    Td1Helper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2"};
        AfcTestAccess::initialize_slots(*this, names);
    }
    void feed_lane(const json& data) {
        json params;
        params["AFC_stepper lane1"] = data;
        json notification;
        notification["params"] = json::array({params, 0.0});
        handle_status_update(notification);
    }
};

} // namespace

TEST_CASE("TD-1 lane scan populates the generic slot scan fields", "[ams][afc][td1]") {
    Td1Helper afc;
    afc.feed_lane({{"material", "PLA"},
                   {"color", "#112233"},
                   {"td1_color", "FF8800"},
                   {"td1_td", 1.7},
                   {"td1_scan_time", "2026-10-08T09:30:00"}});

    const SlotInfo slot = afc.get_slot_info(0);
    REQUIRE(slot.has_scan());
    CHECK(*slot.scanned_color_rgb == 0xFF8800);
    CHECK(slot.scanned_td == Catch::Approx(1.7f));
    CHECK(slot.scanned_time == "2026-10-08T09:30:00");
    // The scan is a hint: the lane's own colour is untouched.
    CHECK(slot.color_rgb == 0x112233);
}

TEST_CASE("TD-1 absent, empty and malformed readings", "[ams][afc][td1]") {
    Td1Helper afc;
    struct Row {
        const char* lane;
        bool scanned;
    };
    // In order on one lane: deltas over what it already holds.
    const Row rows[] = {
        {R"({"material":"PLA"})", false},
        {R"({"td1_color":"","td1_td":"","td1_scan_time":""})", false},
        {R"({"td1_color":"00FF00"})", true},
        {R"({"td1_color":"not-a-colour"})", true}, // changes nothing
        {R"({"td1_color":""})", false},            // clears the scan
    };
    for (const Row& row : rows) {
        INFO(row.lane);
        afc.feed_lane(nlohmann::json::parse(row.lane));
        const SlotInfo slot = afc.get_slot_info(0);
        REQUIRE(slot.has_scan() == row.scanned);
        if (row.scanned) {
            CHECK(*slot.scanned_color_rgb == 0x00FF00);
        } else {
            CHECK(slot.scanned_td < 0.0f);
        }
    }
}
