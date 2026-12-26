// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail.h"
#include "ui_insert_notice.h"
#include "ui_test_utils.h"
#include "ui_update_queue.h"

#include "../test_helpers/filament_slot_override_store_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/update_queue_test_access.h"
#include "ace_slot_parse.h"
#include "ams_backend_ace.h"
#include "ams_bypass_policy.h"
#include "ams_state.h"
#include "ams_types.h"
#include "config.h"
#include "fake_moonraker_client.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_translation.h"
#include "lvgl_ui_test_fixture.h"
#include "macro_choice.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_types.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/ace_backend_test_helper.h"
#include "test_helpers/ace_test_access.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <any>
#include <filesystem>
#include <json.hpp> // nlohmann/json from libhv
#include <memory>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AceTestAccess;
using helix::AmsAction;
using helix::AmsBackend;
using helix::AmsBackendAce;
using helix::AmsSystemInfo;
using helix::AmsType;
using helix::DryerInfo;
using helix::PathSegment;
using helix::PathTopology;
using helix::SlotInfo;
using helix::SlotStatus;

using json = nlohmann::json;
using namespace ace_fixtures;

namespace {
// Per-test tmp cache dir — same idiom as IFS/Snapmaker tests.
struct AceTmpCacheDir {
    std::filesystem::path path;
    explicit AceTmpCacheDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() /
               ("ace_cache_" + suffix + "_" + std::to_string(::getpid()));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~AceTmpCacheDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Build a single-slot ace object payload. `status_str` is one of "empty",
// "available", "loaded", "ready". `color_rgb` is packed as a [r,g,b] array
// (ValgACE's native format). `material_str` goes into "type". `rfid` is the
// bay's tag-reader flag: true means the colour and type came off the spool's
// tag, false means the hub is stating its own memory of the bay.
json make_ace_slot_payload(const std::string& status_str, uint32_t color_rgb,
                           const std::string& material_str, const json& rfid = json(false)) {
    uint8_t r = (color_rgb >> 16) & 0xFF;
    uint8_t g = (color_rgb >> 8) & 0xFF;
    uint8_t b = color_rgb & 0xFF;
    return json{
        {"model", "ACE Pro"},
        {"firmware", "1.2.3"},
        {"status", "ready"},
        {"slots", json::array({json{{"status", status_str},
                                    {"color", json::array({r, g, b})},
                                    {"type", material_str},
                                    {"rfid", rfid}}})},
    };
}

// Build a native Anycubic GoKlipper `filament_hub` get_status() payload (the
// FLAT, single-hub schema Rinkhals firmware exposes): 4 slots, one "ready"
// PLA slot with an RGB color, the rest "empty"; a live "dryer" object in the
// "drying" state; and current_filament "0-1" (local slot 1 loaded).
// GET /server/ace/status result: instance 0's get_status() verbatim plus the
// ACEPRO bridge's envelope keys (instance_index, instances[], ace_manager,
// ace_instance_count).
json make_kobra_rest_status_result() {
    json result = make_kobra_instance_object();
    result["instance_index"] = 0;
    result["instances"] = json::array({make_kobra_instance_object()});
    result["ace_manager"] = make_kobra_manager_object(2);
    result["ace_instance_count"] = 1;
    return result;
}

json make_native_filament_hub_payload() {
    return json{
        {"status", "ready"},
        {"temp", 28},
        {"enable_rfid", 1},
        {"fan_speed", 0},
        {"feed_assist_count", 0},
        {"cont_assist_time", 0.0},
        {"dryer",
         json{
             {"status", "drying"},
             {"target_temp", 55},
             {"duration", 240},
             {"remain_time", 10800},
         }},
        {"slots", json::array({
                      json{{"index", 0},
                           {"status", "empty"},
                           {"sku", ""},
                           {"type", ""},
                           {"color", json::array({0, 0, 0})}},
                      json{{"index", 1},
                           {"status", "ready"},
                           {"sku", ""},
                           {"type", "PLA"},
                           {"color", json::array({255, 85, 0})}},
                      json{{"index", 2},
                           {"status", "empty"},
                           {"sku", ""},
                           {"type", ""},
                           {"color", json::array({0, 0, 0})}},
                      json{{"index", 3},
                           {"status", "empty"},
                           {"sku", ""},
                           {"type", ""},
                           {"color", json::array({0, 0, 0})}},
                  })},
        {"current_filament", "0-1"},
    };
}

} // namespace

// ============================================================================
// Type and Topology Tests
// ============================================================================

TEST_CASE("ACE returns correct type", "[ams][ace][type]") {
    AmsBackendAceTestHelper helper;
    REQUIRE(helper.get_type() == AmsType::ACE);
}

TEST_CASE("ACE clear_fault leaves a fault the unit still reports and sends nothing",
          "[ams][ace][clear_fault]") {
    AmsBackendAceTestHelper helper;
    helper.set_test_action(AmsAction::ERROR);

    REQUIRE(helper.get_test_system_info().action == AmsAction::ERROR);
    const AmsError result = helper.clear_fault(0);
    INFO("clear_fault answered: " << result.technical_msg);

    // ACE mirrors the unit's own status, so clearing only the mirror would
    // hide the fault until the next frame raised it again.
    CHECK(result.result == AmsResult::NOT_SUPPORTED);
    CHECK(helper.get_test_system_info().action == AmsAction::ERROR);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("ACE uses hub topology", "[ams][ace][topology]") {
    // ACE uses hub topology (4 slots merge to single output)
    AmsBackendAceTestHelper helper;
    REQUIRE(helper.get_topology() == PathTopology::HUB);
}

TEST_CASE("ACE without a master switch reports no bypass", "[ams][ace][bypass]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);

    // A hub that never publishes ace_pro_enabled has no switch to throw.
    AceTestAccess::parse_ace(helper, make_ace_slot_payload("ready", 0xFF5500, "PLA"));

    REQUIRE_FALSE(helper.get_test_system_info().supports_bypass);
    REQUIRE_FALSE(helper.is_bypass_active());

    auto err = helper.enable_bypass();
    REQUIRE(!err.success());
    REQUIRE(err.result == helix::AmsResult::WRONG_STATE);
}

// ============================================================================
// Bypass via the ACE master switch (prestonbrown/helixscreen#1677)
//
// `ace_pro_enabled` gates the whole ACE path. Rigs that run a fifth spool by
// hand turn it off, which is what bypass means on this hardware.
// ============================================================================

TEST_CASE("ACE bypass follows the driver's master switch", "[ams][ace][bypass][1677]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helper.set_bypass_macros(helix::BypassMacros{"ACE_BYPASS_ON", "ACE_BYPASS_OFF"});

    AceTestAccess::parse_ace(helper, make_kobra_instance_object());

    SECTION("switch on: the ACE feeds the toolhead, so bypass is not active") {
        AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));

        CHECK(helper.get_test_system_info().supports_bypass);
        CHECK_FALSE(helper.is_bypass_active());
    }

    SECTION("switch off: the ACE path is disabled, so bypass is active") {
        json mgr = make_kobra_manager_object(-1);
        mgr["ace_pro_enabled"] = false;
        AceTestAccess::parse_ace(helper, mgr);

        CHECK(helper.get_test_system_info().supports_bypass);
        CHECK(helper.is_bypass_active());
    }

    SECTION("engaging bypass sends the configured macro") {
        AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));

        REQUIRE(helper.enable_bypass().success());
        REQUIRE(helper.captured_gcodes.size() == 1);
        CHECK(helper.captured_gcodes[0] == "ACE_BYPASS_ON");

        REQUIRE(helper.disable_bypass().success());
        REQUIRE(helper.captured_gcodes.size() == 2);
        CHECK(helper.captured_gcodes[1] == "ACE_BYPASS_OFF");
    }

    SECTION("a seated tool refuses, rather than reporting a success the macro will reject") {
        AceTestAccess::parse_ace(helper, make_kobra_manager_object(2));
        REQUIRE(helper.get_test_system_info().filament_loaded);

        auto err = helper.enable_bypass();
        CHECK(!err.success());
        CHECK(err.result == helix::AmsResult::WRONG_STATE);
        CHECK(helper.captured_gcodes.empty());
    }
}

// ----------------------------------------------------------------------------
// Resolving the macros from discovery. The pure overload, so no SettingsManager
// is involved.
// ----------------------------------------------------------------------------

namespace {
helix::PrinterDiscovery discovery_with(const std::vector<std::string>& objects) {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json(objects));
    return hw;
}

const helix::BypassMacros kAceBypass{helix::ace::kBypassOnMacro, helix::ace::kBypassOffMacro};
} // namespace

TEST_CASE("Bypass macros resolve from discovery", "[ams][ace][bypass][1677]") {
    SECTION("both conventional macros present: auto-detected") {
        auto hw = discovery_with(
            {"configfile", "ace", "gcode_macro ACE_BYPASS_ON", "gcode_macro ACE_BYPASS_OFF"});

        const auto macros = helix::resolve_bypass_macros(hw, kAceBypass, "auto", "auto");
        CHECK(macros.on == "ACE_BYPASS_ON");
        CHECK(macros.off == "ACE_BYPASS_OFF");
    }

    SECTION("neither present: no bypass offered") {
        auto hw = discovery_with({"configfile", "ace"});

        const auto macros = helix::resolve_bypass_macros(hw, kAceBypass, "auto", "auto");
        CHECK(macros.on.empty());
        CHECK(macros.off.empty());
    }

    SECTION("only one half present: neither offered, since it cannot round-trip") {
        auto hw = discovery_with({"configfile", "ace", "gcode_macro ACE_BYPASS_ON"});

        const auto macros = helix::resolve_bypass_macros(hw, kAceBypass, "auto", "auto");
        CHECK(macros.on.empty());
        CHECK(macros.off.empty());
    }

    SECTION("an explicit override is honoured even when discovery has not seen it") {
        auto hw = discovery_with({"configfile", "ace"});

        const auto macros =
            helix::resolve_bypass_macros(hw, kAceBypass, "MY_BYPASS_ON", "MY_BYPASS_OFF");
        CHECK(macros.on == "MY_BYPASS_ON");
        CHECK(macros.off == "MY_BYPASS_OFF");
    }

    SECTION("detection looks for the names the caller supplies, not ACE's") {
        auto hw =
            discovery_with({"configfile", "gcode_macro ACE_BYPASS_ON", "gcode_macro ACE_BYPASS_OFF",
                            "gcode_macro PATH_BYPASS_ON", "gcode_macro PATH_BYPASS_OFF"});

        const auto macros = helix::resolve_bypass_macros(
            hw, helix::BypassMacros{"PATH_BYPASS_ON", "PATH_BYPASS_OFF"}, "auto", "auto");
        CHECK(macros.on == "PATH_BYPASS_ON");
        CHECK(macros.off == "PATH_BYPASS_OFF");
    }

    SECTION("an override on one half still needs the other to resolve") {
        auto hw = discovery_with({"configfile", "ace"});

        const auto macros = helix::resolve_bypass_macros(hw, kAceBypass, "MY_BYPASS_ON", "auto");
        CHECK(macros.on.empty());
        CHECK(macros.off.empty());
    }
}

TEST_CASE("macro choice: auto or empty is the detected macro, anything else is verbatim",
          "[ams][bypass][macro_choice]") {
    CHECK(helix::resolve_macro_choice("auto", "MHC_OPEN") == "MHC_OPEN");
    CHECK(helix::resolve_macro_choice("", "MHC_OPEN") == "MHC_OPEN");
    CHECK(helix::resolve_macro_choice("OPEN", "MHC_OPEN") == "OPEN");
    CHECK(helix::resolve_macro_choice("auto", "").empty());
    CHECK(helix::macro_choice_or_auto("") == "auto");
    CHECK(helix::macro_choice_or_auto("MY_BYPASS_ON") == "MY_BYPASS_ON");
}

TEST_CASE("Bypass macro options list the printer's bypass macros after auto",
          "[ams][ace][bypass][macro_choice]") {
    auto hw = discovery_with({"configfile", "ace", "gcode_macro MY_BYPASS_ON",
                              "gcode_macro ACE_BYPASS_OFF", "gcode_macro PRINT_START"});
    CHECK(helix::bypass_macro_options(hw) ==
          std::vector<std::string>{"auto", "ACE_BYPASS_OFF", "MY_BYPASS_ON"});
    CHECK(helix::bypass_macro_options(discovery_with({"configfile", "ace"})).empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE bypass macros are picked from device action dropdowns",
                 "[ams][ace][bypass][macro_choice]") {
    helix::Config::get_instance();
    auto& settings = helix::SettingsManager::instance();
    settings.set_ace_bypass_on_macro("auto");
    settings.set_ace_bypass_off_macro("auto");

    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helper.set_discovery(discovery_with({"configfile", "ace", "gcode_macro ACE_BYPASS_ON",
                                         "gcode_macro ACE_BYPASS_OFF", "gcode_macro MY_BYPASS_ON",
                                         "gcode_macro MY_BYPASS_OFF"}));
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));

    auto find = [&](const std::string& id) -> std::optional<helix::printer::DeviceAction> {
        for (auto& a : helper.get_device_actions()) {
            if (a.id == id) {
                return a;
            }
        }
        return std::nullopt;
    };
    const auto on = find("ace_bypass_on_macro");
    REQUIRE(on.has_value());
    CHECK(on->type == helix::printer::ActionType::DROPDOWN);
    CHECK(on->options == std::vector<std::string>{"auto", "ACE_BYPASS_OFF", "ACE_BYPASS_ON",
                                                  "MY_BYPASS_OFF", "MY_BYPASS_ON"});
    CHECK(std::any_cast<std::string>(on->current_value) == "auto");
    REQUIRE(find("ace_bypass_off_macro").has_value());

    REQUIRE(helper.enable_bypass().success());
    CHECK(helper.captured_gcodes.back() == "ACE_BYPASS_ON");

    REQUIRE(
        helper.execute_device_action("ace_bypass_on_macro", std::string("MY_BYPASS_ON")).success());
    REQUIRE(helper.execute_device_action("ace_bypass_off_macro", std::string("MY_BYPASS_OFF"))
                .success());
    CHECK(settings.get_ace_bypass_on_macro() == "MY_BYPASS_ON");
    CHECK(std::any_cast<std::string>(find("ace_bypass_on_macro")->current_value) == "MY_BYPASS_ON");

    REQUIRE(helper.disable_bypass().success());
    CHECK(helper.captured_gcodes.back() == "MY_BYPASS_OFF");

    CHECK_FALSE(helper.execute_device_action("ace_bypass_on_macro", std::string()).success());

    settings.set_ace_bypass_on_macro("auto");
    settings.set_ace_bypass_off_macro("auto");
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE applies stored bypass macro choices on discovery",
                 "[ams][ace][bypass][macro_choice]") {
    helix::Config::get_instance();
    auto& settings = helix::SettingsManager::instance();
    const auto discovery = discovery_with({"configfile", "ace", "gcode_macro ACE_BYPASS_ON",
                                           "gcode_macro ACE_BYPASS_OFF", "gcode_macro MY_BYPASS_ON",
                                           "gcode_macro MY_BYPASS_OFF"});

    SECTION("a stored choice overrides the detected macro") {
        settings.set_ace_bypass_on_macro("MY_BYPASS_ON");
        settings.set_ace_bypass_off_macro("MY_BYPASS_OFF");
    }
    SECTION("no stored choice: the detected macros") {
        settings.set_ace_bypass_on_macro("auto");
        settings.set_ace_bypass_off_macro("auto");
    }
    const bool overridden = settings.get_ace_bypass_on_macro() != "auto";

    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helper.set_discovery(discovery);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));

    REQUIRE(helper.enable_bypass().success());
    CHECK(helper.captured_gcodes.back() == (overridden ? "MY_BYPASS_ON" : "ACE_BYPASS_ON"));
    REQUIRE(helper.disable_bypass().success());
    CHECK(helper.captured_gcodes.back() == (overridden ? "MY_BYPASS_OFF" : "ACE_BYPASS_OFF"));

    settings.set_ace_bypass_on_macro("auto");
    settings.set_ace_bypass_off_macro("auto");
}

TEST_CASE("ACE names no bypass macros, so it offers no bypass", "[ams][ace][bypass][1677]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);

    // The switch exists, but nothing safe is configured to throw it.
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));

    CHECK_FALSE(helper.get_test_system_info().supports_bypass);
    CHECK(helper.enable_bypass().result == helix::AmsResult::WRONG_STATE);
}

// ============================================================================
// Dryer Default State Tests
// ============================================================================

TEST_CASE("ACE dryer defaults", "[ams][ace][dryer]") {
    AmsBackendAceTestHelper helper;
    DryerInfo dryer = helper.get_test_dryer_info();

    // ACE always reports dryer as supported
    REQUIRE(dryer.supported == true);
    REQUIRE(dryer.allows_during_print == false); // Safe default: block during print

    // Default state should be inactive
    REQUIRE(dryer.active == false);

    // Should have reasonable temperature limits
    REQUIRE(dryer.min_temp_c >= 30.0f);
    REQUIRE(dryer.min_temp_c <= 40.0f);
    REQUIRE(dryer.max_temp_c >= 50.0f);
    REQUIRE(dryer.max_temp_c <= 80.0f);

    // Should have reasonable duration limit
    REQUIRE(dryer.max_duration_min >= 480);  // At least 8 hours
    REQUIRE(dryer.max_duration_min <= 1440); // At most 24 hours
}

TEST_CASE("ACE dryer progress calculation", "[ams][ace][dryer]") {
    DryerInfo dryer;
    dryer.supported = true;
    dryer.active = true;
    dryer.duration_min = 240;  // 4 hours
    dryer.remaining_min = 120; // 2 hours left

    // Should be 50% complete
    REQUIRE(dryer.get_progress_pct() == 50);

    // When not active, progress should be -1
    dryer.active = false;
    REQUIRE(dryer.get_progress_pct() == -1);
}

TEST_CASE("ACE drying presets available", "[ams][ace][dryer]") {
    AmsBackendAceTestHelper helper;
    auto presets = helper.get_drying_presets();

    // Should have at least 3 presets (PLA, PETG, ABS)
    REQUIRE(presets.size() >= 3);

    // Verify PLA preset exists and has reasonable values
    bool found_pla = false;
    for (const auto& preset : presets) {
        if (preset.name == "PLA") {
            found_pla = true;
            REQUIRE(preset.temp_c >= 40.0f);
            REQUIRE(preset.temp_c <= 50.0f);
            REQUIRE(preset.duration_min >= 180); // At least 3 hours
            break;
        }
    }
    REQUIRE(found_pla);
}

// ============================================================================
// Info Response Parsing Tests
// ============================================================================

TEST_CASE("ACE parse_info_response: valid response", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = {{"model", "ACE Pro"}, {"version", "1.2.3"}, {"slot_count", 4}};

    helper.test_parse_info_response(data);
    auto info = helper.get_test_system_info();

    REQUIRE(info.type_name == "ACE");
    REQUIRE(info.units[0].name == "ACE Pro");
    REQUIRE(info.version == "1.2.3");
    REQUIRE(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slots.size() == 4);
}

TEST_CASE("ACE parse_info_response: missing fields", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    // Empty response should not crash
    json data = json::object();
    helper.test_parse_info_response(data);

    auto info = helper.get_test_system_info();
    // Type name should be ACE
    REQUIRE(info.type == AmsType::ACE);
}

TEST_CASE("ACE parse_info_response: wrong types ignored", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    // String where int expected should be ignored, not crash
    json data = {
        {"model", 12345},      // Wrong type (number instead of string)
        {"version", true},     // Wrong type (bool instead of string)
        {"slot_count", "four"} // Wrong type (string instead of int)
    };

    // Should not throw or crash
    REQUIRE_NOTHROW(helper.test_parse_info_response(data));
}

TEST_CASE("ACE parse_info_response: excessive slot count rejected", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = {
        {"slot_count", 100} // Unreasonable value
    };

    helper.test_parse_info_response(data);
    auto info = helper.get_test_system_info();

    // Should reject unreasonable slot count
    REQUIRE(info.total_slots != 100);
}

// ============================================================================
// Status Response Parsing Tests
// ============================================================================

TEST_CASE("ACE parse_status_response: loaded slot", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = {{"loaded_slot", 2}, {"action", "idle"}};

    bool changed = helper.test_parse_status_response(data);
    REQUIRE(changed == true);

    auto info = helper.get_test_system_info();
    REQUIRE(info.current_slot == 2);
    REQUIRE(info.current_tool == 2); // 1:1 mapping
    REQUIRE(info.filament_loaded == true);
}

TEST_CASE("ACE parse_status_response: no filament loaded", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = {{"loaded_slot", -1}};

    helper.test_parse_status_response(data);
    auto info = helper.get_test_system_info();

    REQUIRE(info.current_slot == -1);
    REQUIRE(info.filament_loaded == false);
}

TEST_CASE("ACE parse_status_response: action states", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    // Test loading action
    json data = {{"action", "loading"}};
    helper.test_parse_status_response(data);
    REQUIRE(helper.get_test_system_info().action == AmsAction::LOADING);

    // Test unloading action
    data = {{"action", "unloading"}};
    helper.test_parse_status_response(data);
    REQUIRE(helper.get_test_system_info().action == AmsAction::UNLOADING);

    // Test error action
    data = {{"action", "error"}};
    helper.test_parse_status_response(data);
    REQUIRE(helper.get_test_system_info().action == AmsAction::ERROR);

    // Test idle action
    data = {{"action", "idle"}};
    helper.test_parse_status_response(data);
    REQUIRE(helper.get_test_system_info().action == AmsAction::IDLE);
}

TEST_CASE("ACE parse_status_response: dryer state", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = {{"dryer",
                  {{"active", true},
                   {"current_temp", 45.5},
                   {"target_temp", 55.0},
                   {"remaining_minutes", 180},
                   {"duration_minutes", 240}}}};

    helper.test_parse_status_response(data);
    auto dryer = helper.get_test_dryer_info();

    REQUIRE(dryer.active == true);
    REQUIRE(dryer.current_temp_c == Catch::Approx(45.5f));
    REQUIRE(dryer.target_temp_c == Catch::Approx(55.0f));
    REQUIRE(dryer.remaining_min == 180);
    REQUIRE(dryer.duration_min == 240);
}

TEST_CASE("ACE parse_status_response: dryer not active", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = {{"dryer", {{"active", false}, {"current_temp", 25.0}, {"target_temp", 0}}}};

    helper.test_parse_status_response(data);
    auto dryer = helper.get_test_dryer_info();

    REQUIRE(dryer.active == false);
    REQUIRE(dryer.target_temp_c == Catch::Approx(0.0f));
}

// ============================================================================
// Slots Response Parsing Tests
// ============================================================================

TEST_CASE("ACE reads a slot where it writes it when slot_count is stale", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;
    helper.test_parse_info_response(json{{"slot_count", 4}});
    json data = {
        {"slots",
         {{{"index", 0}, {"color", "#FF0000"}, {"material", "PLA"}, {"status", "available"}},
          {{"index", 1}, {"color", "#00FF00"}, {"material", "PETG"}, {"status", "available"}},
          {{"index", 2}, {"color", "#0000FF"}, {"material", "ABS"}, {"status", "available"}},
          {{"index", 3}, {"color", "#FFFFFF"}, {"material", "TPU"}, {"status", "available"}}}}};
    REQUIRE(helper.test_parse_slots_response(data));
    helper.set_stale_slot_count(2);

    SlotInfo info = helper.get_slot_info(3);
    info.material = "ASA";
    REQUIRE(helix::test::apply_edit(helper, 3, info).success());

    CHECK(helper.get_slot_info(3).material == "ASA");
}

TEST_CASE("ACE parse_slots_response: valid slots", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    // First initialize with info response to set slot count
    json info = {{"slot_count", 4}};
    helper.test_parse_info_response(info);

    // Colors must be strings - ACE API returns hex strings like "#FF0000"
    json data = {
        {"slots",
         {{{"index", 0}, {"color", "#FF0000"}, {"material", "PLA"}, {"status", "available"}},
          {{"index", 1}, {"color", "#00FF00"}, {"material", "PETG"}, {"status", "empty"}},
          {{"index", 2}, {"color", "#0000FF"}, {"material", "ABS"}, {"status", "loaded"}},
          {{"index", 3}, {"color", "#FFFFFF"}, {"material", ""}, {"status", "unknown"}}}}};

    bool changed = helper.test_parse_slots_response(data);
    REQUIRE(changed == true);

    // Verify first slot
    auto slot0 = helper.get_slot_info(0);
    REQUIRE(slot0.color_rgb == 0xFF0000);
    REQUIRE(slot0.material == "PLA");
    REQUIRE(slot0.status == SlotStatus::AVAILABLE);

    // Verify empty slot
    auto slot1 = helper.get_slot_info(1);
    REQUIRE(slot1.status == SlotStatus::EMPTY);

    // Verify "loaded" status - ACE maps both "available" and "loaded" to AVAILABLE
    // (LOADED enum is for when filament is actively in the extruder path)
    auto slot2 = helper.get_slot_info(2);
    REQUIRE(slot2.status == SlotStatus::AVAILABLE);
}

TEST_CASE("ACE parse_slots_response: missing slots array", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    json data = json::object(); // No "slots" key

    bool changed = helper.test_parse_slots_response(data);
    REQUIRE(changed == false);
}

TEST_CASE("ACE parse_slots_response: excessive slots rejected", "[ams][ace][parse]") {
    AmsBackendAceTestHelper helper;

    // Create an array with too many slots
    json slots_array = json::array();
    for (int i = 0; i < 20; ++i) {
        slots_array.push_back({{"index", i}});
    }

    json data = {{"slots", slots_array}};

    bool changed = helper.test_parse_slots_response(data);
    REQUIRE(changed == false); // Should reject excessive count
}

// ============================================================================
// Filament Segment Tests
// ============================================================================

TEST_CASE("ACE filament segment when nothing loaded", "[ams][ace][segment]") {
    AmsBackendAceTestHelper helper;

    // Initialize with slots
    json info = {{"slot_count", 4}};
    helper.test_parse_info_response(info);

    json status = {{"loaded_slot", -1}};
    helper.test_parse_status_response(status);

    REQUIRE(helper.get_filament_segment() == PathSegment::NONE);
}

TEST_CASE("ACE filament segment when loaded", "[ams][ace][segment]") {
    AmsBackendAceTestHelper helper;

    // Initialize with slots
    json info = {{"slot_count", 4}};
    helper.test_parse_info_response(info);

    // Set slot 1 as loaded
    json status = {{"loaded_slot", 1}};
    helper.test_parse_status_response(status);

    // Mark slot 1 as available
    json slots = {{"slots",
                   {{{"index", 0}, {"status", "empty"}},
                    {{"index", 1}, {"status", "loaded"}},
                    {{"index", 2}, {"status", "empty"}},
                    {{"index", 3}, {"status", "empty"}}}}};
    helper.test_parse_slots_response(slots);

    // Overall segment should show filament at nozzle
    REQUIRE(helper.get_filament_segment() == PathSegment::NOZZLE);
}

// ============================================================================
// The filament path from the driver's own sensors
// (prestonbrown/helixscreen#1678)
//
// An unloaded strand on this driver is not at the spool: it is retracted to a
// parking position just short of the hub. The manager publishes the two path
// sensors, so the path can show where the filament actually is instead of
// jumping from Spool to Nozzle.
// ============================================================================

TEST_CASE("ACE filament path follows the driver's sensors", "[ams][ace][segment][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());

    SECTION("nothing seated, neither sensor made: nothing on the path") {
        json mgr = make_kobra_manager_object(-1);
        mgr["rdm_sensor"] = false;
        mgr["toolhead_sensor"] = false;
        AceTestAccess::parse_ace(helper, mgr);

        CHECK(helper.get_filament_segment() == PathSegment::NONE);
    }

    SECTION("hub sensor only: the strand is between hub and toolhead") {
        json mgr = make_kobra_manager_object(-1);
        mgr["rdm_sensor"] = true;
        mgr["toolhead_sensor"] = false;
        mgr["target_index"] = 2;
        AceTestAccess::parse_ace(helper, mgr);

        CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);
    }

    SECTION("toolhead sensor made but nothing seated yet: it has reached the toolhead") {
        json mgr = make_kobra_manager_object(-1);
        mgr["rdm_sensor"] = true;
        mgr["toolhead_sensor"] = true;
        mgr["target_index"] = 2;
        AceTestAccess::parse_ace(helper, mgr);

        CHECK(helper.get_filament_segment() == PathSegment::TOOLHEAD);
    }

    SECTION("a seated tool outranks the sensors") {
        json mgr = make_kobra_manager_object(2);
        mgr["rdm_sensor"] = true;
        mgr["toolhead_sensor"] = true;
        AceTestAccess::parse_ace(helper, mgr);

        CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
    }

    SECTION("the sensors the driver publishes reach the unit, for the path to draw") {
        json mgr = make_kobra_manager_object(-1);
        mgr["rdm_sensor"] = true;
        mgr["toolhead_sensor"] = false;
        AceTestAccess::parse_ace(helper, mgr);

        const auto info = helper.get_test_system_info();
        REQUIRE_FALSE(info.units.empty());
        CHECK(info.units[0].has_hub_sensor);
        CHECK(info.units[0].hub_sensor_triggered);
        CHECK(info.units[0].has_toolhead_sensor);
    }
}

// A toolchange the printer starts itself (PRINT_START's T0, a T<n> mid-print,
// ACE_CHANGE_TOOL from a macro) is announced only through the manager's
// target_index. Frames below are the reporter's capture of ACE_CHANGE_TOOL
// TOOL=0 from an empty head, sent as the notify deltas Klipper produces.
namespace {
void notify_ace(AmsBackendAceTestHelper& helper, const json& ace_delta) {
    json frame = json::object();
    frame["ace"] = ace_delta;
    helper.test_handle_status_update({{"params", json::array({frame, 4242.0})}});
}
} // namespace

TEST_CASE("ACE driver-started toolchange shows its target lane before it seats",
          "[ams][ace][segment][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    json idle = make_kobra_manager_object(-1);
    idle["rdm_sensor"] = false;
    idle["toolhead_sensor"] = false;
    // Through the frame path, so the unit's own frames below reach its status.
    json bootstrap = json::object();
    bootstrap["ace_instance_0"] = make_kobra_instance_object();
    bootstrap["ace"] = idle;
    helper.test_handle_status_update({{"params", json::array({bootstrap, 4241.0})}});
    REQUIRE(helper.get_test_system_info().action == AmsAction::IDLE);
    REQUIRE(helper.get_test_system_info().pending_target_slot == -1);

    // current_index -1, target_index 0, neither sensor made
    notify_ace(helper, {{"current_index", -1}, {"target_index", 0}});
    auto info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == 0);
    CHECK(info.action == AmsAction::LOADING);
    CHECK(info.path_active_slot() == 0);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);

    // rdm_sensor made; the delta does not restate target_index
    notify_ace(helper, {{"rdm_sensor", true}});
    info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == 0);
    CHECK(info.action == AmsAction::LOADING);
    CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);

    // The unit's status restated as "ready" mid-change does not end it
    json unit_frame = json::object();
    unit_frame["ace_instance_0"] = {{"status", "ready"}};
    helper.test_handle_status_update({{"params", json::array({unit_frame, 4243.0})}});
    info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == 0);
    CHECK(info.action == AmsAction::LOADING);

    // toolhead_sensor made
    notify_ace(helper, {{"toolhead_sensor", true}});
    info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == 0);
    CHECK(info.action == AmsAction::LOADING);
    CHECK(helper.get_filament_segment() == PathSegment::TOOLHEAD);

    // seated: current_index 0, target_index -1
    notify_ace(helper, {{"current_index", 0}, {"target_index", -1}});
    info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == -1);
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.current_slot == 0);
    CHECK(info.path_active_slot() == 0);
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
}

TEST_CASE("ACE forgets a driver-started toolchange on a Klipper restart",
          "[ams][ace][klipper_restart_expiry]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    json idle = make_kobra_manager_object(-1);
    idle["rdm_sensor"] = false;
    idle["toolhead_sensor"] = false;
    AceTestAccess::parse_ace(helper, idle);

    notify_ace(helper, {{"current_index", -1}, {"target_index", 0}});
    REQUIRE(helper.get_test_system_info().action == AmsAction::LOADING);

    helper.on_klipper_restarted();
    auto info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.pending_target_slot == -1);

    // A delta that does not restate target_index must not re-raise it.
    notify_ace(helper, {{"rdm_sensor", true}});
    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
}

// A swap from a seated tool retracts the old strand past the hub before the
// new one feeds. The hub sensor is made, clears, then is made again; only the
// clear tells the two phases apart.
TEST_CASE("ACE mid-print toolchange draws the old lane retracting, then the new one loading",
          "[ams][ace][segment][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    json seated = make_kobra_manager_object(0);
    seated["rdm_sensor"] = true;
    seated["toolhead_sensor"] = true;
    AceTestAccess::parse_ace(helper, seated);
    REQUIRE(helper.get_filament_segment() == PathSegment::NOZZLE);

    // target_index 3: T0 still in the hub, so this is its unload
    notify_ace(helper, {{"target_index", 3}});
    auto info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::UNLOADING);
    CHECK(info.pending_target_slot == 3);
    CHECK(info.path_active_slot() == 0);
    CHECK(helper.get_filament_segment() == PathSegment::TOOLHEAD);

    notify_ace(helper, {{"toolhead_sensor", false}});
    CHECK(helper.get_test_system_info().action == AmsAction::UNLOADING);
    CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);

    // hub clear: T0 is parked, the path moves to lane 3
    notify_ace(helper, {{"rdm_sensor", false}});
    info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::LOADING);
    CHECK(info.path_active_slot() == 3);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);
    CHECK(helper.get_slot_filament_segment(0) == PathSegment::SPOOL);

    // T3 reaches the hub: still loading, the latch holds
    notify_ace(helper, {{"rdm_sensor", true}});
    info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::LOADING);
    CHECK(info.path_active_slot() == 3);
    CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);

    notify_ace(helper, {{"toolhead_sensor", true}});
    CHECK(helper.get_filament_segment() == PathSegment::TOOLHEAD);

    notify_ace(helper, {{"current_index", 3}, {"target_index", -1}});
    info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.path_active_slot() == 3);
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);

    SECTION("the next swap starts in its unload phase again") {
        notify_ace(helper, {{"target_index", 1}});
        CHECK(helper.get_test_system_info().action == AmsAction::UNLOADING);
        CHECK(helper.get_test_system_info().path_active_slot() == 3);
    }
}

// A feed that never reaches the hub: the driver pauses the print and names
// the tool it was feeding as current, with both path sensors clear. The frames
// are the reporter's capture, as the notify deltas Klipper sends.
TEST_CASE("ACE paused failed feed does not draw the named tool at the nozzle",
          "[ams][ace][segment][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    json seated = make_kobra_manager_object(0);
    seated["target_index"] = 3;
    AceTestAccess::parse_ace(helper, seated); // 13:26:55 cur0 tgt3 rdm1 th1
    REQUIRE(helper.get_filament_segment() == PathSegment::TOOLHEAD);

    notify_ace(helper, {{"toolhead_sensor", false}}); // 13:27:08
    CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);

    notify_ace(helper, {{"rdm_sensor", false}}); // 13:27:26
    CHECK(helper.get_filament_segment() == PathSegment::NONE);

    // 13:27:42: paused, T3 named current, nothing on the path
    notify_ace(helper, {{"current_index", 3}});
    auto info = helper.get_test_system_info();
    CHECK(info.current_tool == 3);
    CHECK(info.current_slot == 3);
    CHECK_FALSE(info.filament_loaded);
    CHECK(info.units[0].slots[3].status != SlotStatus::LOADED);
    CHECK_FALSE(helper.slot_is_actively_loaded(3));
    CHECK(helper.get_filament_segment() == PathSegment::NONE);
    CHECK(helper.get_slot_filament_segment(3) != PathSegment::NOZZLE);

    // 13:31:14: the retry reaches the hub
    notify_ace(helper, {{"rdm_sensor", true}});
    CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);
    CHECK(helper.get_slot_filament_segment(3) != PathSegment::NOZZLE);

    notify_ace(helper, {{"toolhead_sensor", true}}); // 13:31:34
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);

    notify_ace(helper, {{"target_index", -1}}); // 13:31:45
    info = helper.get_test_system_info();
    CHECK(info.filament_loaded);
    CHECK(info.current_slot == 3);
    CHECK(info.units[0].slots[3].status == SlotStatus::LOADED);
    CHECK(helper.slot_is_actively_loaded(3));
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
    CHECK(helper.get_slot_filament_segment(3) == PathSegment::NOZZLE);
}

// The driver persists target_index and leaves it set when a toolchange raises,
// so it can name the seated tool indefinitely. The toolhead sensor ends it.
TEST_CASE("ACE latched target_index on a seated tool still reads at the nozzle",
          "[ams][ace][segment][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    json latched = make_kobra_manager_object(3);
    latched["target_index"] = 3;
    AceTestAccess::parse_ace(helper, latched); // cur3 tgt3 rdm1 th1

    for (int frame = 0; frame < 3; ++frame) {
        notify_ace(helper, {{"rdm_sensor", true}, {"toolhead_sensor", true}});
        const auto info = helper.get_test_system_info();
        CHECK(info.filament_loaded);
        CHECK(info.action == AmsAction::IDLE);
        CHECK(info.units[0].slots[3].status == SlotStatus::LOADED);
        CHECK(helper.slot_is_actively_loaded(3));
        CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
        CHECK(helper.get_slot_filament_segment(3) == PathSegment::NOZZLE);
    }
}

TEST_CASE("ACE REST bridge publishes a seat with an empty path as not loaded", "[ams][ace][1678]") {
    AmsBackendAceTestHelper helper;
    helper.test_parse_slots_response({{"slots",
                                       {{{"index", 0}, {"status", "ready"}},
                                        {{"index", 1}, {"status", "ready"}},
                                        {{"index", 2}, {"status", "ready"}},
                                        {{"index", 3}, {"status", "ready"}}}}});
    json status = make_kobra_rest_status_result();
    status["ace_manager"] = make_kobra_manager_object(3);
    REQUIRE(helper.test_parse_status_response(status));
    REQUIRE(helper.get_test_system_info().filament_loaded);

    status["ace_manager"]["rdm_sensor"] = false;
    status["ace_manager"]["toolhead_sensor"] = false;
    CHECK(helper.test_parse_status_response(status));
    auto info = helper.get_test_system_info();
    CHECK(info.current_slot == 3);
    CHECK_FALSE(info.filament_loaded);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);
}

TEST_CASE("ACE target_index leaves an error and a screen-started load alone", "[ams][ace][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));

    SECTION("an error is not overwritten by LOADING") {
        helper.set_test_action(AmsAction::ERROR);
        notify_ace(helper, {{"target_index", 1}});
        CHECK(helper.get_test_system_info().action == AmsAction::ERROR);
        notify_ace(helper, {{"target_index", -1}});
        CHECK(helper.get_test_system_info().action == AmsAction::ERROR);
    }

    SECTION("the load's own LOADING waits for its ack, not for target_index to clear") {
        REQUIRE(helper.load_filament(2).success());
        REQUIRE(helper.pending_ack != nullptr);
        notify_ace(helper, {{"target_index", 2}});
        CHECK(helper.get_test_system_info().pending_target_slot == 2);
        notify_ace(helper, {{"current_index", 2}, {"target_index", -1}});
        CHECK(helper.get_test_system_info().action == AmsAction::LOADING);

        helper.pending_ack();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
    }
}

TEST_CASE("ACE unload sent from the screen stays UNLOADING through a unit's ready frame",
          "[ams][ace]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    // Through the frame path, so later unit frames reach the unit's status.
    json bootstrap = json::object();
    bootstrap["ace_instance_0"] = make_kobra_instance_object();
    bootstrap["ace"] = make_kobra_manager_object(-1);
    helper.test_handle_status_update({{"params", json::array({bootstrap, 4242.0})}});

    REQUIRE(helper.unload_filament(0).success());
    REQUIRE(helper.pending_ack != nullptr);
    REQUIRE(helper.get_test_system_info().action == AmsAction::UNLOADING);

    // The unit reads "ready" while ACE_CHANGE_TOOL TOOL=-1 still runs.
    json unit_frame = json::object();
    unit_frame["ace_instance_0"] = {{"status", "ready"}};
    helper.test_handle_status_update({{"params", json::array({unit_frame, 4243.0})}});
    CHECK(helper.get_test_system_info().action == AmsAction::UNLOADING);

    helper.pending_ack();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
}

// A toolchange that raises leaves target_index on the tool it never loaded.
TEST_CASE_METHOD(LVGLUITestFixture, "ACE a failed toolchange mid-print leaves Load and Unload open",
                 "[ams][ace]") {
    const bool states_progress = GENERATE(true, false);
    CAPTURE(states_progress);
    MockPrinter printer;
    AmsBackendAceTestHelper helper(&printer.api, nullptr);
    helper.set_running(true);
    const auto print_is = [&](const char* state) {
        printer.state.update_from_status({{"print_stats", {{"state", state}}}});
    };
    print_is("printing");
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(0));

    json started{{"target_index", 2}};
    json failed{{"rdm_sensor", true}};
    if (states_progress) {
        started["toolchange_in_progress"] = true;
        failed["toolchange_in_progress"] = false;
    }
    notify_ace(helper, started);
    REQUIRE(ams_action_is_busy(helper.get_test_system_info().action));

    print_is("paused");
    notify_ace(helper, failed);
    const auto info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.pending_target_slot == -1);
    CHECK(helper.unload_filament(0).success());
}

TEST_CASE("ACE REST bridge reads target_index from ace_manager", "[ams][ace][1678]") {
    AmsBackendAceTestHelper helper;
    helper.test_parse_slots_response({{"slots",
                                       {{{"index", 0}, {"status", "ready"}},
                                        {{"index", 1}, {"status", "ready"}},
                                        {{"index", 2}, {"status", "ready"}},
                                        {{"index", 3}, {"status", "ready"}}}}});

    json status = make_kobra_rest_status_result();
    status["ace_manager"] = make_kobra_manager_object(-1);
    status["ace_manager"]["target_index"] = 1;
    CHECK(helper.test_parse_status_response(status));
    auto info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == 1);
    CHECK(info.action == AmsAction::LOADING);

    status["ace_manager"] = make_kobra_manager_object(1);
    CHECK(helper.test_parse_status_response(status));
    info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == -1);
    CHECK(info.action == AmsAction::IDLE);
}

TEST_CASE("AmsSystemInfo::path_active_slot", "[ams][path_active_slot]") {
    AmsSystemInfo info;
    info.current_slot = 1;
    CHECK(info.path_active_slot() == 1);

    info.pending_target_slot = 3;
    info.action = AmsAction::LOADING;
    CHECK(info.path_active_slot() == 3);

    // An unload is still retracting the seated strand
    info.action = AmsAction::UNLOADING;
    CHECK(info.path_active_slot() == 1);
}

TEST_CASE("ACE error segment inference", "[ams][ace][segment]") {
    AmsBackendAceTestHelper helper;

    // Set error state
    json status = {{"action", "error"}};
    helper.test_parse_status_response(status);

    // Should infer error at hub
    REQUIRE(helper.infer_error_segment() == PathSegment::HUB);
}

// ============================================================================
// Invalid Slot Handling Tests
// ============================================================================

TEST_CASE("ACE returns invalid markers for out-of-bounds slot", "[ams][ace][slot]") {
    AmsBackendAceTestHelper helper;

    // Before any initialization, getting any slot should return invalid markers
    auto slot = helper.get_slot_info(0);
    REQUIRE(slot.slot_index == -1);
    REQUIRE(slot.global_index == -1);

    // Invalid negative index should also return invalid markers
    slot = helper.get_slot_info(-1);
    REQUIRE(slot.slot_index == -1);
    REQUIRE(slot.global_index == -1);

    // Initialize with slots
    json info = {{"slot_count", 4}};
    helper.test_parse_info_response(info);

    // Valid slot should work
    auto valid_slot = helper.get_slot_info(0);
    REQUIRE(valid_slot.slot_index == 0);
    REQUIRE(valid_slot.global_index == 0);

    // Out-of-bounds should return invalid markers
    auto out_of_bounds = helper.get_slot_info(10);
    REQUIRE(out_of_bounds.slot_index == -1);
    REQUIRE(out_of_bounds.global_index == -1);

    // Negative index should return invalid markers
    auto negative = helper.get_slot_info(-5);
    REQUIRE(negative.slot_index == -1);
    REQUIRE(negative.global_index == -1);
}

// ============================================================================
// Not Running State Tests
// ============================================================================

TEST_CASE("ACE not running initially", "[ams][ace][state]") {
    AmsBackendAceTestHelper helper;
    REQUIRE(helper.is_running() == false);
}

TEST_CASE("ACE operations require API", "[ams][ace][preconditions]") {
    AmsBackendAceTestHelper helper;

    // Without API, operations should fail
    auto err = helper.load_filament(0);
    REQUIRE(!err.success());

    err = helper.unload_active_filament();
    REQUIRE(!err.success());

    err = helper.start_drying(45.0f, 240);
    REQUIRE(!err.success());
}

// A dispatch that never goes out still has to unwind the optimistic action the
// op set before it, or is_busy() refuses every later op (prestonbrown/helixscreen#1720).
TEST_CASE("ACE unload refused at the send unwinds UNLOADING", "[ams][ace][1720]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helper.dispatch_via_base = true;

    // The active-head sentinel: this helper has no slots, and a slot index
    // would be refused before the dispatch this case is about.
    auto err = helper.unload_active_filament();
    REQUIRE_FALSE(err.success());

    // The refusal came from the dispatch itself, not the capture seam.
    REQUIRE(helper.captured_gcodes.empty());

    helix::ui::UpdateQueue::instance().drain();

    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
}

// A timeout is no end: the driver may still be feeding. The unload stands until
// Klipper answers what was queued behind it, however often that times out in turn.
TEST_CASE("ACE unload outlasting its answer stays UNLOADING", "[ams][ace]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    REQUIRE(helper.unload_active_filament().success());
    for (int i = 0; i < 2; ++i) {
        auto timed_out = helper.pending_error;
        timed_out(MoonrakerError::timeout("printer.gcode.script", 300000));
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(helper.captured_gcodes.back() == "M400");
        CHECK(helper.get_test_system_info().action == AmsAction::UNLOADING);
    }
    auto ended = helper.pending_ack;
    ended();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
}

// With no on_error to hand the refusal to, the no-API leg touches no backend
// state: callers may send while holding the backend's mutex.
TEST_CASE("ACE send refused with no on_error leaves the action alone", "[ams][ace][1720]") {
    AmsBackendAceTestHelper helper;
    helper.dispatch_via_base = true;
    helper.set_test_action(AmsAction::LOADING);

    auto err = helper.execute_gcode("ACE_TEST", nullptr, nullptr, false);

    CHECK_FALSE(err.success());
    CHECK(helper.get_test_system_info().action == AmsAction::LOADING);
}

// ============================================================================
// The G-code ack is not proof of a load (prestonbrown/helixscreen#1676)
//
// The ACEPRO driver answers a toolchange it will not perform with a plain
// respond_info and no error, so the ack arrives for a load that never moved.
// The manager's current_index is the seat signal, and an ignored load leaves it
// unchanged at -1 — Klipper notifies on field changes, so no frame follows and
// nothing arrives to contradict a stamp taken from the ack.
// ============================================================================

namespace {
/// ACE against a real MoonrakerAPI over the mock client: the ack reaches the
/// op through the base class's own single defer.
class AceLiveAckHelper : public AmsBackendAceTestHelper {
  public:
    MockPrinter printer;

    AceLiveAckHelper() {
        api_ = &printer.api;
        dispatch_via_base = true;
        set_running(true);
        AceTestAccess::parse_ace(*this, make_kobra_instance_object());
    }
    ~AceLiveAckHelper() override {
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    }
};
} // namespace

TEST_CASE("ACE load and unload resolve in the queue pass after the ack",
          "[ams][ace][threading][1761][1847]") {
    using helix::ui::UpdateQueueTestAccess;
    AceLiveAckHelper helper;
    auto idle = [&] { return helper.get_test_system_info().action == AmsAction::IDLE; };

    SECTION("load") {
        REQUIRE(helper.load_filament(2).success());
        REQUIRE(helper.get_test_system_info().action == AmsAction::LOADING);
        CHECK(UpdateQueueTestAccess::passes_until(idle) == 1);
        CHECK(helper.get_test_system_info().current_slot == 2);
    }
    SECTION("unload") {
        REQUIRE(helper.unload_filament(0).success());
        REQUIRE(helper.get_test_system_info().action == AmsAction::UNLOADING);
        CHECK(UpdateQueueTestAccess::passes_until(idle) == 1);
    }
}

TEST_CASE("ACE load does not seat a slot the driver never moved to", "[ams][ace][1676]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);

    // ACEPRO rig with nothing loaded: four ready slots, manager seat -1.
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));
    REQUIRE_FALSE(helper.get_test_system_info().filament_loaded);

    REQUIRE(helper.load_filament(2).success());

    // The absence checked below is only meaningful if the load actually
    // dispatched and an ack is really waiting.
    REQUIRE(helper.captured_gcodes.size() == 1);
    REQUIRE(helper.captured_gcodes[0] == "ACE_CHANGE_TOOL TOOL=2");
    REQUIRE(helper.pending_ack != nullptr);

    helper.pending_ack();
    helix::ui::UpdateQueue::instance().drain();

    const auto info = helper.get_test_system_info();
    CHECK_FALSE(info.filament_loaded);
    CHECK(info.current_slot == -1);
    CHECK(helper.get_slot_info(2).status != SlotStatus::LOADED);
}

// ============================================================================
// Task 13: FilamentSlotOverrideStore integration.
//
// ACE's legacy per-backend override plumbing (slot_overrides_ map,
// save/load_slot_overrides*, apply_slot_overrides_json, slot_overrides_to_json)
// has been replaced by the shared FilamentSlotOverrideStore. The tests below
// lock the behavior commitments the migration preserves:
//   1. An override loaded at init is applied over firmware data on parse.
//   2. Migration from helix-screen:ace_slot_overrides to lane_data happens
//      automatically on the first load_blocking() call (Task 8 logic).
//   3. apply_user_edit() writes through to the store.
//   4. Slot status transition empty/unknown -> present clears the override
//      (ACE's analogue to RFID UID change on Snapmaker).
//   5. Slot status transition loaded -> empty does NOT clear the override.
// ============================================================================

TEST_CASE("ACE apply_user_edit writes to store", "[ams][ace][filament_slot_override]") {
    AceTmpCacheDir tmp("task13_persist_true");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    // Prime the backend with 4 slots so apply_user_edit's index check passes.
    AceTestAccess::parse_ace(backend, json{{"model", "ACE Pro"},
                                           {"slots", json::array({
                                                         json{{"status", "empty"}},
                                                         json{{"status", "empty"}},
                                                         json{{"status", "empty"}},
                                                         json{{"status", "empty"}},
                                                     })}});

    SlotInfo edit;
    edit.brand = "Polymaker";
    edit.spool_name = "PolyLite PLA Orange";
    edit.spoolman_id = 42;
    edit.spoolman_filament_id = 55;
    edit.remaining_weight_g = 850.0f;
    edit.material = "PLA";
    edit.color_rgb = 0xFF5500;

    auto err = helix::test::apply_edit(backend, 0, edit);
    REQUIRE(err.success());
    REQUIRE(backend.get_slot_info(0).spoolman_filament_id == 55);

    // In-memory map carries the override.
    auto staged = AceTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "Polymaker");
    CHECK(staged->spoolman_id == 42);
    CHECK(staged->color_rgb == 0xFF5500u);

    // Moonraker DB received the AFC-shaped record via save_async (dispatched
    // synchronously in-call by MoonrakerAPIMock).
    auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    CHECK(stored["vendor_name"] == "Polymaker");
    CHECK(stored["spool_id"] == 42);
    CHECK(stored["spoolman_filament_id"] == 55);
    CHECK(stored["material"] == "PLA");
    CHECK(stored["color"] == "#FF5500");

    // Legacy namespace NOT touched — ACE no longer writes there.
    CHECK(mock_printer.client.mock_db_get("helix-screen", "ace_slot_overrides").is_null());
}

TEST_CASE("ACE inserting a different tagged spool clears the override",
          "[ams][ace][filament_slot_override][1710]") {
    AceTmpCacheDir tmp("task13_empty_to_present_clears");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    // Seed override AND lane_data entry so we can verify clear_async really
    // deletes it from the mock Moonraker DB.
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Orange";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    AceTestAccess::seed_override(backend, 0, ovr);

    // First parse: slot AVAILABLE with a TAGGED spool in it (rfid=true). First
    // observation is a baseline and never fires; it records the occupant's tag
    // reading as the comparison side for the next insert.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA", true));
    REQUIRE(AceTestAccess::get_override(backend, 0).has_value());
    REQUIRE(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Second parse: EMPTY, the user pulled the spool. Not a swap signal.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));
    REQUIRE(AceTestAccess::get_override(backend, 0).has_value());

    // Third parse: AVAILABLE with a DIFFERENT tagged spool. EMPTY -> present is
    // the insert edge, both sides were read off tags, material and colour
    // differ: the insert rule says DifferentSpool, override MUST be cleared
    // (in-memory and in MR DB).
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG", true));

    CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Firmware data for the new spool is visible; override-exclusive fields
    // were reset.
    auto info = backend.get_slot_info(0);
    CHECK(info.brand.empty());
    CHECK(info.spool_name.empty());
    CHECK(info.spoolman_id == 0);
    CHECK(info.color_rgb == 0x0055FFu); // new firmware color flows through
    CHECK(info.material == "PETG");     // new firmware material
}

TEST_CASE("ACE reloading the same tagged spool keeps the override",
          "[ams][ace][filament_slot_override][1710]") {
    // User unloaded the current spool and put the same one back. The tag read
    // the same material and colour on both sides of the empty interval, so the
    // insert rule says SameSpool and the override stands. Only a spool whose
    // tag reads differently is a swap.
    AceTmpCacheDir tmp("task13_loaded_to_empty_preserves");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    AceTestAccess::seed_override(backend, 0, ovr);

    // First parse: slot LOADED with a tagged spool. Baseline, never fires.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("loaded", 0xFF5500, "PLA", true));
    REQUIRE(AceTestAccess::get_override(backend, 0).has_value());

    // Second parse: LOADED -> EMPTY (user unloaded). Not an insert; no verdict.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));
    CHECK(AceTestAccess::get_override(backend, 0).has_value());

    // Third parse: EMPTY -> LOADED with the SAME tag reading. SameSpool: the
    // override the user set on that spool survives the unload/reload.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("loaded", 0xFF5500, "PLA", true));
    CHECK(AceTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ACE insert of an untagged spool offers the same-spool notice, not a clear",
                 "[ams][ace][filament_slot_override][1710]") {
    // The hub states colour and type from its own memory when the bay has no
    // tag read (rfid=false): the insert rule has nothing to compare, so the
    // record stays and the user is asked. Tapping Clear is what clears it.
    AceTmpCacheDir tmp("task1710_untagged_insert_notice");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    ovr.spoolman_id = 42;
    AceTestAccess::seed_override(backend, 0, ovr);

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    // Tagged occupant leaves, an UNTAGGED spool arrives: the hub's PETG
    // statement is memory, not a read. The insert frame carries no read, so
    // the verdict holds for the read that never comes.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA", true));
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG"));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty()); // holding the verdict, not asking yet

    // Frames keep coming with no read (the REST poll restates the bay every
    // pass) until the held insert expires to the no-evidence notice.
    for (int i = 0; i < 8; ++i) {
        AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG"));
    }
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(toasts.size() == 1);
    CHECK(toasts[0].first == ToastSeverity::INFO);
    CHECK(AceTestAccess::get_override(backend, 0).has_value());
    CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // The expired insert is gone: later no-read frames never ask again.
    for (int i = 0; i < 4; ++i) {
        AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG"));
    }
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.size() == 1);

    // Tapping Clear is the user answering the question.
    REQUIRE(helix::ui::fire_last_toast_action());
    CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ACE a tag read landing after the insert frame is judged when it lands",
                 "[ams][ace][filament_slot_override][1710]") {
    // The frame that reports the spool can precede the one carrying its tag
    // read. The insert holds its verdict until the read lands, the occupant
    // that left stays the comparison side while it waits (a no-read frame
    // states hub memory, not the reader), and the late read is judged: a
    // different tag reading clears, and a judged swap never asks.
    AceTmpCacheDir tmp("task1710_late_tag_swap");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    ovr.spoolman_id = 42;
    AceTestAccess::seed_override(backend, 0, ovr);

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    // Tagged PLA occupant read, then the bay empties.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA", true));
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));

    // The PETG spool arrives before its tag read lands.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG"));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());
    CHECK(AceTestAccess::get_override(backend, 0).has_value());

    // The read lands and names a different spool than the one that left.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG", true));

    CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());

    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE("ACE an rfid state of 2 (identified) reads as a tag read",
          "[ams][ace][filament_slot_override][1710]") {
    // ACEResearch PROTOCOL.md spells the bay's tag-reader state as an
    // integer: 0 information not found, 1 failed to identify, 2 identified,
    // 3 identifying. ValgACE's bridge and the multiACE lineage send this
    // form. Two is a read, so the material and colour it accompanies are tag
    // evidence and a swap is a judged DifferentSpool, not a verdict held
    // forever.
    AceTmpCacheDir tmp("task1710_numeric_rfid");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Orange";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    AceTestAccess::seed_override(backend, 0, ovr);

    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA", true));
    REQUIRE(AceTestAccess::get_override(backend, 0).has_value());
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));

    // Numeric rfid 2 (identified) on the insert frame: judged immediately.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG", 2));

    CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
}

namespace {
/// The shared body of the rfid-state cases: an insert whose first frame
/// says 3 (identifying) holds its verdict, and the follow-up frame decides
/// it. @p closing_clears pairs with @p closing_state: 2 identified with a
/// different tag clears the override; 1 (the reader finished without a
/// tag) asks, whatever values the frame carries. @p edge_state is the
/// insert frame's own state, 3 identifying or 0 not yet started.
void assert_rfid_state_sequence(std::int64_t closing_state, bool closing_clears,
                                std::int64_t edge_state = 3) {
    AceTmpCacheDir tmp("task1710_rfid_states");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    AceTestAccess::seed_override(backend, 0, ovr);

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::reset_insert_offers_for_test();
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    // Baseline: the bay holds the spool the override describes, and the
    // reader identified it, so the remembered evidence is a real reading.
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA", 2));
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(toasts.empty());

    // Insert frame: rfid 3, identifying, while the hub still reports the
    // OLD spool's material and colour. Judging on that stale memory would
    // read SameSpool; the read has not landed, so the verdict must hold.
    AceTestAccess::parse_ace(backend,
                             make_ace_slot_payload("available", 0xFF5500, "PLA", edge_state));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());
    CHECK(AceTestAccess::get_override(backend, 0).has_value());

    // The deciding frame. A 2 carries the new spool's own reading; a 1
    // carries only hub memory, and the values on it are deliberately the
    // stale ones, so the state - not the values - decides.
    if (closing_clears) {
        AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG", 2));
    } else {
        AceTestAccess::parse_ace(
            backend, make_ace_slot_payload("available", 0xFF5500, "PLA", closing_state));
    }
    helix::ui::UpdateQueue::instance().drain();

    if (closing_clears) {
        CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
        CHECK(toasts.empty());
    } else {
        REQUIRE(toasts.size() == 1);
        CHECK(toasts[0].first == ToastSeverity::INFO);
        CHECK(AceTestAccess::get_override(backend, 0).has_value());
    }

    helix::ui::set_test_toast_hook(nullptr);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ACE rfid 3 holds the insert, then 2 with a different tag clears",
                 "[ams][ace][filament_slot_override][1710]") {
    assert_rfid_state_sequence(2, /*closing_clears=*/true);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ACE rfid 3 holds the insert, then 1 asks instead",
                 "[ams][ace][filament_slot_override][1710]") {
    assert_rfid_state_sequence(1, /*closing_clears=*/false);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ACE rfid 0 on the insert frame holds the verdict too",
                 "[ams][ace][filament_slot_override][1710]") {
    // 0 is the reader not yet started. Read as a finished no-tag read it
    // would judge a tagged spool's reinsert DifferentSpool on the spot.
    assert_rfid_state_sequence(2, /*closing_clears=*/true, /*edge_state=*/0);
    assert_rfid_state_sequence(1, /*closing_clears=*/false, /*edge_state=*/0);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ACE an insert with no prior reading offers the notice, never clears",
                 "[ams][ace][filament_slot_override][1710]") {
    // The bay was empty since boot, so no reading of the spool that was in it
    // before the override was set can exist: the rule reads NoEvidence on
    // principle and asks instead of clearing.
    AceTmpCacheDir tmp("task1710_no_prior_reading");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    AceTestAccess::seed_override(backend, 0, ovr);

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0x0055FF, "PETG", true));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(toasts.size() == 1);
    CHECK(AceTestAccess::get_override(backend, 0).has_value());

    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE("ACE partial override only replaces specified fields",
          "[ams][ace][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(nullptr, nullptr);
    AmsBackendAce& backend = *backend_reg;

    // Override with only `brand` set — every other field must fall through
    // to firmware data (or SlotInfo default). Seed override AFTER an initial
    // baseline parse (first observation is the baseline and would otherwise
    // trigger the EMPTY-not-yet-seen path cleanly, but a saved override
    // should already be in place before the parse that establishes the
    // baseline. In production the load_blocking() call precedes any parse
    // entirely; here the seed-then-parse ordering matches that contract).
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    AceTestAccess::seed_override(backend, 0, ovr);

    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA"));

    auto info = backend.get_slot_info(0);
    CHECK(info.brand == "Polymaker");        // override wins
    CHECK(info.color_rgb == 0xFF5500u);      // firmware untouched
    CHECK(info.material == "PLA");           // firmware untouched
    CHECK(info.spool_name.empty());          // default
    CHECK(info.spoolman_id == 0);            // default
    CHECK(info.remaining_weight_g == -1.0f); // default
}

// ============================================================================
// Task 16: explicit clear_slot_override
// ============================================================================

TEST_CASE("ACE clear_slot_override erases in-memory override and MR DB entry",
          "[ams][ace][filament_slot_override]") {
    AceTmpCacheDir tmp("task16_clear_slot_override");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    // Seed both halves of the override so the clear has something to remove
    // at each layer (in-memory + Moonraker lane_data).
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Orange";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    ovr.total_weight_g = 1000.0f;
    ovr.remaining_weight_g = 800.0f;
    AceTestAccess::seed_override(backend, 0, ovr);

    // Prime a parse so system_info_ has slots populated (otherwise
    // clear_slot_override can't find the live SlotInfo to reset).
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("loaded", 0xFF5500, "PLA"));

    {
        auto info = backend.get_slot_info(0);
        CHECK(info.brand == "Polymaker");
        CHECK(info.spoolman_id == 42);
    }
    REQUIRE(AceTestAccess::get_override(backend, 0).has_value());
    REQUIRE(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // User presses "Clear slot metadata". Override must disappear everywhere.
    backend.clear_slot_override(0);

    CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    auto info = backend.get_slot_info(0);
    CHECK(info.brand.empty());
    CHECK(info.spool_name.empty());
    CHECK(info.spoolman_id == 0);
    CHECK(info.spoolman_vendor_id == 0);
    CHECK(info.remaining_weight_g < 0.0f);
    CHECK(info.total_weight_g < 0.0f);
    CHECK(info.color_name.empty());
    // Firmware-sourced color/material flow through — clear only wipes
    // override-exclusive fields for ACE.
    CHECK(info.color_rgb == 0xFF5500u);
    CHECK(info.material == "PLA");
}

TEST_CASE("ACE hands the temperatures back to the hub with the override",
          "[ams][ace][tag_reading]") {
    AceTmpCacheDir tmp("ace_user_temps_forgotten");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    const auto rest = [](int temp_min, int temp_max) {
        return json{{"slots", json::array({json{{"status", "ready"},
                                                {"color", "#FF5500"},
                                                {"material", "PLA"},
                                                {"temp_min", temp_min},
                                                {"temp_max", temp_max}}})}};
    };
    AceTestAccess::parse_ace(backend, make_ace_slot_payload("available", 0xFF5500, "PLA", true));
    AceTestAccess::parse_slots(backend, rest(200, 220));

    auto edit = backend.get_slot_info(0);
    edit.nozzle_temp_min = 240;
    edit.nozzle_temp_max = 260;
    helix::test::edit_slot_as_user(backend, 0, edit);
    AceTestAccess::parse_slots(backend, rest(200, 220));
    REQUIRE(backend.get_slot_info(0).nozzle_temp_max == 260);

    SECTION("a Clear Spool") {
        backend.clear_slot_override(0);
    }
    SECTION("a different spool going in") {
        AceTestAccess::parse_ace(backend, make_ace_slot_payload("empty", 0x000000, ""));
        AceTestAccess::parse_ace(backend,
                                 make_ace_slot_payload("available", 0x0055FF, "PETG", true));
        REQUIRE_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    }
    SECTION("a restart") {
        AceTestAccess::start_load(backend);
    }
    AceTestAccess::parse_slots(backend, rest(205, 225));
    CHECK(backend.get_slot_info(0).nozzle_temp_min == 205);
    CHECK(backend.get_slot_info(0).nozzle_temp_max == 225);
}

TEST_CASE("ACE clear_slot_override is a no-op when no override is present",
          "[ams][ace][filament_slot_override]") {
    AceTmpCacheDir tmp("task16_clear_slot_override_noop");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "ace");
    AceTestAccess::inject_override_store(backend, std::move(store));

    AceTestAccess::parse_ace(backend, make_ace_slot_payload("loaded", 0xAA55FF, "PETG"));

    // No override staged. Should not crash, should not touch firmware state.
    backend.clear_slot_override(0);

    CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
    auto info = backend.get_slot_info(0);
    CHECK(info.color_rgb == 0xAA55FFu);
    CHECK(info.material == "PETG");
}

TEST_CASE("ACE clear_slot_override drops the whole Spoolman link",
          "[ams][ace][filament_slot_override][1625]") {
    AceTmpCacheDir tmp("clear_spoolman_link");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;

    AceTestAccess::parse_ace(backend, make_ace_slot_payload("loaded", 0xFF5500, "PLA"));
    REQUIRE(AceTestAccess::seed_live_spoolman_link(backend, 0, 42, 77, 3));
    REQUIRE(backend.get_slot_info(0).spoolman_filament_id == 77);

    backend.clear_slot_override(0);

    // All three handles die together: a slot cleared of its override must not
    // keep naming a Spoolman record, and a surviving filament handle would.
    auto info = backend.get_slot_info(0);
    CHECK(info.spoolman_id == 0);
    CHECK(info.spoolman_vendor_id == 0);
    CHECK(info.spoolman_filament_id == 0);
    CHECK(info.spool_name.empty());
}

// ============================================================================
// Native Anycubic GoKlipper (filament_hub) schema parsing.
//
// Rinkhals firmware ships native Anycubic GoKlipper, which registers the
// status object as `filament_hub` (singular) and exposes a FLAT, single-hub
// get_status() schema with live dryer state and a "current_filament"
// "<unitId>-<localIndex>" string. These tests lock the parse behavior for that
// schema.
// ============================================================================

TEST_CASE("ACE parses native filament_hub schema (slots, dryer, current_filament)",
          "[ams][ace][native][parse]") {
    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(nullptr, nullptr);
    AmsBackendAce& backend = *backend_reg;

    AceTestAccess::parse_ace(backend, make_native_filament_hub_payload());

    auto info = backend.get_system_info();
    REQUIRE(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slots.size() == 4);

    // Slot 0/2/3 are empty; slot 1 is "ready" PLA with color #FF5500.
    CHECK(backend.get_slot_info(0).status == SlotStatus::EMPTY);
    CHECK(backend.get_slot_info(2).status == SlotStatus::EMPTY);
    CHECK(backend.get_slot_info(3).status == SlotStatus::EMPTY);

    auto slot1 = backend.get_slot_info(1);
    // Native "ready" maps to AVAILABLE via the vocabulary map, then the seat
    // derived from current_filament "0-1" promotes this one slot to LOADED
    // (#1199). A "ready" slot the seat does NOT name stays AVAILABLE — see
    // test_ams_ace_per_slot_loaded.cpp.
    CHECK(slot1.status == SlotStatus::LOADED);
    CHECK(slot1.material == "PLA");
    CHECK(slot1.color_rgb == 0xFF5500u); // [255,85,0] -> 0xFF5500

    // Dryer reflects the native "drying" state.
    auto dryer = backend.get_dryer_info();
    CHECK(dryer.active == true);
    CHECK(dryer.target_temp_c == Catch::Approx(55.0f));
    CHECK(dryer.duration_min == 240);
    CHECK(dryer.remaining_min == 180); // remain_time is seconds

    // current_filament "0-1" => local slot 1 loaded.
    CHECK(info.current_slot == 1);
    CHECK(info.current_tool == 1);
    CHECK(info.filament_loaded == true);
}

TEST_CASE("ACE status-update path prefers filament_hub over ace key", "[ams][ace][native][parse]") {
    AmsBackendAceTestHelper helper;

    // Notification envelope: {"params": [ {status...}, timestamp ]}. The status
    // object carries BOTH keys; filament_hub must win.
    json filament_hub = make_native_filament_hub_payload();
    json ace_obj = make_ace_slot_payload("empty", 0x000000, ""); // would yield 1 slot

    json status = json::object();
    status["filament_hub"] = filament_hub;
    status["ace"] = ace_obj;

    json notification = {{"params", json::array({status, 12345.0})}};

    helper.test_handle_status_update(notification);

    auto info = helper.get_system_info();
    // 4 slots from filament_hub, not 1 from the ace fallback.
    CHECK(info.total_slots == 4);
    CHECK(info.current_slot == 1);
    CHECK(helper.get_slot_info(1).material == "PLA");
}

TEST_CASE("ACE status-update path falls back to ace key when filament_hub absent",
          "[ams][ace][native][parse]") {
    AmsBackendAceTestHelper helper;

    json ace_obj = json{
        {"model", "ACE Pro"},
        {"status", "ready"},
        {"slots",
         json::array({
             json{{"status", "available"}, {"type", "PETG"}, {"color", json::array({0, 85, 255})}},
             json{{"status", "empty"}},
         })},
    };

    json status = json::object();
    status["ace"] = ace_obj;

    json notification = {{"params", json::array({status, 999.0})}};

    helper.test_handle_status_update(notification);

    auto info = helper.get_system_info();
    CHECK(info.total_slots == 2);
    CHECK(helper.get_slot_info(0).material == "PETG");
    CHECK(helper.get_slot_info(0).color_rgb == 0x0055FFu);
}

TEST_CASE("ACE native current_filament empty leaves loaded state unmanaged",
          "[ams][ace][native][parse]") {
    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(nullptr, nullptr);
    AmsBackendAce& backend = *backend_reg;

    // First load slot 2 via a payload that says current_filament "0-2".
    json p = make_native_filament_hub_payload();
    p["current_filament"] = "0-2";
    AceTestAccess::parse_ace(backend, p);
    CHECK(backend.get_system_info().current_slot == 2);

    // Now an empty current_filament must NOT force current_slot to -1 — the
    // backend's load/unload bookkeeping owns that transition.
    p["current_filament"] = "";
    AceTestAccess::parse_ace(backend, p);
    CHECK(backend.get_system_info().current_slot == 2);
}

TEST_CASE("ACE maps native runout slot status to EMPTY", "[ams][ace][native][parse]") {
    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(nullptr, nullptr);
    AmsBackendAce& backend = *backend_reg;

    json p = make_native_filament_hub_payload();
    p["slots"][1]["status"] = "runout";

    SECTION("an unseated slot reads EMPTY straight from the vocabulary map") {
        // Clear the seat so nothing layers on top of the parsed status.
        p["current_filament"] = "";
        AceTestAccess::parse_ace(backend, p);

        // runout = ran dry mid-print; mapped to EMPTY (no dedicated RUNOUT status).
        CHECK(backend.get_slot_info(1).status == SlotStatus::EMPTY);
    }

    SECTION("the seated slot stays LOADED through a runout (#1199)") {
        // current_filament still names slot 1: the spool ran dry but filament
        // is still threaded to the toolhead, and the user has to be able to
        // unload it. Refusing to stamp here would blank the active-lane
        // highlight and disable Unload in exactly the case that needs it.
        AceTestAccess::parse_ace(backend, p);

        CHECK(backend.get_slot_info(1).status == SlotStatus::LOADED);
        CHECK(backend.can_unload_from_toolhead(1));

        // ...and the EMPTY the parse wrote comes back once nothing is seated.
        p["current_filament"] = "";
        p["loaded_slot"] = -1;
        AceTestAccess::parse_ace(backend, p);
        CHECK(backend.get_slot_info(1).status == SlotStatus::EMPTY);
    }
}

// ============================================================================
// #1069: ACEPRO driver REST path.
//
// The ACEPRO driver ships a custom ace_status.py Moonraker component that
// exposes ACE state through /server/ace/status + /server/ace/slots (but NOT /info). The
// underlying `ace` Klipper object is a MANAGER (ace_instances/current_index,
// no slots), so the WebSocket subscription path parses zero slots and the REST
// bridge must take over. These tests lock the four fixes for that path.
// ============================================================================

// --- Fix 1: manager-only object must fall through to REST fallback ----------

TEST_CASE("ACE manager-only ace object (no slots) selects REST fallback",
          "[ams][ace][rest_fallback][kobra]") {
    // ACEPRO driver: `ace` is a manager with ace_instances/current_index and NO
    // slots array. select_ace_object must return nullptr so on_started
    // commits to REST polling instead of parsing zero slots off the manager.
    json status = json::object();
    status["ace"] = json{{"ace_instances", 1}, {"current_index", 0}};

    std::string key;
    const json* picked = AceTestAccess::select_ace_object(status, &key);

    CHECK(picked == nullptr);
    CHECK(key.empty());
}

TEST_CASE("ACE object WITH slots array still selects subscription path",
          "[ams][ace][rest_fallback][kobra]") {
    // Regression: a genuine slot-bearing `ace` (ValgACE) or `filament_hub`
    // (native) object must still be chosen for the WebSocket subscription path.
    SECTION("community ace key") {
        json status = json::object();
        status["ace"] = json{
            {"model", "ACE Pro"},
            {"slots", json::array({json{{"status", "available"}, {"type", "PLA"}}})},
        };
        std::string key;
        const json* picked = AceTestAccess::select_ace_object(status, &key);
        REQUIRE(picked != nullptr);
        CHECK(key == "ace");
    }

    SECTION("native filament_hub key preferred") {
        json status = json::object();
        status["filament_hub"] = make_native_filament_hub_payload();
        // A manager-only ace present alongside must NOT be picked over the
        // slot-bearing filament_hub.
        status["ace"] = json{{"ace_instances", 1}, {"current_index", 0}};
        std::string key;
        const json* picked = AceTestAccess::select_ace_object(status, &key);
        REQUIRE(picked != nullptr);
        CHECK(key == "filament_hub");
    }

    SECTION("empty slots array is not slot-bearing") {
        // An object with an empty slots array carries no slot data — treat it
        // like the manager-only case and fall through to REST.
        json status = json::object();
        status["ace"] = json{{"model", "ACE Pro"}, {"slots", json::array()}};
        std::string key;
        const json* picked = AceTestAccess::select_ace_object(status, &key);
        CHECK(picked == nullptr);
    }
}

// --- #1107: the ACEPRO driver registers `ace_instance_N` ---------------------
//
// The ACEPRO driver exposes each ACE unit as its own `ace_instance_N` Klipper
// object (has get_status()), NOT a top-level `ace`/`filament_hub`. When a build
// of that driver carries a `slots` array on ace_instance_N, the object path must
// engage; if not, it falls through to the REST bridge like the manager case.

TEST_CASE("ACE ace_instance_0 WITH slots selects subscription path",
          "[ams][ace][rest_fallback][kobra]") {
    json status = json::object();
    status["ace_instance_0"] = json{
        {"model", "ACE Pro"},
        {"slots", json::array({json{{"status", "available"}, {"type", "PLA"}}})},
    };
    std::string key;
    const json* picked = AceTestAccess::select_ace_object(status, &key);
    REQUIRE(picked != nullptr);
    CHECK(key == "ace_instance_0");
}

TEST_CASE("ACE ace_instance_0 manager-shaped (no slots) selects REST fallback",
          "[ams][ace][rest_fallback][kobra]") {
    // The verified ACEPRO driver exposes ace_instance_0 without a slots array
    // (has_get_status=True but manager-shaped). Must fall through to REST.
    json status = json::object();
    status["ace_instance_0"] = json{{"current_index", 0}, {"ace_count", 1}};
    std::string key;
    const json* picked = AceTestAccess::select_ace_object(status, &key);
    CHECK(picked == nullptr);
    CHECK(key.empty());
}

TEST_CASE("ACE select prefers filament_hub/ace over ace_instance_N",
          "[ams][ace][rest_fallback][kobra]") {
    SECTION("filament_hub beats a slot-bearing ace_instance_0") {
        json status = json::object();
        status["filament_hub"] = make_native_filament_hub_payload();
        status["ace_instance_0"] =
            json{{"slots", json::array({json{{"status", "available"}, {"type", "PLA"}}})}};
        std::string key;
        const json* picked = AceTestAccess::select_ace_object(status, &key);
        REQUIRE(picked != nullptr);
        CHECK(key == "filament_hub");
    }
    SECTION("lowest ace_instance_N wins when several carry slots") {
        json status = json::object();
        status["ace_instance_1"] =
            json{{"slots", json::array({json{{"status", "available"}, {"type", "ABS"}}})}};
        status["ace_instance_0"] =
            json{{"slots", json::array({json{{"status", "available"}, {"type", "PLA"}}})}};
        std::string key;
        const json* picked = AceTestAccess::select_ace_object(status, &key);
        REQUIRE(picked != nullptr);
        CHECK(key == "ace_instance_0");
    }
}

TEST_CASE("ACE status-update path parses ace_instance_0 with slots",
          "[ams][ace][native][parse][kobra]") {
    AmsBackendAceTestHelper helper;

    json inst = json{
        {"model", "ACE Pro"},
        {"status", "ready"},
        {"slots",
         json::array({
             json{{"status", "available"}, {"type", "PETG"}, {"color", json::array({0, 85, 255})}},
             json{{"status", "empty"}},
         })},
    };
    json status = json::object();
    status["ace_instance_0"] = inst;

    json notification = {{"params", json::array({status, 4242.0})}};
    helper.test_handle_status_update(notification);

    auto info = helper.get_system_info();
    CHECK(info.total_slots == 2);
    CHECK(helper.get_slot_info(0).material == "PETG");
    CHECK(helper.get_slot_info(0).color_rgb == 0x0055FFu);
}

// ============================================================================
// #1069 live capture: loaded-slot and live-shape support.
//
// On this driver no slot is ever "loaded" — the manager's current_index is the
// only seat signal, slots carry `material` (not `type`), the dryer nests
// under `dryer_status`, and REST /status carries the seat as
// ace_manager.current_index.
// ============================================================================

TEST_CASE_METHOD(LVGLTestFixture,
                 "ACE initial query seats the loaded slot from manager current_index",
                 "[ams][ace][1069]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper helper(&client);

    helper.test_on_started();
    // The bootstrap must ask printer.objects.query for the known ACE object
    // names; the reply defers through the UpdateQueue like the real socket.
    REQUIRE_FALSE(client.rpc_calls.empty());
    const auto& call = client.rpc_calls.back();
    REQUIRE(call.method == "printer.objects.query");
    REQUIRE(call.success_cb);
    call.success_cb(make_kobra_objects_query_response(2));
    helix::ui::UpdateQueue::instance().drain();

    auto info = helper.get_test_system_info();
    // Sibling proof the instance parse ran, so the seat asserts below cannot
    // read green off an empty parse.
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slots.size() == 4);
    CHECK(info.units[0].name == "Anycubic Color Engine Pro");
    CHECK(info.version == "V1.3.856");
    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_slot_info(0).color_rgb == 0x00E676u);

    // T2 is loaded, per the manager's current_index.
    CHECK(info.filament_loaded == true);
    CHECK(info.current_tool == 2);
    CHECK(helper.get_slot_info(2).status == SlotStatus::LOADED);
    CHECK(helper.get_slot_info(1).status != SlotStatus::LOADED);

    // Capture dryer state: stopped, ambient 34.
    auto dryer = helper.get_test_dryer_info();
    CHECK(dryer.active == false);
    CHECK(dryer.current_temp_c == 34.0f);
}

TEST_CASE("ACE on_started without a client is a no-op, not a crash", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;

    helper.test_on_started();
    helix::ui::UpdateQueue::instance().drain();

    auto info = helper.get_test_system_info();
    CHECK(info.units.empty());
    CHECK(info.filament_loaded == false);
}

TEST_CASE("ACE manager-only notify with current_index -1 clears the seat", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(2));

    auto info = helper.get_test_system_info();
    REQUIRE(info.filament_loaded == true);
    REQUIRE(helper.get_slot_info(2).status == SlotStatus::LOADED);

    json frame = json::object();
    frame["ace"] = make_kobra_manager_object(-1);
    helper.test_handle_status_update({{"params", json::array({frame, 4242.0})}});

    info = helper.get_test_system_info();
    CHECK(info.filament_loaded == false);
    CHECK(info.current_tool == -1);
    CHECK(info.current_slot == -1);
    CHECK(helper.get_slot_info(2).status != SlotStatus::LOADED);
    // Sibling proof the notify parse ran against live slot state.
    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_slot_info(0).color_rgb == 0x00E676u);
}

TEST_CASE("ACE combined notify frame applies instance slots AND manager seat", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());

    // Next frame carries both objects: slot 3's spool swapped (ABS, new
    // color) in ace_instance_0, and the manager still holding the T2 seat.
    json changed_instance = make_kobra_instance_object();
    changed_instance["slots"][3]["material"] = "ABS";
    changed_instance["slots"][3]["color"] = json::array({63, 81, 181});

    json frame = json::object();
    frame["ace"] = make_kobra_manager_object(2);
    frame["ace_instance_0"] = changed_instance;
    helper.test_handle_status_update({{"params", json::array({frame, 4243.0})}});

    // The instance half of the frame landed.
    CHECK(helper.get_slot_info(3).material == "ABS");
    CHECK(helper.get_slot_info(3).color_rgb == 0x3F51B5u);
    // And the manager half seated T2 on top of it.
    auto info = helper.get_test_system_info();
    CHECK(info.filament_loaded == true);
    CHECK(helper.get_slot_info(2).status == SlotStatus::LOADED);
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE REST fallback seats from ace_manager current_index",
                 "[ams][ace][1069]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    RestResponse not_found;
    not_found.success = false;
    not_found.status_code = 404;
    not_found.error = "Not Found";
    api.rest_mock().mock_set_get_response("/server/ace/info", not_found);

    RestResponse status_ok;
    status_ok.success = true;
    status_ok.status_code = 200;
    status_ok.data = json{{"result", make_kobra_rest_status_result()}};
    api.rest_mock().mock_set_get_response("/server/ace/status", status_ok);

    RestResponse slots_ok;
    slots_ok.success = true;
    slots_ok.status_code = 200;
    slots_ok.data = json{{"result", json{{"slots", make_kobra_slots_array()}}}};
    api.rest_mock().mock_set_get_response("/server/ace/slots", slots_ok);

    AmsBackendAce backend(&api, nullptr);

    // Two poll cycles, as the 500 ms loop runs them: the first /status seat
    // arrives before /slots has populated any unit, and the next /status
    // re-states it against a populated slot vector.
    for (int i = 0; i < 2; ++i) {
        AceTestAccess::poll_status(backend);
        AceTestAccess::poll_slots(backend);
        helix::ui::UpdateQueue::instance().drain();
    }

    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.filament_loaded == true);
    CHECK(info.current_tool == 2);
    CHECK(backend.get_slot_info(2).status == SlotStatus::LOADED);
    CHECK(backend.get_slot_info(0).material == "PLA");

    // Capture stop-state dryer values and the instance's ambient temp.
    auto dryer = backend.get_dryer_info();
    CHECK(dryer.active == false);
    CHECK(dryer.target_temp_c == 0.0f);
    CHECK(dryer.duration_min == 0);
    CHECK(dryer.remaining_min == 0);
    CHECK(dryer.current_temp_c == 34.0f);
}

TEST_CASE("ACE object path reads dryer under the dryer_status key", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;

    json inst = make_kobra_instance_object();
    inst["dryer_status"] =
        json{{"status", "run"}, {"target_temp", 55}, {"duration", 240}, {"remain_time", 12000}};
    inst["temp"] = 41;
    AceTestAccess::parse_ace(helper, inst);

    auto d = helper.get_test_dryer_info();
    CHECK(d.active == true);
    CHECK(d.target_temp_c == 55.0f);
    CHECK(d.duration_min == 240);
    CHECK(d.remaining_min == 200);
    CHECK(d.current_temp_c == 41.0f);
}

TEST_CASE("ACE dryer current_temp beats the ambient temp when stated", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;

    // A bridge stating both: the dryer's own current temp is the more
    // specific reading than the top-level ambient.
    AceTestAccess::parse_ace(
        helper,
        json{{"temp", 28},
             {"dryer", json{{"active", true}, {"current_temp", 45.5}, {"target_temp", 55.0}}}});

    auto d = helper.get_test_dryer_info();
    CHECK(d.current_temp_c == 45.5f);
    CHECK(d.active == true);
    CHECK(d.target_temp_c == 55.0f);
}

TEST_CASE("ACE manager delta without current_index keeps the instance delta", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());

    // Toolchange starting: the manager moved only target_index (current_index
    // still holds the old tool, so it is not in the delta), and the instance
    // reports "loading" in the same status cycle.
    json mgr = make_kobra_manager_object(2);
    mgr.erase("current_index");
    mgr["target_index"] = 3;

    json frame = json::object();
    frame["ace"] = mgr;
    frame["ace_instance_0"] = json{{"status", "loading"}};
    helper.test_handle_status_update({{"params", json::array({frame, 4244.0})}});

    // The instance half landed (its "loading" shows); the manager half had
    // nothing to say and must not have swallowed it.
    CHECK(helper.get_test_system_info().action == AmsAction::LOADING);
    CHECK(helper.get_slot_info(0).material == "PLA");
}

TEST_CASE("ACE higher instance's slots do not overwrite the first unit's", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());

    // Unit 1's delta carries a whole slots array; unit 0's carries only a
    // temp delta. Unit 0 keeps its own inventory and takes its own temp.
    json unit1 = make_kobra_instance_object();
    unit1["instance"] = 1;
    unit1["slots"][0]["material"] = "ABS";
    unit1["slots"][0]["color"] = json::array({63, 81, 181});

    json frame = json::object();
    frame["ace_instance_0"] = json{{"temp", 35.2}};
    frame["ace_instance_1"] = unit1;
    helper.test_handle_status_update({{"params", json::array({frame, 4245.0})}});

    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_slot_info(0).color_rgb == 0x00E676u);
    CHECK(helper.get_test_dryer_info().current_temp_c == 35.2f);
    CHECK(helper.get_slot_info(4).material == "ABS");
}

TEST_CASE("ACE instance delta updates only the unit it names", "[ams][ace][1835]") {
    AmsBackendAceTestHelper helper;

    json unit1 = make_kobra_instance_object();
    unit1["instance"] = 1;
    unit1["slots"][0]["material"] = "ABS";
    unit1["slots"][0]["color"] = json::array({63, 81, 181});

    SECTION("a delta naming only instance 1 leaves unit 0 alone") {
        json first = json::object();
        first["ace_instance_0"] = make_kobra_instance_object();
        helper.test_handle_status_update({{"params", json::array({first, 4240.0})}});
        REQUIRE(helper.get_slot_info(0).material == "PLA");

        json frame = json::object();
        frame["ace_instance_1"] = unit1;
        helper.test_handle_status_update({{"params", json::array({frame, 4241.0})}});

        CHECK(helper.get_slot_info(0).material == "PLA");
        CHECK(helper.get_slot_info(0).color_rgb == 0x00E676u);
        CHECK(helper.get_slot_info(4).material == "ABS");
    }

    SECTION("a frame naming two instances lands each on its own unit") {
        json first = json::object();
        first["ace_instance_1"] = make_kobra_instance_object();
        helper.test_handle_status_update({{"params", json::array({first, 4240.0})}});
        REQUIRE(helper.get_slot_info(4).material == "PLA");

        json unit0 = unit1;
        unit0["instance"] = 0;
        json frame = json::object();
        frame["ace_instance_0"] = unit0;
        frame["ace_instance_1"] = json{{"temp", 35.2}};
        helper.test_handle_status_update({{"params", json::array({frame, 4241.0})}});

        CHECK(helper.get_slot_info(0).material == "ABS");
        CHECK(helper.get_slot_info(4).material == "PLA");
        CHECK(helper.get_dryer_info(1).current_temp_c == 35.2f);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE REST unit-status idle keeps an in-flight load",
                 "[ams][ace][1069]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    RestResponse status_ok;
    status_ok.success = true;
    status_ok.status_code = 200;
    status_ok.data = json{{"result", make_kobra_rest_status_result()}};
    api.rest_mock().mock_set_get_response("/server/ace/status", status_ok);

    AmsBackendAce backend(&api, nullptr);

    // A local load is in flight: do_load_filament sets LOADING optimistically
    // precisely because the module may not report "loading" itself.
    AceTestAccess::parse_ace(backend, json{{"status", "loading"}});
    REQUIRE(backend.get_system_info().action == AmsAction::LOADING);

    // The ACEPRO driver's /status states the UNIT's status ("ready"), which resolves
    // to IDLE — it must not demote the in-flight op.
    AceTestAccess::poll_status(backend);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(backend.get_system_info().action == AmsAction::LOADING);

    // Sibling proof the polls are being parsed: /slots populates the unit,
    // and the next /status seats onto it (the first seat landed before any
    // unit existed, so current_slot stayed -1) — still without demoting.
    AceTestAccess::poll_slots(backend);
    AceTestAccess::poll_status(backend);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(backend.get_system_info().action == AmsAction::LOADING);
    CHECK(backend.get_system_info().current_tool == 2);
    CHECK(backend.get_slot_info(2).status == SlotStatus::LOADED);

    // The same fallback still surfaces recognized words: an errored unit
    // shows ERROR.
    json errored = make_kobra_rest_status_result();
    errored["status"] = "error";
    RestResponse status_err;
    status_err.success = true;
    status_err.status_code = 200;
    status_err.data = json{{"result", errored}};
    api.rest_mock().mock_set_get_response("/server/ace/status", status_err);

    AceTestAccess::poll_status(backend);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(backend.get_system_info().action == AmsAction::ERROR);
}

TEST_CASE("ACE object-path material prefers material and keeps the type fallback",
          "[ams][ace][1069]") {
    SECTION("type only (ValgACE spelling) still parses material") {
        AmsBackendAceTestHelper helper;
        AceTestAccess::parse_ace(helper, json{{"model", "ACE Pro"},
                                              {"firmware", "1.2.3"},
                                              {"status", "ready"},
                                              {"slots", json::array({json{
                                                            {"status", "available"},
                                                            {"color", json::array({255, 0, 0})},
                                                            {"type", "ABS"},
                                                        }})}});
        CHECK(helper.get_slot_info(0).material == "ABS");
    }
    SECTION("material wins when both keys are stated") {
        AmsBackendAceTestHelper helper;
        AceTestAccess::parse_ace(helper, json{{"model", "ACE Pro"},
                                              {"firmware", "1.2.3"},
                                              {"status", "ready"},
                                              {"slots", json::array({json{
                                                            {"status", "ready"},
                                                            {"material", "PETG"},
                                                            {"type", "PLA"},
                                                            {"color", json::array({0, 255, 0})},
                                                        }})}});
        CHECK(helper.get_slot_info(0).material == "PETG");
    }
}

// --- Fix 3: REST slot parser accepts `type` as a material alias -------------

TEST_CASE("ACE parse_slots_response falls back to type for material", "[ams][ace][parse][kobra]") {
    AmsBackendAceTestHelper helper;

    // The live capture shows /slots returning `material`; `type` is the
    // ValgACE spelling, kept as the fallback.
    json data = {
        {"slots", {{{"index", 0}, {"status", "ready"}, {"type", "PLA"}, {"color", "#FF0000"}}}}};

    bool changed = helper.test_parse_slots_response(data);
    REQUIRE(changed == true);

    auto slot0 = helper.get_slot_info(0);
    CHECK(slot0.material == "PLA"); // type -> material
}

TEST_CASE("ACE parse_slots_response prefers material over type when both present",
          "[ams][ace][parse][kobra]") {
    AmsBackendAceTestHelper helper;

    json data = {{"slots",
                  {{{"index", 0},
                    {"status", "ready"},
                    {"material", "PETG"},
                    {"type", "PLA"},
                    {"color", "#00FF00"}}}}};

    helper.test_parse_slots_response(data);
    CHECK(helper.get_slot_info(0).material == "PETG"); // explicit material wins
}

// --- Fix 4: widen REST slot status vocabulary to mirror the object path ------

TEST_CASE("ACE parse_slots_response maps ready/preload/running to AVAILABLE",
          "[ams][ace][parse][kobra]") {
    AmsBackendAceTestHelper helper;

    json data = {{"slots",
                  {{{"index", 0}, {"status", "ready"}},
                   {{"index", 1}, {"status", "preload"}},
                   {{"index", 2}, {"status", "running"}},
                   {{"index", 3}, {"status", "runout"}}}}};

    helper.test_parse_slots_response(data);

    CHECK(helper.get_slot_info(0).status == SlotStatus::AVAILABLE); // ready
    CHECK(helper.get_slot_info(1).status == SlotStatus::AVAILABLE); // preload
    CHECK(helper.get_slot_info(2).status == SlotStatus::AVAILABLE); // running
    CHECK(helper.get_slot_info(3).status == SlotStatus::EMPTY);     // runout
}

TEST_CASE("ACE parse_slots_response maps unknown to UNKNOWN like the object path",
          "[ams][ace][parse][kobra]") {
    AmsBackendAceTestHelper helper;

    json data = {{"slots", {{{"index", 0}, {"status", "unknown"}}}}};
    helper.test_parse_slots_response(data);
    CHECK(helper.get_slot_info(0).status == SlotStatus::UNKNOWN);
}

// --- Fix 2a: /status carries model + firmware (no /info required) ------------

TEST_CASE("ACE parse_status_response derives model and firmware", "[ams][ace][parse][kobra]") {
    AmsBackendAceTestHelper helper;

    // The ACEPRO driver's /server/ace/status envelope carries model + firmware, so the
    // backend no longer needs /server/ace/info to identify the hardware.
    json data = {{"model", "ACE Pro"}, {"firmware", "2.5.1"}, {"loaded_slot", -1}};

    helper.test_parse_status_response(data);
    auto info = helper.get_test_system_info();

    CHECK(info.type_name == "ACE");
    CHECK(info.version == "2.5.1"); // firmware -> version
}

// --- Fix 2b: /info optional — no false "install ValgACE" error --------------

TEST_CASE_METHOD(LVGLTestFixture,
                 "ACE missing /info does not surface an error when /status succeeds",
                 "[ams][ace][rest_fallback][kobra]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    // ACEPRO surface: /info 404s, /status + /slots succeed. /status carries model.
    RestResponse info_404;
    info_404.success = false;
    info_404.status_code = 404;
    info_404.error = "Not Found";
    api.rest_mock().mock_set_get_response("/server/ace/info", info_404);

    RestResponse status_ok;
    status_ok.success = true;
    status_ok.status_code = 200;
    status_ok.data = {
        {"result", {{"model", "ACE Pro"}, {"firmware", "2.5.1"}, {"loaded_slot", -1}}}};
    api.rest_mock().mock_set_get_response("/server/ace/status", status_ok);
    // /slots falls through to the mock's built-in 4-slot canned response.

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;

    std::vector<std::string> events;
    backend.set_event_callback(
        [&events](const std::string& ev, const std::string&) { events.push_back(ev); });

    // Drive the poll methods the loop would run: /info fails repeatedly (up to
    // the give-up threshold), while /status + /slots succeed each cycle.
    for (int i = 0; i < 4; ++i) {
        AceTestAccess::poll_info(backend);
        AceTestAccess::poll_status(backend);
        AceTestAccess::poll_slots(backend);
        helix::ui::UpdateQueue::instance().drain();
    }

    // No error event surfaced — /status is succeeding, so the "install
    // ace_status.py from ValgACE" toast must NOT fire (the user already has a
    // working bridge; #1069).
    CHECK(std::count(events.begin(), events.end(), std::string(AmsBackend::kEventError)) == 0);

    // Backend populated model + slots purely from /status + /slots.
    auto info = backend.get_system_info();
    CHECK(info.type_name == "ACE");
    CHECK(info.version == "2.5.1");
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].slots.size() == 4);
}

// Two units behind the ACEPRO bridge with T1 loaded. Asked for no instance the
// bridge serves the instance whose number equals current_index, so the second
// unit; the backend pins instance 0 and takes each slot's tool from the slot.
TEST_CASE_METHOD(LVGLTestFixture, "ACE REST bridge serves instance 0 with its own tool numbers",
                 "[ams][ace][rest_fallback][kobra]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    auto ok = [](json result) {
        RestResponse resp;
        resp.success = true;
        resp.status_code = 200;
        resp.data = {{"result", std::move(result)}};
        return resp;
    };
    auto slots_with_tools = [](int first_tool, const char* material) {
        json slots = json::array();
        for (int i = 0; i < 4; ++i) {
            slots.push_back(json{{"index", i},
                                 {"tool", first_tool + i},
                                 {"status", "ready"},
                                 {"material", material},
                                 {"color", json::array({255, 0, 0})}});
        }
        return slots;
    };
    const json manager = {{"current_index", 1}, {"target_index", -1}, {"ace_instances", 2}};
    api.rest_mock().mock_set_get_response("/server/ace/status?instance=0",
                                          ok({{"model", "ACE Pro"},
                                              {"status", "ready"},
                                              {"instance_index", 0},
                                              {"ace_manager", manager}}));
    api.rest_mock().mock_set_get_response("/server/ace/slots?instance=0",
                                          ok({{"slots", slots_with_tools(0, "PLA")}}));
    api.rest_mock().mock_set_get_response("/server/ace/status", ok({{"model", "ACE Pro"},
                                                                    {"status", "ready"},
                                                                    {"instance_index", 1},
                                                                    {"ace_manager", manager}}));
    api.rest_mock().mock_set_get_response("/server/ace/slots",
                                          ok({{"slots", slots_with_tools(4, "ABS")}}));

    AmsBackendAceTestHelper backend(&api, nullptr);
    for (int i = 0; i < 2; ++i) {
        AceTestAccess::poll_status(backend);
        AceTestAccess::poll_slots(backend);
        helix::ui::UpdateQueue::instance().drain();
    }

    const auto info = backend.get_system_info();
    CHECK(backend.get_slot_info(0).material == "PLA");
    CHECK(info.current_tool == 1);
    CHECK(info.current_slot == 1);
    backend.set_running(true);
    backend.captured_gcodes.clear();
    REQUIRE(backend.load_filament(2).success());
    REQUIRE_FALSE(backend.captured_gcodes.empty());
    CHECK(backend.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=2");
}

// The REST slots carry each slot's `tool`, read rather than assumed from the
// slot's position: the seat and ACE_CHANGE_TOOL follow it.
TEST_CASE("ACE REST slots take the tool each slot names", "[ams][ace][rest_fallback][kobra]") {
    AmsBackendAceTestHelper b;
    json slots = make_kobra_slots_array();
    const int tools[] = {6, 5, 4, 7};
    for (int i = 0; i < 4; ++i) {
        slots[i]["tool"] = tools[i];
    }
    // The seat arrives before the slots name their tools: T5 is no slot yet.
    b.test_parse_slots_response(json{{"slots", make_kobra_slots_array()}});
    for (int i = 0; i < 4; ++i) {
        REQUIRE(b.get_slot_info(i).mapped_tool == i);
    }
    json untooled = make_kobra_slots_array();
    for (auto& slot : untooled) {
        slot.erase("tool");
    }
    b.test_parse_slots_response(json{{"slots", untooled}});
    b.test_parse_status_response(
        json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", 5}}}});
    REQUIRE(b.get_test_system_info().current_slot == -1);

    // The slots naming them re-seat T5 and publish the map.
    REQUIRE(b.test_parse_slots_response(json{{"slots", slots}}));
    const auto info = b.get_test_system_info();
    CHECK(info.current_slot == 1);
    REQUIRE(info.tool_to_slot_map.size() > 7);
    CHECK(info.tool_to_slot_map[6] == 0);
    CHECK(info.tool_to_slot_map[7] == 3);
    b.test_parse_status_response(
        json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", -1}}}});
    b.set_running(true);
    b.captured_gcodes.clear();
    REQUIRE(b.load_filament(0).success());
    CHECK(b.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=6");
}

// The ACEPRO bridge answers an instance it does not have (?instance=0 on a
// chain with no instance 0) with HTTP 200 and a result carrying only `error`.
// That is a failed poll: it keeps the inventory and counts toward the
// missing-bridge error, never an empty unit 0.
TEST_CASE_METHOD(LVGLTestFixture, "ACE REST error result is a failed poll",
                 "[ams][ace][rest_fallback][kobra]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    RestResponse error_result;
    error_result.success = true;
    error_result.status_code = 200;
    error_result.data = {{"result",
                          {{"error", "Requested ACE instance 0 is unavailable"},
                           {"instance_index", 0},
                           {"available_instances", json::array({1})},
                           {"ace_instance_count", 2}}}};

    AmsBackendAceTestHelper backend(&api, nullptr);
    int error_events = 0;
    backend.set_event_callback([&error_events](const std::string& ev, const std::string&) {
        if (ev == AmsBackend::kEventError)
            ++error_events;
    });

    SECTION("an inventory already shown stays") {
        AceTestAccess::poll_status(backend);
        AceTestAccess::poll_slots(backend);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(backend.get_slot_info(0).material == "PLA");
        api.rest_mock().mock_set_get_response("/server/ace/status", error_result);
        api.rest_mock().mock_set_get_response("/server/ace/slots", error_result);
        AceTestAccess::poll_status(backend);
        AceTestAccess::poll_slots(backend);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(backend.get_slot_info(0).material == "PLA");
        CHECK(backend.get_system_info().total_slots == 4);
    }
    SECTION("nothing but error results surfaces the missing bridge") {
        api.rest_mock().mock_set_get_response("/server/ace/status", error_result);
        api.rest_mock().mock_set_get_response("/server/ace/slots", error_result);
        for (int i = 0; i < 4; ++i) {
            AceTestAccess::poll_status(backend);
            AceTestAccess::poll_slots(backend);
            helix::ui::UpdateQueue::instance().drain();
        }
        CHECK(backend.get_system_info().units.empty());
        CHECK(error_events == 1);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE surfaces an error when the data endpoints are all missing",
                 "[ams][ace][rest_fallback][kobra]") {
    // Genuinely-missing-bridge case: /info, /status AND /slots all 404. The
    // error must still surface — but now gated on the DATA endpoints failing,
    // not on /info.
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    RestResponse not_found;
    not_found.success = false;
    not_found.status_code = 404;
    not_found.error = "Not Found";
    api.rest_mock().mock_set_get_response("/server/ace/info", not_found);
    api.rest_mock().mock_set_get_response("/server/ace/status", not_found);
    api.rest_mock().mock_set_get_response("/server/ace/slots", not_found);

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;

    int error_events = 0;
    backend.set_event_callback([&error_events](const std::string& ev, const std::string&) {
        if (ev == AmsBackend::kEventError)
            ++error_events;
    });

    // Drive enough failing /status cycles to cross the threshold.
    for (int i = 0; i < 5; ++i) {
        AceTestAccess::poll_status(backend);
        helix::ui::UpdateQueue::instance().drain();
    }

    CHECK(error_events >= 1);
}

TEST_CASE("ACE adjusts a running dryer only by stopping and restarting it",
          "[ams][ace][dryer][capability]") {
    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(nullptr, nullptr);
    AmsBackendAce& backend = *backend_reg;
    auto d = backend.get_dryer_info();
    REQUIRE(d.supported);
    // ACE_START_DRYING and ACE_STOP_DRYING are the entire surface; there is no
    // set-temperature-while-running command, so neither adjustment can be live.
    CHECK_FALSE(d.supports_live_temp);
    CHECK_FALSE(d.supports_live_duration);
}

namespace {

/// Captures what ACE would send, so a restart's DURATION can be inspected.
class AceCaptureBackend : public AmsBackendAce {
  public:
    AceCaptureBackend() : AmsBackendAce(nullptr, nullptr) {}
    std::vector<std::string> gcodes;
    helix::AmsError execute_gcode(const std::string& g) override {
        gcodes.push_back(g);
        return helix::AmsErrorHelper::success();
    }
    [[nodiscard]] bool sent(const std::string& g) const {
        return std::find(gcodes.begin(), gcodes.end(), g) != gcodes.end();
    }

    /// Commands refuse until the subscription is up; tests drive the backend directly.
    void mark_running() {
        running_ = true;
    }
};

} // namespace

TEST_CASE("Retargeting an ACE dryer keeps the time already served", "[ams][ace][dryer][update]") {
    AceCaptureBackend backend;
    backend.mark_running();
    // Three hours into a four-hour session.
    AceTestAccess::set_dryer_run(backend, 55.0f, 240, 60);
    backend.gcodes.clear();

    REQUIRE(backend.update_drying(50.0f).success());

    // ACE has no live retarget, so a temperature change restarts the cycle. It has to
    // restart on what is LEFT: restarting on the original session length silently hands
    // the user three more hours of drying they did not ask for.
    CHECK(backend.sent("ACE_START_DRYING TEMP=50 DURATION=60"));
    CHECK_FALSE(backend.sent("ACE_START_DRYING TEMP=50 DURATION=240"));
}

// ACE persists into the SHARED lane_data namespace, which Mainsail, OrcaSlicer
// and AFC's plugin also read. Publishing the lock flags false beside a user's
// edit tells every one of them the value is not the user's (#965, #1649).
// ============================================================================
// Endless spool (prestonbrown/helixscreen#1679)
// ============================================================================

namespace {
json kobra_manager_with_endless(bool on, const char* mode) {
    json mgr = make_kobra_manager_object(-1);
    mgr["endless_spool_enabled"] = on;
    mgr["endless_spool_match_mode"] = mode;
    return mgr;
}

// Slots: 0 green PLA, 1 white PETG, 2 red PETG, 3 white PLA, all ready.
void seed_endless(AmsBackendAceTestHelper& helper, bool on, const char* mode) {
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, kobra_manager_with_endless(on, mode));
}

std::vector<std::vector<int>> endless_groups(const AmsBackendAceTestHelper& helper) {
    std::vector<std::vector<int>> out;
    for (const auto& g : helper.get_endless_spool_config().groups) {
        out.push_back(g.members);
    }
    return out;
}
} // namespace

TEST_CASE("ACE endless spool is unsupported until the driver publishes it",
          "[ams][ace][endless][1679]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_ace_slot_payload("ready", 0xFF5500, "PLA"));

    CHECK_FALSE(helper.get_endless_spool_capabilities().available());
    CHECK(helper.get_device_actions().size() == 3);
}

TEST_CASE("ACE endless spool capabilities follow the driver", "[ams][ace][endless][1679]") {
    using helix::printer::EndlessSpoolEnabled;
    AmsBackendAceTestHelper helper;

    SECTION("off") {
        seed_endless(helper, false, "exact");
        auto caps = helper.get_endless_spool_capabilities();
        CHECK(caps.available());
        CHECK(caps.enabled == EndlessSpoolEnabled::Off);
        CHECK_FALSE(caps.editable());
        CHECK(helper.get_system_info().endless_spool_enabled == false);
        CHECK(helper.get_endless_spool_config().empty());
    }

    SECTION("on with a match available") {
        seed_endless(helper, true, "material");
        CHECK(helper.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
        CHECK(helper.get_system_info().endless_spool_enabled);
    }

    SECTION("on, but exact matching finds nothing: on without backup") {
        helper.set_running(true);
        auto inst = make_kobra_instance_object();
        inst["slots"][3]["color"] = json::array({1, 2, 3}); // white PLA -> unique PLA colour
        AceTestAccess::parse_ace(helper, inst);
        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "exact"));
        CHECK(helper.get_endless_spool_capabilities().enabled ==
              EndlessSpoolEnabled::OnWithoutBackup);
    }
}

TEST_CASE("ACE endless spool groups follow the match mode", "[ams][ace][endless][1679]") {
    AmsBackendAceTestHelper helper;

    SECTION("exact: same material and colour") {
        seed_endless(helper, true, "exact");
        // No two fixture slots share material AND colour.
        CHECK(endless_groups(helper).empty());
    }

    SECTION("material: same material") {
        seed_endless(helper, true, "material");
        auto groups = endless_groups(helper);
        REQUIRE(groups.size() == 2);
        CHECK(groups[0] == std::vector<int>{0, 3}); // PLA
        CHECK(groups[1] == std::vector<int>{1, 2}); // PETG
    }

    SECTION("next: every ready slot in one group") {
        seed_endless(helper, true, "next");
        auto groups = endless_groups(helper);
        REQUIRE(groups.size() == 1);
        CHECK(groups[0] == std::vector<int>{0, 1, 2, 3});
    }

    SECTION("an empty slot takes no part") {
        helper.set_running(true);
        auto inst = make_kobra_instance_object();
        inst["slots"][3]["status"] = "empty";
        AceTestAccess::parse_ace(helper, inst);
        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "next"));
        auto groups = endless_groups(helper);
        REQUIRE(groups.size() == 1);
        CHECK(groups[0] == std::vector<int>{0, 1, 2});
    }
}

// A ValgACE `ace` delta with no slots array is read as the manager half of the
// frame; it is still the primary object and must land once, leaving the slots.
TEST_CASE("ACE slotless ValgACE delta keeps the slots and applies its fields", "[ams][ace][1679]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    notify_ace(helper, make_ace_slot_payload("ready", 0xFF5500, "PLA"));
    REQUIRE(helper.get_slot_info(0).status == SlotStatus::AVAILABLE);

    notify_ace(helper, {{"status", "ready"}, {"temp", 41}});
    const auto slot = helper.get_slot_info(0);
    CHECK(slot.status == SlotStatus::AVAILABLE);
    CHECK(slot.color_rgb == 0xFF5500u);
    CHECK(slot.material == "PLA");
    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);
    CHECK(helper.get_test_system_info().total_slots == 1);
    CHECK(helper.get_test_dryer_info().current_temp_c == Catch::Approx(41.0f));
}

// Klipper batches every object that changed into one notify frame, so a
// manager delta naming no current_index rides beside an instance delta (#1679).
TEST_CASE_METHOD(LVGLTestFixture, "ACE endless spool changes at runtime reach AmsState",
                 "[ams][ace][endless][1679]") {
    using helix::printer::EndlessSpoolStatusKind;
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> reg;
    AmsBackendAceTestHelper& helper = *reg;
    helper.set_running(true);

    auto send = [&](const json& frame) {
        helper.test_handle_status_update({{"params", json::array({frame, 4242.0})}});
        helix::ui::UpdateQueue::instance().drain();
    };
    auto endless_kind = [&] {
        return static_cast<EndlessSpoolStatusKind>(
            lv_subject_get_int(ams.get_endless_state_subject()));
    };

    send({{"ace_instance_0", make_kobra_instance_object()},
          {"ace", kobra_manager_with_endless(true, "exact")}});
    REQUIRE(endless_kind() == EndlessSpoolStatusKind::OnWithoutBackup);

    SECTION("a match mode change beside an instance delta") {
        send({{"ace_instance_0", {{"temp", 35}}},
              {"ace", {{"endless_spool_match_mode", "material"}}}});
        CHECK(endless_kind() == EndlessSpoolStatusKind::On);
        CHECK(endless_groups(helper) == std::vector<std::vector<int>>{{0, 3}, {1, 2}});
    }

    SECTION("a match mode change on its own") {
        send({{"ace", {{"endless_spool_match_mode", "material"}}}});
        CHECK(endless_kind() == EndlessSpoolStatusKind::On);
    }

    SECTION("the switch turned off beside an instance delta") {
        send({{"ace_instance_0", {{"temp", 35}}}, {"ace", {{"endless_spool_enabled", false}}}});
        CHECK(endless_kind() == EndlessSpoolStatusKind::Off);
    }

    SECTION("a slot reloaded with a matching spool") {
        json slots = make_kobra_slots_array();
        slots[3]["color"] = json::array({0, 230, 118}); // green PLA, as slot 0
        send({{"ace_instance_0", {{"slots", slots}}}});
        CHECK(endless_kind() == EndlessSpoolStatusKind::On);
        CHECK(endless_groups(helper) == std::vector<std::vector<int>>{{0, 3}});
    }
}

TEST_CASE("ACE endless spool switch and match mode send the driver commands",
          "[ams][ace][endless][1679]") {
    AmsBackendAceTestHelper helper;
    seed_endless(helper, false, "exact");

    auto find = [&](const std::string& id) {
        for (auto& a : helper.get_device_actions()) {
            if (a.id == id)
                return a;
        }
        FAIL("action missing: " << id);
        return helix::printer::DeviceAction{};
    };

    // The on/off switch is the generic Endless Spool row, not a device action.
    for (const auto& a : helper.get_device_actions()) {
        CHECK(a.id != "ace_endless_spool_toggle");
    }
    CHECK(helper.get_endless_spool_capabilities().switchable);
    CHECK(std::any_cast<std::string>(find("ace_endless_spool_mode").current_value) == "exact");

    REQUIRE(helper.set_endless_spool_enabled(true).success());
    REQUIRE(helper.set_endless_spool_enabled(false).success());
    REQUIRE(
        helper.execute_device_action("ace_endless_spool_mode", std::string("material")).success());
    REQUIRE(helper.captured_gcodes.size() == 3);
    CHECK(helper.captured_gcodes[0] == "ACE_ENABLE_ENDLESS_SPOOL");
    CHECK(helper.captured_gcodes[1] == "ACE_DISABLE_ENDLESS_SPOOL");
    CHECK(helper.captured_gcodes[2] == "ACE_SET_ENDLESS_SPOOL_MODE MODE=material");

    CHECK_FALSE(
        helper.execute_device_action("ace_endless_spool_mode", std::string("bogus")).success());
    CHECK(helper.captured_gcodes.size() == 3);
}

TEST_CASE("ACE endless spool switch rejected after the send reports it", "[ams][ace][endless]") {
    AmsBackendAceTestHelper helper;
    std::vector<std::string> events;
    helper.set_event_callback(
        [&](const std::string& event, const std::string&) { events.push_back(event); });
    // Send through the real dispatch, which refuses with no API: the same
    // on_error leg Klipper's rejection takes.
    helper.dispatch_via_base = true;
    REQUIRE(helper.send_endless_spool_switch("ACE_ENABLE_ENDLESS_SPOOL").result ==
            helix::AmsResult::NOT_CONNECTED);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(std::count(events.begin(), events.end(),
                     std::string(helix::AmsBackend::kEventEndlessSpoolRefused)) == 1);
}

TEST_CASE("ACE endless spool switch is refused before the driver reports it",
          "[ams][ace][endless][1679]") {
    AmsBackendAceTestHelper helper;
    CHECK_FALSE(helper.get_endless_spool_capabilities().switchable);
    CHECK_FALSE(helper.set_endless_spool_enabled(true).success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("ACE endless spool matches the driver's ready and material rules",
          "[ams][ace][endless][1679]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);

    SECTION("a preload slot is not a swap target") {
        auto inst = make_kobra_instance_object();
        inst["slots"][3]["status"] = "preload";
        AceTestAccess::parse_ace(helper, inst);
        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "next"));
        auto groups = endless_groups(helper);
        REQUIRE(groups.size() == 1);
        CHECK(groups[0] == std::vector<int>{0, 1, 2});
    }

    SECTION("material compares case- and edge-space-insensitively") {
        auto inst = make_kobra_instance_object();
        inst["slots"][3]["material"] = " pla ";
        AceTestAccess::parse_ace(helper, inst);
        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "material"));
        auto groups = endless_groups(helper);
        REQUIRE(groups.size() == 2);
        CHECK(groups[0] == std::vector<int>{0, 3});
    }

    SECTION("unknown materials never group in material mode, but do in next") {
        auto inst = make_kobra_instance_object();
        inst["slots"][0]["material"] = "unknown";
        inst["slots"][3]["material"] = "";
        AceTestAccess::parse_ace(helper, inst);
        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "material"));
        auto groups = endless_groups(helper);
        REQUIRE(groups.size() == 1);
        CHECK(groups[0] == std::vector<int>{1, 2});

        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "next"));
        CHECK(endless_groups(helper)[0] == std::vector<int>{0, 1, 2, 3});
    }

    SECTION("a frame that omits the endless fields keeps the state") {
        AceTestAccess::parse_ace(helper, make_kobra_instance_object());
        AceTestAccess::parse_ace(helper, kobra_manager_with_endless(true, "material"));
        AceTestAccess::parse_ace(helper, make_kobra_instance_object());
        json delta = {{"current_index", -1}};
        AceTestAccess::parse_ace(helper, delta);
        CHECK(helper.get_endless_spool_capabilities().available());
        CHECK(helper.get_endless_spool_capabilities().enabled ==
              helix::printer::EndlessSpoolEnabled::On);
        CHECK(endless_groups(helper).size() == 2);
    }
}

// ============================================================================
// Per-slot park_state (prestonbrown/helixscreen#1678)
//
// The driver marks a slot "parked" after a sensor-verified unload or smart
// load. An idle parked slot draws its strand staged at the hub; every in-flight
// and sensor rule still outranks it.
// ============================================================================

namespace {

json kobra_instance_with_park_states(const std::vector<std::optional<std::string>>& states) {
    json instance = make_kobra_instance_object();
    for (size_t i = 0; i < states.size(); ++i) {
        if (states[i]) {
            instance["slots"][i]["park_state"] = *states[i];
        }
    }
    return instance;
}

json kobra_idle_manager() {
    json mgr = make_kobra_manager_object(-1);
    mgr["rdm_sensor"] = false;
    mgr["toolhead_sensor"] = false;
    return mgr;
}

} // namespace

TEST_CASE("ACE idle parked slot draws staged at the hub", "[ams][ace][segment][park][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(
        helper, kobra_instance_with_park_states({"unknown", "parked", "unknown", std::nullopt}));
    AceTestAccess::parse_ace(helper, kobra_idle_manager());

    CHECK(helper.get_slot_filament_segment(1) == PathSegment::OUTPUT);
    CHECK(helper.get_slot_filament_segment(0) == PathSegment::SPOOL);
    // a missing field reads as unknown
    CHECK(helper.get_slot_filament_segment(3) == PathSegment::SPOOL);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);

    SECTION("an empty bay stays empty whatever the driver remembers") {
        json instance = kobra_instance_with_park_states({"parked"});
        instance["slots"][0]["status"] = "empty";
        AceTestAccess::parse_ace(helper, instance);
        CHECK(helper.get_slot_filament_segment(0) == PathSegment::NONE);
    }

    SECTION("a later frame that clears the park returns the slot to the spool") {
        AceTestAccess::parse_ace(
            helper, kobra_instance_with_park_states({"unknown", "unknown", "unknown", "unknown"}));
        CHECK(helper.get_slot_filament_segment(1) == PathSegment::SPOOL);
    }
}

TEST_CASE("ACE park_state absent, unknown or unrecognised draws at the spool",
          "[ams][ace][segment][park][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);

    SECTION("older driver: no field anywhere") {
        AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    }
    SECTION("restart: every slot unknown") {
        AceTestAccess::parse_ace(
            helper, kobra_instance_with_park_states({"unknown", "unknown", "unknown", "unknown"}));
    }
    SECTION("a string the backend does not know") {
        AceTestAccess::parse_ace(
            helper, kobra_instance_with_park_states({"retracted", "PARKED", "", "staged"}));
    }
    AceTestAccess::parse_ace(helper, kobra_idle_manager());

    for (int slot = 0; slot < 4; ++slot) {
        CHECK(helper.get_slot_filament_segment(slot) == PathSegment::SPOOL);
    }
}

TEST_CASE("ACE loaded park_state defers to the seat and the sensors",
          "[ams][ace][segment][park][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(
        helper, kobra_instance_with_park_states({"parked", "loaded", "parked", "parked"}));

    SECTION("loaded with nothing seated and the path empty reads as today") {
        AceTestAccess::parse_ace(helper, kobra_idle_manager());
        CHECK(helper.get_slot_filament_segment(1) == PathSegment::SPOOL);
    }

    SECTION("a seated slot answers NOZZLE even though the driver says parked") {
        json seated = make_kobra_manager_object(0);
        AceTestAccess::parse_ace(helper, seated);
        CHECK(helper.get_slot_filament_segment(0) == PathSegment::NOZZLE);
        CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
    }

    SECTION("a seat with the path clear is not drawn at the hub by its park_state") {
        json seated = make_kobra_manager_object(0);
        seated["rdm_sensor"] = false;
        seated["toolhead_sensor"] = false;
        AceTestAccess::parse_ace(helper, seated);
        CHECK(helper.get_filament_segment() == PathSegment::NONE);
        CHECK(helper.get_slot_filament_segment(0) == PathSegment::SPOOL);
    }
}

TEST_CASE("ACE parked slot that becomes a toolchange target follows the in-flight rules",
          "[ams][ace][segment][park][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(
        helper, kobra_instance_with_park_states({"unknown", "parked", "parked", "unknown"}));
    AceTestAccess::parse_ace(helper, kobra_idle_manager());
    REQUIRE(helper.get_slot_filament_segment(1) == PathSegment::OUTPUT);
    REQUIRE(helper.get_slot_filament_segment(2) == PathSegment::OUTPUT);

    // The driver raises the swap toward T1 with nothing seated: a load.
    notify_ace(helper, {{"target_index", 1}});
    auto info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::LOADING);
    CHECK(info.path_active_slot() == 1);
    CHECK(helper.get_slot_filament_segment(1) == PathSegment::SPOOL);
    CHECK(helper.get_slot_filament_segment(2) == PathSegment::SPOOL);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);

    notify_ace(helper, {{"rdm_sensor", true}});
    CHECK(helper.get_filament_segment() == PathSegment::OUTPUT);

    notify_ace(helper, {{"toolhead_sensor", true}});
    CHECK(helper.get_filament_segment() == PathSegment::TOOLHEAD);

    notify_ace(helper, {{"current_index", 1}, {"target_index", -1}});
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
    CHECK(helper.get_slot_filament_segment(1) == PathSegment::NOZZLE);
}

TEST_CASE("ACE REST slots bridge carries park_state", "[ams][ace][segment][park][1678]") {
    AmsBackendAceTestHelper helper;
    json slots = make_kobra_slots_array();
    slots[2]["park_state"] = "parked";
    slots[3]["park_state"] = "loaded";
    REQUIRE(helper.test_parse_slots_response({{"slots", slots}}));

    CHECK(helper.get_slot_filament_segment(2) == PathSegment::OUTPUT);
    CHECK(helper.get_slot_filament_segment(3) == PathSegment::SPOOL);
    CHECK(helper.get_slot_filament_segment(0) == PathSegment::SPOOL);
}

// ============================================================================
// Device actions: unit + slot addressing per driver (prestonbrown/helixscreen#1821)
// ============================================================================

namespace {
json four_slot_array() {
    return json::array({json{{"status", "ready"}}, json{{"status", "ready"}},
                        json{{"status", "ready"}}, json{{"status", "ready"}}});
}

json status_notification(const std::string& key, const json& obj) {
    json status = json::object();
    status[key] = obj;
    return json{{"params", json::array({status, 1.0})}};
}

// Feed the backend one driver's status surface with a four-slot unit.
void present_driver_surface(AmsBackendAceTestHelper& b, const std::string& surface) {
    if (surface == "rest") {
        b.test_parse_slots_response(json{{"slots", four_slot_array()}});
        b.test_parse_status_response(json{{"model", "ACE Pro"}});
    } else if (surface == "rest+ace_manager") {
        b.test_parse_slots_response(json{{"slots", four_slot_array()}});
        b.test_parse_status_response(
            json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", -1}}}});
    } else {
        b.test_handle_status_update(
            status_notification(surface, json{{"slots", four_slot_array()}}));
    }
}

// Every gcode the three slot-addressed actions send for the current slot, in
// order: feed, retract, feed assist on, feed assist off.
std::vector<std::string> run_slot_actions(AmsBackendAceTestHelper& b) {
    b.captured_gcodes.clear();
    REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
    REQUIRE(b.execute_device_action("ace_manual_retract", {}).success());
    REQUIRE(b.execute_device_action("ace_feed_assist_toggle", std::any(true)).success());
    REQUIRE(b.execute_device_action("ace_feed_assist_toggle", std::any(false)).success());
    return b.captured_gcodes;
}
} // namespace

TEST_CASE("ACE slot actions address the hub by INDEX= on single-hub drivers",
          "[ams][ace][device_actions]") {
    const std::string surface = GENERATE(as<std::string>{}, "filament_hub", "ace", "rest");
    CAPTURE(surface);
    AmsBackendAceTestHelper b;
    present_driver_surface(b, surface);
    AceTestAccess::set_seat(b, 2, true);

    CHECK(run_slot_actions(b) == std::vector<std::string>{
                                     "ACE_FEED INDEX=2 LENGTH=50 SPEED=50",
                                     "ACE_RETRACT INDEX=2 LENGTH=50 SPEED=50",
                                     "ACE_ENABLE_FEED_ASSIST INDEX=2",
                                     "ACE_DISABLE_FEED_ASSIST INDEX=2",
                                 });
}

TEST_CASE("ACE slot actions name INSTANCE= and the local INDEX= on the ACEPRO driver",
          "[ams][ace][device_actions][kobra]") {
    const std::string surface = GENERATE(as<std::string>{}, "ace_instance_0", "rest+ace_manager");
    CAPTURE(surface);
    AmsBackendAceTestHelper b;
    present_driver_surface(b, surface);

    SECTION("one unit") {
        AceTestAccess::set_seat(b, 2, true);
        CHECK(run_slot_actions(b) == std::vector<std::string>{
                                         "ACE_FEED INSTANCE=0 INDEX=2 LENGTH=50 SPEED=50",
                                         "ACE_RETRACT INSTANCE=0 INDEX=2 LENGTH=50 SPEED=50",
                                         "ACE_ENABLE_FEED_ASSIST INSTANCE=0 INDEX=2",
                                         "ACE_DISABLE_FEED_ASSIST INSTANCE=0 INDEX=2",
                                     });
    }
    // The REST bridge serves one unit, so only the object path has a second.
    if (surface == "ace_instance_0") {
        SECTION("two units: global slot 5 is the second unit's slot 1") {
            AceTestAccess::append_unit(b, 4);
            AceTestAccess::set_seat(b, 5, true);
            CHECK(run_slot_actions(b) == std::vector<std::string>{
                                             "ACE_FEED INSTANCE=1 INDEX=1 LENGTH=50 SPEED=50",
                                             "ACE_RETRACT INSTANCE=1 INDEX=1 LENGTH=50 SPEED=50",
                                             "ACE_ENABLE_FEED_ASSIST INSTANCE=1 INDEX=1",
                                             "ACE_DISABLE_FEED_ASSIST INSTANCE=1 INDEX=1",
                                         });
        }
    }
}

TEST_CASE("ACE slot actions take INSTANCE= from the driver's own instance number",
          "[ams][ace][device_actions][kobra]") {
    AmsBackendAceTestHelper b;
    b.test_handle_status_update(
        status_notification("ace_instance_1", json{{"slots", four_slot_array()}}));
    // Unit 1 is ace_instance_1, after unit 0's four slots: its slot 2 is global 6.
    AceTestAccess::set_seat(b, 6, true);

    CHECK(run_slot_actions(b) == std::vector<std::string>{
                                     "ACE_FEED INSTANCE=1 INDEX=2 LENGTH=50 SPEED=50",
                                     "ACE_RETRACT INSTANCE=1 INDEX=2 LENGTH=50 SPEED=50",
                                     "ACE_ENABLE_FEED_ASSIST INSTANCE=1 INDEX=2",
                                     "ACE_DISABLE_FEED_ASSIST INSTANCE=1 INDEX=2",
                                 });
}

namespace {
// Answer the backend's startup printer.objects.query with @p status.
void answer_initial_query(helix::test::FakeMoonrakerClient& client, const json& status) {
    REQUIRE_FALSE(client.rpc_calls.empty());
    const auto& call = client.rpc_calls.back();
    REQUIRE(call.method == "printer.objects.query");
    REQUIRE(call.success_cb);
    call.success_cb(json{{"result", json{{"status", status}}}});
    helix::ui::UpdateQueue::instance().drain();
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ACE delta for one instance after the startup query",
                 "[ams][ace][1835]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper b(&client);
    b.test_on_started();

    json other = make_kobra_instance_object();
    other["slots"][0]["material"] = "ABS";

    SECTION("a delta for instance 1 updates unit 1 and leaves unit 0") {
        answer_initial_query(client, json{{"ace_instance_0", make_kobra_instance_object()},
                                          {"ace_instance_1", make_kobra_instance_object()}});
        REQUIRE(b.get_slot_info(0).material == "PLA");
        REQUIRE(b.get_slot_info(4).material == "PLA");
        b.test_handle_status_update(status_notification("ace_instance_1", other));
        CHECK(b.get_slot_info(0).material == "PLA");
        CHECK(b.get_slot_info(4).material == "ABS");
    }
    SECTION("a delta for instance 0 updates unit 0 and leaves unit 1") {
        answer_initial_query(client, json{{"ace_instance_0", json{{"status", "ready"}}},
                                          {"ace_instance_1", make_kobra_instance_object()}});
        REQUIRE(b.get_slot_info(4).material == "PLA");
        b.test_handle_status_update(status_notification("ace_instance_0", other));
        CHECK(b.get_slot_info(0).material == "ABS");
        CHECK(b.get_slot_info(4).material == "PLA");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ACE INSTANCE= follows the unit a slot belongs to, not a delta",
                 "[ams][ace][device_actions][kobra]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper b(&client);
    b.test_on_started();

    SECTION("a delta naming only a higher instance leaves unit 0 on INSTANCE=0") {
        answer_initial_query(client, json{{"ace_instance_0", json{{"slots", four_slot_array()}}},
                                          {"ace_instance_1", json{{"slots", four_slot_array()}}}});
        b.test_handle_status_update(
            status_notification("ace_instance_1", json{{"status", "ready"}}));
        AceTestAccess::set_seat(b, 2, true);
        CHECK(run_slot_actions(b).front() == "ACE_FEED INSTANCE=0 INDEX=2 LENGTH=50 SPEED=50");
    }
    SECTION("a slotless ace_instance_0 still numbers unit 1 as INSTANCE=1") {
        answer_initial_query(client, json{{"ace_instance_0", json{{"status", "ready"}}},
                                          {"ace_instance_1", json{{"slots", four_slot_array()}}}});
        AceTestAccess::set_seat(b, 6, true);
        CHECK(run_slot_actions(b).front() == "ACE_FEED INSTANCE=1 INDEX=2 LENGTH=50 SPEED=50");
    }
    SECTION("a restart onto a single-hub driver drops INSTANCE=") {
        answer_initial_query(client, json{{"ace_instance_1", json{{"slots", four_slot_array()}}}});
        b.test_on_started();
        answer_initial_query(client, json{{"ace", json{{"slots", four_slot_array()}}}});
        const auto info = b.get_test_system_info();
        CHECK(info.units.size() == 1);
        CHECK(info.total_slots == 4);
        CHECK_FALSE(info.units[0].absent);
        AceTestAccess::set_seat(b, 2, true);
        CHECK(run_slot_actions(b).front() == "ACE_FEED INDEX=2 LENGTH=50 SPEED=50");
    }
}

namespace {
// Every slot-addressed action, each expected to be refused.
void expect_slot_actions_refused(AmsBackendAceTestHelper& b) {
    b.captured_gcodes.clear();
    CHECK_FALSE(b.execute_device_action("ace_manual_feed", {}).success());
    CHECK_FALSE(b.execute_device_action("ace_manual_retract", {}).success());
    CHECK_FALSE(b.execute_device_action("ace_feed_assist_toggle", std::any(true)).success());
    CHECK_FALSE(b.execute_device_action("ace_feed_assist_toggle", std::any(false)).success());
    CHECK(b.captured_gcodes.empty());
}
} // namespace

// A seated tool whose unit has not reported its slots has no slot to
// address: the first unit's slot 0 would feed a second strand into the path
// that tool holds. With nothing seated the path is clear, so a manual feed
// addresses slot 0 on the first unit.
TEST_CASE("ACE slot actions on the ACEPRO driver while no slot is current",
          "[ams][ace][device_actions][kobra]") {
    AmsBackendAceTestHelper b;

    SECTION("nothing loaded: the first unit's slot 0") {
        const std::string surface =
            GENERATE(as<std::string>{}, "ace_instance_0", "rest+ace_manager");
        CAPTURE(surface);
        present_driver_surface(b, surface);
        REQUIRE(b.get_current_slot() == -1);
        b.captured_gcodes.clear();
        REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
        CHECK(b.captured_gcodes ==
              std::vector<std::string>{"ACE_FEED INSTANCE=0 INDEX=0 LENGTH=50 SPEED=50"});
    }
    SECTION("a tool whose unit has not reported is loaded: refused") {
        present_driver_surface(b, "rest+ace_manager");
        b.test_parse_status_response(
            json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", 5}}}});
        REQUIRE(b.get_current_slot() == -1);
        REQUIRE(b.get_test_system_info().current_tool == 5);
        expect_slot_actions_refused(b);
    }
}

TEST_CASE("ACE slot actions keep slot 0 on single-hub drivers with nothing loaded",
          "[ams][ace][device_actions]") {
    const std::string surface = GENERATE(as<std::string>{}, "filament_hub", "ace", "rest");
    CAPTURE(surface);
    AmsBackendAceTestHelper b;
    present_driver_surface(b, surface);
    REQUIRE(b.get_current_slot() == -1);

    b.captured_gcodes.clear();
    REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
    CHECK(b.captured_gcodes == std::vector<std::string>{"ACE_FEED INDEX=0 LENGTH=50 SPEED=50"});
}

namespace {
helix::printer::DeviceAction feed_assist_action(const AmsBackendAceTestHelper& b) {
    for (const auto& action : b.get_device_actions()) {
        if (action.id == "ace_feed_assist_toggle") {
            return action;
        }
    }
    FAIL("no ace_feed_assist_toggle action");
    return {};
}

/// The toggle's value: nullopt when it carries none.
std::optional<bool> feed_assist_shown(const AmsBackendAceTestHelper& b) {
    const auto action = feed_assist_action(b);
    if (const bool* on = std::any_cast<bool>(&action.current_value)) {
        return *on;
    }
    return std::nullopt;
}

void report_feed_assist(AmsBackendAceTestHelper& b, int instance, int local_slot) {
    b.test_handle_status_update(status_notification("ace_instance_" + std::to_string(instance),
                                                    json{{"feed_assist_slot", local_slot}}));
}
} // namespace

// ace_instance_N.feed_assist_slot names the unit-local slot the driver is
// assisting, -1 for none; the toggle is on only when that is the loaded slot.
TEST_CASE("ACE Feed Assist shows the driver's feed_assist_slot for the loaded slot",
          "[ams][ace][device_actions][kobra][1853]") {
    AmsBackendAceTestHelper b;
    b.test_handle_status_update(status_notification(
        "ace_instance_0", json{{"slots", four_slot_array()}, {"feed_assist_slot", -1}}));
    AceTestAccess::set_seat(b, 2, true);

    SECTION("-1 is off") {
        CHECK(feed_assist_shown(b) == false);
        CHECK(feed_assist_action(b).enabled);
    }
    SECTION("the loaded slot is on") {
        report_feed_assist(b, 0, 2);
        CHECK(feed_assist_shown(b) == true);
    }
    SECTION("another slot is off") {
        report_feed_assist(b, 0, 1);
        CHECK(feed_assist_shown(b) == false);
    }
    SECTION("a frame without the field keeps the last report") {
        report_feed_assist(b, 0, 2);
        b.test_handle_status_update(
            status_notification("ace_instance_0", json{{"status", "ready"}}));
        CHECK(feed_assist_shown(b) == true);
        report_feed_assist(b, 0, -1);
        CHECK(feed_assist_shown(b) == false);
    }
    SECTION("the unit holding the loaded slot answers, not unit 0") {
        b.test_handle_status_update(status_notification(
            "ace_instance_1", json{{"slots", four_slot_array()}, {"feed_assist_slot", -1}}));
        AceTestAccess::set_seat(b, 5, true);
        report_feed_assist(b, 0, 1);
        CHECK(feed_assist_shown(b) == false);
        report_feed_assist(b, 1, 1);
        CHECK(feed_assist_shown(b) == true);
    }
}

TEST_CASE("ACE Feed Assist says the loaded slot is unknown when a tool's unit has not reported",
          "[ams][ace][device_actions][kobra][1853]") {
    AmsBackendAceTestHelper b;
    present_driver_surface(b, "rest+ace_manager");
    b.test_parse_status_response(
        json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", 5}}}});
    REQUIRE(b.get_current_slot() == -1);

    const auto action = feed_assist_action(b);
    CHECK_FALSE(action.enabled);
    CHECK(action.disable_reason == "The loaded slot is not known yet");
}

TEST_CASE("ACE Feed Assist carries no value until the driver reports one",
          "[ams][ace][device_actions][1853]") {
    AmsBackendAceTestHelper b;
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", four_slot_array()}}));
    AceTestAccess::set_seat(b, 2, true);
    CHECK_FALSE(feed_assist_shown(b).has_value());
}

// Feed assist pushes the loaded slot's strand toward the head; with nothing
// loaded there is no slot it could mean.
TEST_CASE("ACE Feed Assist is disabled and refused with nothing loaded",
          "[ams][ace][device_actions][1853]") {
    const std::string surface =
        GENERATE(as<std::string>{}, "filament_hub", "ace", "rest", "ace_instance_0");
    CAPTURE(surface);
    AmsBackendAceTestHelper b;
    present_driver_surface(b, surface);
    REQUIRE(b.get_current_slot() == -1);

    const auto action = feed_assist_action(b);
    CHECK_FALSE(action.enabled);
    CHECK_FALSE(action.disable_reason.empty());

    b.captured_gcodes.clear();
    CHECK(b.execute_device_action("ace_feed_assist_toggle", std::any(true)).result ==
          helix::AmsResult::WRONG_STATE);
    CHECK(b.execute_device_action("ace_feed_assist_toggle", std::any(false)).result ==
          helix::AmsResult::WRONG_STATE);
    CHECK(b.captured_gcodes.empty());
}

// The backend refuses on its own, not only behind the offered action's
// enabled flag: a caller that read the list while a slot was loaded can still
// reach execute after the unload.
TEST_CASE("ACE Feed Assist execute refuses with nothing loaded",
          "[ams][ace][device_actions][1853]") {
    const std::string surface =
        GENERATE(as<std::string>{}, "filament_hub", "ace", "rest", "ace_instance_0");
    CAPTURE(surface);
    AmsBackendAceTestHelper b;
    present_driver_surface(b, surface);
    REQUIRE(b.get_current_slot() == -1);

    b.captured_gcodes.clear();
    for (const bool on : {true, false}) {
        CAPTURE(on);
        const auto err = b.do_execute_device_action("ace_feed_assist_toggle", std::any(on));
        CHECK(err.result == helix::AmsResult::WRONG_STATE);
        CHECK(err.technical_msg == "No filament loaded for feed assist");
    }
    CHECK(b.captured_gcodes.empty());
}

// A restart re-reads every unit from the bootstrap answer, so a
// feed_assist_slot from the old session says nothing about the new one.
TEST_CASE_METHOD(LVGLTestFixture, "ACE Feed Assist forgets the driver's report on a restart",
                 "[ams][ace][device_actions][kobra][1853]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper b(&client);
    b.test_on_started();
    answer_initial_query(client, json{{"ace_instance_0", json{{"slots", four_slot_array()},
                                                              {"feed_assist_slot", 2}}}});
    AceTestAccess::set_seat(b, 2, true);
    REQUIRE(feed_assist_shown(b) == true);

    b.test_on_started();
    answer_initial_query(client, json{{"ace_instance_0", json{{"slots", four_slot_array()}}}});
    AceTestAccess::set_seat(b, 2, true);
    CHECK_FALSE(feed_assist_shown(b).has_value());
}

// A slotless ace_instance_N delta (a notify frame that beat the bootstrap
// answer onto a REST rig) says nothing about slots, so it must not move the
// backend onto the object path, where a slot with no published tool refuses a
// load, nor write the unit the REST bridge owns.
TEST_CASE("ACE slotless instance delta leaves a REST rig on the REST path", "[ams][ace][kobra]") {
    AmsBackendAceTestHelper b;
    b.set_running(true);
    present_driver_surface(b, "rest+ace_manager");
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"status", "loading"}, {"temp", 44}}));

    CHECK(b.get_test_system_info().action == AmsAction::IDLE);
    b.captured_gcodes.clear();
    REQUIRE(b.start_drying(50.0f, 60, -1, 0).success());
    CHECK(b.captured_gcodes.back() == "ACE_START_DRYING INSTANCE=0 TEMP=50 DURATION=60");
    b.captured_gcodes.clear();
    REQUIRE(b.load_filament(1).success());
    REQUIRE_FALSE(b.captured_gcodes.empty());
    CHECK(b.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=1");
}

// The REST bridge serves one unit: the instance its /status names in
// instance_index, which it picks from current_index when asked for none. Slot
// and dryer commands address that instance; a dryer command without INSTANCE=
// would dry every unit on the chain.
TEST_CASE("ACE REST bridge commands name the instance its /status serves",
          "[ams][ace][device_actions][kobra]") {
    AmsBackendAceTestHelper b;
    b.set_running(true);
    b.test_parse_slots_response(json{{"slots", four_slot_array()}});

    SECTION("instance 0 by default") {
        b.test_parse_status_response(
            json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", -1}}}});
        b.captured_gcodes.clear();
        REQUIRE(b.start_drying(50.0f, 60, -1, 0).success());
        REQUIRE(b.stop_drying(0).success());
        CHECK(b.captured_gcodes == std::vector<std::string>{
                                       "ACE_START_DRYING INSTANCE=0 TEMP=50 DURATION=60",
                                       "ACE_STOP_DRYING INSTANCE=0",
                                   });
    }
    SECTION("the instance the bridge reports serving") {
        b.test_parse_status_response(json{{"model", "ACE Pro"},
                                          {"instance_index", 1},
                                          {"ace_manager", json{{"current_index", -1}}}});
        b.captured_gcodes.clear();
        REQUIRE(b.start_drying(50.0f, 60, -1, 0).success());
        CHECK(b.captured_gcodes.back() == "ACE_START_DRYING INSTANCE=1 TEMP=50 DURATION=60");
        AceTestAccess::set_seat(b, 2, true);
        CHECK(run_slot_actions(b).front() == "ACE_FEED INSTANCE=1 INDEX=2 LENGTH=50 SPEED=50");
    }
}

// ============================================================================
// Two-unit ACEPRO rig: each ace_instance_N is unit N, so INSTANCE= names the unit
// ============================================================================

TEST_CASE_METHOD(LVGLTestFixture,
                 "ACE slot actions address the seated tool's unit on a two-unit ACEPRO rig",
                 "[ams][ace][device_actions][kobra]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper helper(&client);
    start_two_unit_backend(helper, client, 5);
    REQUIRE(helper.get_test_system_info().current_tool == 5);

    CHECK(run_slot_actions(helper) == std::vector<std::string>{
                                          "ACE_FEED INSTANCE=1 INDEX=1 LENGTH=50 SPEED=50",
                                          "ACE_RETRACT INSTANCE=1 INDEX=1 LENGTH=50 SPEED=50",
                                          "ACE_ENABLE_FEED_ASSIST INSTANCE=1 INDEX=1",
                                          "ACE_DISABLE_FEED_ASSIST INSTANCE=1 INDEX=1",
                                      });
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ACE slot actions address the first unit with no tool loaded on two units",
                 "[ams][ace][device_actions][kobra]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper helper(&client);
    start_two_unit_backend(helper, client, -1);

    helper.captured_gcodes.clear();
    REQUIRE(helper.execute_device_action("ace_manual_feed", {}).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"ACE_FEED INSTANCE=0 INDEX=0 LENGTH=50 SPEED=50"});
}

// Only the ACEPRO driver's per-unit objects state a link; another driver's
// object carrying the same field leaves its unit connected.
TEST_CASE("ACE reads connection_state from the ACEPRO driver only", "[ams][ace]") {
    AmsBackendAceTestHelper helper;
    json payload = make_ace_slot_payload("ready", 0xFF5500, "PLA");
    payload["connection_state"] = "reconnecting";
    AceTestAccess::parse_ace(helper, payload);
    REQUIRE_FALSE(helper.get_test_system_info().units.empty());
    CHECK(helper.get_test_system_info().units[0].connected);
}

// ValgACE names no tool per slot: its slots map none, and a Load stays a load.
TEST_CASE("ACE slots without a driver tool number map no tool", "[ams][ace]") {
    AmsBackendAceTestHelper helper;
    AceTestAccess::parse_ace(helper, make_ace_slot_payload("ready", 0xFF5500, "PLA"));
    CHECK(helper.get_slot_info(0).mapped_tool == -1);
}

// The ACEPRO driver reports a slot's motion state as its status (feeding, unwinding,
// shifting - which an ACE 2 slot under feed assist reports throughout - and
// identifying while the tag is read). The spool is in the slot in all of them.
TEST_CASE("ACE slot in motion keeps its spool", "[ams][ace][slot-status]") {
    for (const char* word : {"feeding", "unwinding", "shifting", "identifying"}) {
        DYNAMIC_SECTION("status " << word) {
            AmsBackendAceTestHelper helper;
            json unit = make_kobra_instance_object();
            unit["slots"][0]["status"] = word;
            AceTestAccess::parse_ace(helper, unit);

            CHECK(helper.get_slot_info(0).status == SlotStatus::AVAILABLE);
            CHECK(helper.get_slot_info(0).material == "PLA");
        }
    }

    SECTION("empty stays empty") {
        AmsBackendAceTestHelper helper;
        json unit = make_kobra_instance_object();
        unit["slots"][0]["status"] = "empty";
        AceTestAccess::parse_ace(helper, unit);

        CHECK(helper.get_slot_info(0).status == SlotStatus::EMPTY);
    }
}

// A community driver publishes no tool numbers: T<n> loads slot n.
TEST_CASE("ACE without driver tool numbers judges tool n on slot n",
          "[ams][ace][filament_mapping][preflight]") {
    helix::test::RegisteredBackend<AmsBackendAce> backend(nullptr, nullptr);
    json payload = make_ace_slot_payload("empty", 0x000000, "");
    payload["slots"].push_back(
        json{{"status", "ready"}, {"color", json::array({255, 0, 0})}, {"type", "PLA"}});
    payload["slots"].push_back(
        json{{"status", "ready"}, {"color", json::array({0, 0, 255})}, {"type", "PLA"}});
    AceTestAccess::parse_ace(*backend, payload);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(backend->get_slot_info(0).is_present());
    REQUIRE(backend->get_slot_info(1).is_present());
    CHECK(backend->firmware_default_routing().head(0) == 0);
    CHECK(backend->firmware_default_routing().head(2) == 2);

    helix::GcodeToolInfo t0{};
    t0.tool_index = 0;
    t0.color_known = false;
    auto& ams = helix::AmsState::instance();
    const auto seed = ams.seed_tool_mappings({t0}, ams.collect_available_slots());
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].mapped_slot == 0);
}

// ============================================================================
// Where an edit is written: the ACEPRO inventory, else the lane record
// ============================================================================

namespace {
json slot_reading(const std::string& material, const std::string& color) {
    return json::array({json{{"status", "ready"}, {"material", material}, {"color", color}},
                        json{{"status", "ready"}}, json{{"status", "ready"}},
                        json{{"status", "ready"}}});
}
} // namespace

TEST_CASE("ACE on the ACEPRO driver writes an edit and a clear to the hub's inventory",
          "[ams][ace][kobra][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PLA", "#FF5500")}}));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0x00FF80;
    edit.nozzle_temp_min = 240;
    edit.nozzle_temp_max = 250;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    CHECK(b.captured_gcodes ==
          std::vector<std::string>{"ACE_SET_SLOT INSTANCE=0 INDEX=0 COLOR=0,255,128 "
                                   "MATERIAL=\"PETG\" TEMP=245"});

    // The hub restates what it was told: the edit is no longer waiting.
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PETG", "#00FF80")}}));
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(b.get_slot_info(0).material == "PETG");

    // Clear Spool as the menu runs it: the cleared edit, then the lane half.
    b.captured_gcodes.clear();
    SlotInfo cleared = b.get_slot_info(0);
    cleared.material.clear();
    cleared.color_rgb = helix::kAmsDefaultSlotColor;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), cleared).success());
    static_cast<helix::AmsBackend&>(b).clear_slot_override(0);
    CHECK(b.captured_gcodes == std::vector<std::string>{"ACE_SET_SLOT INSTANCE=0 INDEX=0 EMPTY=1"});
    b.pending_ack();

    // The command requires a color, so an edit naming none sends the one the
    // inventory holds; an empty entry's black is nobody's color.
    const auto colorless_edit_sends = [&b](const char* held_material, const char* held_color,
                                           const char* material) {
        b.test_handle_status_update(status_notification(
            "ace_instance_0", json{{"slots", slot_reading(held_material, held_color)}}));
        SlotInfo colorless = b.get_slot_info(0);
        colorless.material = material;
        colorless.color_rgb = helix::kAmsDefaultSlotColor;
        colorless.nozzle_temp_min = colorless.nozzle_temp_max = 220;
        b.captured_gcodes.clear();
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), colorless).success());
        b.pending_ack();
        return b.captured_gcodes.at(0);
    };
    CHECK(colorless_edit_sends("", "#000000", "PLA").find(" COLOR=128,128,128 ") !=
          std::string::npos);
    CHECK(colorless_edit_sends("PLA", "#00FF80", "ABS").find(" COLOR=0,255,128 ") !=
          std::string::npos);
}

TEST_CASE("ACE on the ACEPRO driver keeps a write the hub rejects out of the record",
          "[ams][ace][kobra][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PLA", "#FF5500")}}));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0x00FF80;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    REQUIRE(b.pending_error);
    MoonrakerError err;
    err.message = "ACE_SET_SLOT error";
    b.pending_error(err);

    CHECK_FALSE(AceTestAccess::get_override(b, 0).has_value());
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(b.get_slot_info(0).material == "PLA");
}

TEST_CASE("ACE on the ACEPRO driver re-sends the temperature the hub holds",
          "[ams][ace][kobra][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    json slots = slot_reading("PLA", "#FF5500");
    slots[0]["temp"] = 215;
    b.test_handle_status_update(status_notification("ace_instance_0", json{{"slots", slots}}));

    // A colour-only edit keeps the hub's own temperature.
    SlotInfo edit = b.get_slot_info(0);
    edit.color_rgb = 0x00FF80;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    REQUIRE(b.captured_gcodes.size() == 1);
    CHECK(b.captured_gcodes[0].find("TEMP=215") != std::string::npos);
}

TEST_CASE("ACE on the ACEPRO driver shows the hub's colour over a record from another client",
          "[ams][ace][kobra][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    helix::ams::FilamentSlotOverride record;
    record.material = "PETG";
    record.color_rgb = 0x00FF80;
    record.color_set = true;
    AceTestAccess::seed_override(b, 0, record);

    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PLA", "#FF5500")}}));
    CHECK(b.get_slot_info(0).material == "PLA");
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);
}

TEST_CASE("ACE on the ACEPRO driver refuses an edit the inventory cannot hold",
          "[ams][ace][kobra][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PLA", "#FF5500")}}));

    // ACE_SET_SLOT requires a material beside a colour.
    SlotInfo edit = b.get_slot_info(0);
    edit.material.clear();
    edit.color_rgb = 0x00FF80;
    const auto err = b.commit_user_edit(0, b.get_slot_info(0), edit);

    CHECK_FALSE(err.success());
    CHECK(err.user_msg.find("material") != std::string::npos);
    CHECK(b.captured_gcodes.empty());
    CHECK_FALSE(AceTestAccess::get_override(b, 0).has_value());
    CHECK(b.get_slot_info(0).material == "PLA");
}

// The driver saves its inventory through SAVE_VARIABLE, which shuts Klipper
// down on a '%', and Klipper would cut the line at '#', ';' or '*'. Other text,
// UTF-8 included, goes out quoted.
TEST_CASE("ACE on the ACEPRO driver refuses a material name the inventory cannot save",
          "[ams][ace][kobra][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PLA", "#FF5500")}}));
    SlotInfo edit = b.get_slot_info(0);
    edit.color_rgb = 0x00FF80;
    edit.nozzle_temp_min = 240;
    edit.nozzle_temp_max = 250;

    SECTION("a '%' is refused with nothing sent") {
        edit.material = "PETG-CF 15%";
        const auto err = b.commit_user_edit(0, b.get_slot_info(0), edit);
        CHECK_FALSE(err.success());
        CHECK_FALSE(err.user_msg.empty());
        CHECK(b.captured_gcodes.empty());
        CHECK_FALSE(AceTestAccess::get_override(b, 0).has_value());
        CHECK(b.get_slot_info(0).material == "PLA");
    }
    // Older driver releases single-quote the saved inventory unescaped.
    for (const char* material : {"Overture's PLA", "PLA' T='"}) {
        DYNAMIC_SECTION("an apostrophe is refused with nothing sent: " << material) {
            edit.material = material;
            const auto err = b.commit_user_edit(0, b.get_slot_info(0), edit);
            CHECK_FALSE(err.success());
            CHECK_FALSE(err.user_msg.empty());
            CHECK(b.captured_gcodes.empty());
            CHECK(b.get_slot_info(0).material == "PLA");
        }
    }
    SECTION("a control character is refused with nothing sent") {
        edit.material = "PETG\tCF";
        CHECK_FALSE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
        CHECK(b.captured_gcodes.empty());
    }
    for (const char* material : {"PLA #2", "PLA;M112", "PLA*3"}) {
        DYNAMIC_SECTION("a character Klipper would cut the line at is refused: " << material) {
            edit.material = material;
            const auto err = b.commit_user_edit(0, b.get_slot_info(0), edit);
            CHECK_FALSE(err.success());
            CHECK_FALSE(err.user_msg.empty());
            CHECK(b.captured_gcodes.empty());
            CHECK_FALSE(AceTestAccess::get_override(b, 0).has_value());
            CHECK(b.get_slot_info(0).material == "PLA");
        }
    }
    SECTION("a UTF-8 name goes out quoted") {
        edit.material = "PLA+ \xE9\xAB\x98\xE9\x80\x9F (x)"; // "PLA+ 高速 (x)"
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
        CHECK(b.captured_gcodes ==
              std::vector<std::string>{"ACE_SET_SLOT INSTANCE=0 INDEX=0 COLOR=0,255,128 "
                                       "MATERIAL=\"PLA+ \xE9\xAB\x98\xE9\x80\x9F (x)\" "
                                       "TEMP=245"});
    }
}

TEST_CASE("ACE on a driver that stores no edit shows the record over the hub's memory",
          "[ams][ace][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    b.test_handle_status_update(
        status_notification("ace", json{{"slots", slot_reading("PLA", "#FF5500")}}));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = 0x00FF80;
    edit.multi_color_hexes = "#00FF80,#FF0000";
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    CHECK(b.captured_gcodes.empty());

    // The record is what Moonraker holds about the edit; the hub keeps
    // restating its own memory.
    const auto record = AceTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    helix::test::file_override_as_lane_records(b, 0, *record);
    b.test_handle_status_update(
        status_notification("ace", json{{"slots", slot_reading("PLA", "#FF5500")}}));
    CHECK(b.get_slot_info(0).material == "PETG");
    CHECK(b.get_slot_info(0).color_rgb == 0x00FF80u);

    // Cleared, the hub's reading shows again.
    b.clear_slot_override(0);
    CHECK(b.get_slot_info(0).material == "PLA");
    CHECK(b.get_slot_info(0).multi_color_hexes.empty());
    b.test_handle_status_update(
        status_notification("ace", json{{"slots", slot_reading("PLA", "#FF5500")}}));
    CHECK(b.get_slot_info(0).material == "PLA");
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);
}

TEST_CASE("ACE dryer times: the ACE 2 Pro states both in seconds", "[ace]") {
    // A 60-minute cycle five seconds in, as the ACE 2 Pro reports it.
    DryerInfo dryer;
    helix::ace::apply_dryer_state(
        nlohmann::json{
            {"dryer_status", {{"status", "keeping"}, {"duration", 3600}, {"remain_time", 3595}}}},
        dryer);
    CHECK(dryer.duration_min == 60);
    CHECK(dryer.remaining_min == 60);
}

// ACE has no command that stops a running ACE_CHANGE_TOOL.

TEST_CASE("An idle ACE cancel sends nothing", "[ams][ace][cancel][idle_cancel]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(2));
    const auto before = helper.get_test_system_info();
    REQUIRE(before.action == AmsAction::IDLE);

    CHECK(helper.cancel().success());
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(helper.captured_gcodes.empty());
    const auto after = helper.get_test_system_info();
    CHECK(after.action == AmsAction::IDLE);
    CHECK(after.current_slot == before.current_slot);
    CHECK(after.filament_loaded == before.filament_loaded);
}

TEST_CASE("An ACE cancel during a load sends nothing and leaves it running",
          "[ams][ace][cancel][idle_cancel]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_kobra_instance_object());
    AceTestAccess::parse_ace(helper, make_kobra_manager_object(-1));
    REQUIRE(helper.load_filament(2).success());
    REQUIRE(helper.get_test_system_info().action == AmsAction::LOADING);
    helper.captured_gcodes.clear();

    CHECK_FALSE(helper.can_cancel_operation());
    CHECK(helper.cancel().result == AmsResult::BUSY);
    CHECK(helper.captured_gcodes.empty());
    CHECK(helper.get_test_system_info().action == AmsAction::LOADING);
}

TEST_CASE("ACE reset and recover are unavailable on native GoKlipper",
          "[ams][ace][reset_availability]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helix::PrinterDiscovery hw;

    SECTION("filament_hub: neither command exists, nothing is sent") {
        hw.parse_objects(nlohmann::json::array({"configfile", "filament_hub"}));
        helper.set_discovery(hw);
        CHECK_FALSE(helper.reset_available());
        CHECK_FALSE(helper.recover_available());
        CHECK(helper.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.recover().result == AmsResult::NOT_SUPPORTED);
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a community ace object keeps both") {
        hw.parse_objects(nlohmann::json::array({"configfile", "ace"}));
        helper.set_discovery(hw);
        CHECK(helper.reset_available());
        CHECK(helper.recover_available());
        REQUIRE(helper.reset().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_RESET"});
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "ACE lane records survive ACEPRO's lane sync and its switch",
                 "[ams][ace][filament_slot_override]") {
    MockPrinter printer;
    std::optional<helix::test::RegisteredBackend<AmsBackendAceTestHelper>> ace;
    const auto poll = [&] {
        AceTestAccess::poll_lane_records(**ace);
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    };
    const auto record = [&](bool shared, int lane) {
        return printer.client.mock_db_get(shared ? "lane_data" : AmsBackendAce::kOverrideNamespace,
                                          "lane" + std::to_string(lane));
    };
    // No bridge: the hub's slots arrive before the records, and never again.
    printer.api.rest_mock().mock_set_get_response("/server/ace/status", RestResponse{});
    printer.api.rest_mock().mock_set_get_response("/server/ace/slots", RestResponse{});
    std::vector<const char*> tags; // read off slot 0 before the records open
    const auto start = [&] {
        ace.reset();
        ace.emplace(&printer.api, &printer.client);
        (*ace)->set_discovery(discovery_with({"ace", "ace_instance_0"}));
        (*ace)->set_running(true);
        AceTestAccess::start_load(**ace);
        (*ace)->test_parse_status_response(make_kobra_rest_status_result());
        json frame = make_kobra_instance_object();
        AceTestAccess::parse_ace(**ace, frame);
        AceTestAccess::set_seat(**ace, 0, true);
        CHECK_FALSE((*ace)->lane_records_ready());
        for (const char* tag : tags) {
            frame["slots"][0].update(
                {{"status", *tag ? "ready" : "empty"}, {"material", tag}, {"rfid", *tag != 0}});
            AceTestAccess::parse_ace(**ace, frame);
        }
        poll();
    };
    const auto restart_klipper = [&](bool sync) {
        printer.client.set_config_settings_section("ace", {{"moonraker_lane_sync_enabled", sync}});
        (*ace)->on_klippy_ready();
        poll();
    };
    const auto acepro_syncs = [&] {
        printer.client.mock_db_set("lane_data", "lane1",
                                   {{"lane", "0"}, {"material", "PLA"}, {"color", "#010203"}});
        printer.client.mock_db_set("lane_data", "lane2", nullptr);
        printer.client.mock_db_set("lane_data", "lane5", nullptr);
    };
    const auto ours = [&](int lane, int spool, const char* saved = "") {
        helix::ams::FilamentSlotOverride o;
        o.spoolman_id = spool;
        o.external_mirror = lane == 5;
        json wire = helix::ams::to_lane_data_record(lane - 1, o);
        wire["scan_time"] = saved;
        printer.client.mock_db_set("lane_data", "lane" + std::to_string(lane), wire);
    };
    ours(1, 7), ours(2, 8), ours(4, 10), ours(5, 9);
    // The config unread, then a write refused: nothing opens, the next start moves all.
    printer.client.mock_db_set("helix-screen", "ace_lane_records", "moving");
    for (const char* method : {"printer.objects.query", "server.database.post_item"}) {
        printer.client.fail_next(method);
        start();
        CHECK_FALSE((*ace)->lane_records_ready());
    }
    start();
    CHECK(printer.client.mock_db_get("helix-screen", "ace_lane_records") ==
          "helix-screen-ace-overrides");
    CHECK(record(false, 1)["spool_id"] == 7);
    CHECK(record(false, 1)["material"].is_null());
    CHECK((*ace)->get_slot_info(0).spoolman_id == 7);
    CHECK((*ace)->get_slot_info(0).status == SlotStatus::LOADED);
    // Moved once: a record cleared since does not come back from lane_data.
    (*ace)->clear_slot_override(1);
    acepro_syncs();
    start();
    CHECK(record(false, 2).is_null());
    CHECK((*ace)->bypass_record()->spoolman_id == 9);
    // Off: back in lane_data, with the type ACEPRO last wrote. A newer record there stands.
    ours(4, 12, "2999-01-01T00:00:00Z");
    printer.client.fail_next("server.database.delete_item");
    restart_klipper(false);
    CHECK(record(true, 4)["spool_id"] == 12);
    CHECK(record(true, 1)["spool_id"] == 7);
    CHECK(record(true, 1)["material"] == "PLA");
    CHECK(record(true, 5)["spool_id"] == 9);
    // The next start deletes the private copy whose delete failed.
    start();
    CHECK(record(false, 1).is_null());
    // Swapped before they open: the old spool's record goes, the same spool's stays.
    for (const bool same : {true, false}) {
        tags = {"PLA", "", "PETG", "", same ? "PLA" : "PETG"};
        start();
        CHECK((record(true, 1)["spool_id"] == 7) == same);
    }
    tags.clear();
    // On again: ACEPRO writes over an edit made meanwhile, and what was cleared stays so.
    ours(1, 11);
    printer.client.mock_db_set("lane_data", "lane5", nullptr);
    (*ace)->clear_slot_override(3);
    poll();
    (*ace)->on_klippy_not_ready();
    acepro_syncs();
    poll();
    restart_klipper(true);
    CHECK(record(false, 1)["spool_id"] == 11);
    CHECK(record(false, 4).is_null());
    CHECK(record(false, 5).is_null());
    // Off after a move that was cut short: the private copy may be the only one.
    printer.client.mock_db_set("helix-screen", "ace_lane_records", "moving");
    printer.client.fail_next("server.database.delete_item");
    restart_klipper(false);
    CHECK(record(true, 1)["spool_id"] == 11);
    // On again in one session: the copy that delete left does not bring the spool back.
    CHECK(record(false, 1)["spool_id"] == 11);
    (*ace)->clear_slot_override(0);
    restart_klipper(true);
    CHECK(record(false, 1).is_null());

    // Another material from the hub than the record's asks whether it is the same spool.
    std::vector<uint32_t> asked; // each notice's duration
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string&, uint32_t ms) {
        if (severity == ToastSeverity::INFO) {
            asked.push_back(ms);
        }
    });
    helix::ui::reset_insert_offers_for_test();
    helix::ams::FilamentSlotOverride linked;
    linked.spoolman_id = 11;
    linked.brand = "Acme";
    printer.client.mock_db_set(AmsBackendAce::kOverrideNamespace, "lane1",
                               helix::ams::to_lane_data_record(0, linked));
    json hub = make_kobra_instance_object();
    const auto reads = [&](const char* material, bool rfid = false) {
        hub["slots"][0].update({{"status", "ready"}, {"material", material}, {"rfid", rfid}});
        AceTestAccess::parse_ace(**ace, hub);
        poll();
    };
    const auto again = [&](const char* material) {
        start();
        helix::ui::reset_insert_offers_for_test();
        asked.clear();
        reads(material);
    };
    const auto described = [&] { return record(false, 1).value("helix_fingerprint", ""); };
    start();
    reads("PLA");
    CHECK(described() == "PLA");
    // A refused save of the hub's material is sent once, not again at each read.
    printer.client.mock_db_set(AmsBackendAce::kOverrideNamespace, "lane1",
                               helix::ams::to_lane_data_record(0, linked));
    const int writes = printer.client.call_count("server.database.post_item");
    printer.client.fail_next("server.database.post_item");
    reads("PETG");
    CHECK(printer.client.call_count("server.database.post_item") == writes + 1);
    start();
    reads("PLA");
    asked.clear();
    reads("PLA+"); // a plain name beside its own rating
    CHECK(asked.empty());
    reads("PETG");
    reads("PETG");
    CHECK(asked == std::vector<uint32_t>{0}); // once, and it stays up
    // A save that names no other spool answers nothing, so a restart asks again.
    helix::test::edit_slot_as_user(**ace, 0, (*ace)->get_slot_info(0));
    (*ace)->pending_ack();
    again("PETG");
    CHECK(asked.size() == 1);
    helix::ui::last_shown_toast_closed_cb()(nullptr); // slot 0: same spool
    poll();
    CHECK(described() == "PETG");
    again("PETG");
    CHECK(asked.empty());
    // A second change at once, and Clear drops our record alone.
    reads("ABS");
    reads("ASA"); // another polymer of one compatibility group
    CHECK(asked.size() == 2);
    (*ace)->captured_gcodes.clear();
    REQUIRE(helix::ui::fire_last_toast_action());
    poll();
    CHECK(record(false, 1).is_null());
    CHECK((*ace)->captured_gcodes.empty());
    CHECK((*ace)->get_slot_info(0).material == "ASA");
    CHECK((*ace)->get_slot_info(0).spoolman_id == 0);

    // A tag read over our edit puts its own material back, which is no news.
    reads("ABS", true);
    SlotInfo edit = (*ace)->get_slot_info(0);
    edit.material = "ASA";
    edit.spoolman_id = 12;
    edit.nozzle_temp_min = edit.nozzle_temp_max = 250;
    asked.clear();
    helix::test::edit_slot_as_user(**ace, 0, edit);
    reads("ABS", true); // not answered yet
    (*ace)->pending_ack();
    poll();
    reads("ASA");
    reads("ABS", true);
    // Nor is what the hub says while another edit of ours is on its way to it.
    edit.material = "TPU";
    helix::test::edit_slot_as_user(**ace, 0, edit);
    reads("PETG");
    CHECK(asked.empty());
    // The quiet time holds for one material, on a slot that looks the same.
    for (const char* material : {"PC", "PC", "TPU"}) {
        helix::ui::offer_clear_after_unverified_insert(0, material);
    }
    CHECK(asked.size() == 2);
    helix::ui::set_test_toast_hook(nullptr);
}
