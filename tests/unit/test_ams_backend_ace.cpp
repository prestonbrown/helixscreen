// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_detail.h"
#include "ui_test_utils.h"

#include "../test_helpers/mock_printer.h"
#include "../test_helpers/toast_log.h"
#include "../test_helpers/update_queue_test_access.h"
#include "ams_backend_ace.h"
#include "ams_bypass_policy.h"
#include "ams_state.h"
#include "ams_types.h"
#include "config.h"
#include "core/update_queue.h"
#include "fake_moonraker_client.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_translation.h"
#include "lvgl_ui_test_fixture.h"
#include "macro_choice.h"
#include "moonraker_api_mock.h"
#include "moonraker_types.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "rest_response.h"
#include "settings_manager.h"
#include "test_helpers/ace_backend_test_helper.h"
#include "test_helpers/ace_test_access.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <any>
#include <json.hpp> // nlohmann/json from libhv
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AceTestAccess;
using helix::AmsAction;
using helix::AmsBackend;
using helix::AmsBackendAce;
using helix::PathSegment;
using helix::SlotInfo;
using helix::SlotStatus;

using json = nlohmann::json;
using namespace ace_fixtures;

namespace {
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
json make_acepro_rest_status_result() {
    json result = make_acepro_instance_object();
    result["instance_index"] = 0;
    result["instances"] = json::array({make_acepro_instance_object()});
    result["ace_manager"] = make_acepro_manager_object(2);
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

namespace {
helix::PrinterDiscovery discovery_with(const std::vector<std::string>& objects) {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json(objects));
    return hw;
}

const helix::BypassMacros kAceBypass{helix::ace::kBypassOnMacro, helix::ace::kBypassOffMacro};
} // namespace

namespace {
void notify_ace(AmsBackendAceTestHelper& helper, const json& ace_delta) {
    json frame = json::object();
    frame["ace"] = ace_delta;
    helper.test_handle_status_update({{"params", json::array({frame, 4242.0})}});
}
} // namespace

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
        AceTestAccess::parse_ace(*this, make_acepro_instance_object());
    }
    ~AceLiveAckHelper() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};
} // namespace

namespace {
json acepro_manager_with_endless(bool on, const char* mode) {
    json mgr = make_acepro_manager_object(-1);
    mgr["endless_spool_enabled"] = on;
    mgr["endless_spool_match_mode"] = mode;
    return mgr;
}

// Slots: 0 green PLA, 1 white PETG, 2 red PETG, 3 white PLA, all ready.
void seed_endless(AmsBackendAceTestHelper& helper, bool on, const char* mode) {
    helper.set_running(true);
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    AceTestAccess::parse_ace(helper, acepro_manager_with_endless(on, mode));
}

std::vector<std::vector<int>> endless_groups(const AmsBackendAceTestHelper& helper) {
    std::vector<std::vector<int>> out;
    for (const auto& g : helper.get_endless_spool_config().groups) {
        out.push_back(g.members);
    }
    return out;
}
} // namespace

namespace {

json kobra_instance_with_park_states(const std::vector<std::optional<std::string>>& states) {
    json instance = make_acepro_instance_object();
    for (size_t i = 0; i < states.size(); ++i) {
        if (states[i]) {
            instance["slots"][i]["park_state"] = *states[i];
        }
    }
    return instance;
}

json kobra_idle_manager() {
    json mgr = make_acepro_manager_object(-1);
    mgr["rdm_sensor"] = false;
    mgr["toolhead_sensor"] = false;
    return mgr;
}

} // namespace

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

namespace {

/// A notify_status_update envelope carrying one ACE object under @p key
/// ("filament_hub" for native GoKlipper, "ace" for community ValgACE).
json ace_frame(const std::string& key, const json& ace_obj) {
    json notification;
    notification["params"] = json::array({json{{key, ace_obj}}, 0.0});
    return notification;
}

json native_slot(int index, const std::string& status) {
    return json{{"index", index},
                {"status", status},
                {"sku", ""},
                {"type", "PLA"},
                {"color", json::array({255, 0, 0})}};
}

/// Native Anycubic GoKlipper `filament_hub`: per-slot vocabulary is
/// empty/ready/preload/running/runout, and `current_filament` ("<unit>-<local>")
/// is the only field that names the seated slot.
json native_hub(const std::string& current_filament) {
    return json{
        {"model", "ACE Pro"},
        {"firmware", "1.0.0"},
        {"status", "ready"},
        {"slots", json::array({native_slot(0, "empty"), native_slot(1, "ready"),
                               native_slot(2, "ready"), native_slot(3, "empty")})},
        {"current_filament", current_filament},
    };
}

json valgace_slot(const std::string& status) {
    return json{{"status", status}, {"type", "PLA"}, {"color", json::array({0, 255, 0})}};
}

/// Community ValgACE `ace`: no top-level seated field at all — the per-slot
/// "loaded" string is the only seated signal it publishes.
json valgace(const std::vector<std::string>& statuses) {
    json slots = json::array();
    for (const auto& s : statuses) {
        slots.push_back(valgace_slot(s));
    }
    return json{{"model", "ACE Pro"}, {"firmware", "valg"}, {"status", "ready"}, {"slots", slots}};
}

} // namespace

namespace {
json slot_reading(const std::string& material, const std::string& color) {
    return json::array({json{{"status", "ready"}, {"material", material}, {"color", color}},
                        json{{"status", "ready"}}, json{{"status", "ready"}},
                        json{{"status", "ready"}}});
}
} // namespace

namespace {
/// The ACEPRO unit and an idle manager, through the frame path so the unit's
/// later frames reach its status.
void boot_acepro(AmsBackendAceTestHelper& helper) {
    json idle = make_acepro_manager_object(-1);
    idle["rdm_sensor"] = false;
    idle["toolhead_sensor"] = false;
    json frame = json::object();
    frame["ace_instance_0"] = make_acepro_instance_object();
    frame["ace"] = idle;
    helper.test_handle_status_update({{"params", json::array({frame, 4241.0})}});
}
} // namespace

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

// `ace_pro_enabled` gates the whole ACE path: off is what bypass means on this
// hardware, for rigs that run a fifth spool by hand (#1677).
TEST_CASE("ACE bypass follows the driver's master switch", "[ams][ace][bypass][1677]") {
    json disabled = make_acepro_manager_object(-1);
    disabled["ace_pro_enabled"] = false;
    const json unit = make_acepro_instance_object();
    struct Row {
        const char* name;
        json unit;
        json manager; // null = the hub publishes no switch
        bool macros;
        bool supports;
        bool active;
        bool can_engage;
    };
    const Row rows[] = {
        {"no master switch", make_ace_slot_payload("ready", 0xFF5500, "PLA"), json(), true, false,
         false, false},
        // The switch exists, but nothing safe is configured to throw it.
        {"no macros", unit, make_acepro_manager_object(-1), false, false, false, false},
        {"switch on", unit, make_acepro_manager_object(-1), true, true, false, true},
        {"switch off", unit, disabled, true, true, true, false},
        // A seated tool refuses rather than report a success the macro rejects.
        {"seated tool", unit, make_acepro_manager_object(2), true, true, false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsBackendAceTestHelper helper;
        helper.set_running(true);
        if (row.macros) {
            helper.set_bypass_macros(helix::BypassMacros{"ACE_BYPASS_ON", "ACE_BYPASS_OFF"});
        }
        AceTestAccess::parse_ace(helper, row.unit);
        if (!row.manager.is_null()) {
            AceTestAccess::parse_ace(helper, row.manager);
        }
        CHECK(helper.get_test_system_info().supports_bypass == row.supports);
        CHECK(helper.is_bypass_active() == row.active);
        if (row.active) {
            continue;
        }
        const auto err = helper.enable_bypass();
        if (row.can_engage) {
            REQUIRE(err.success());
            REQUIRE(helper.disable_bypass().success());
            CHECK(helper.captured_gcodes ==
                  std::vector<std::string>{"ACE_BYPASS_ON", "ACE_BYPASS_OFF"});
        } else {
            CHECK(err.result == helix::AmsResult::WRONG_STATE);
            CHECK(helper.captured_gcodes.empty());
        }
    }
}

TEST_CASE("Bypass macros resolve from discovery", "[ams][ace][bypass][macro_choice][1677]") {
    const std::vector<std::string> both{"configfile", "ace", "gcode_macro ACE_BYPASS_ON",
                                        "gcode_macro ACE_BYPASS_OFF"};
    const std::vector<std::string> bare{"configfile", "ace"};
    struct Row {
        const char* name;
        std::vector<std::string> objects;
        helix::BypassMacros conventional;
        const char* on_choice;
        const char* off_choice;
        const char* on;
        const char* off;
    };
    const Row rows[] = {
        {"both conventional macros", both, kAceBypass, "auto", "auto", "ACE_BYPASS_ON",
         "ACE_BYPASS_OFF"},
        {"neither", bare, kAceBypass, "auto", "auto", "", ""},
        // One half cannot round-trip, so neither is offered.
        {"only one half",
         {"configfile", "ace", "gcode_macro ACE_BYPASS_ON"},
         kAceBypass,
         "auto",
         "auto",
         "",
         ""},
        {"explicit choice discovery has not seen", bare, kAceBypass, "MY_BYPASS_ON",
         "MY_BYPASS_OFF", "MY_BYPASS_ON", "MY_BYPASS_OFF"},
        {"the caller's names, not ACE's",
         {"configfile", "gcode_macro ACE_BYPASS_ON", "gcode_macro ACE_BYPASS_OFF",
          "gcode_macro PATH_BYPASS_ON", "gcode_macro PATH_BYPASS_OFF"},
         {"PATH_BYPASS_ON", "PATH_BYPASS_OFF"},
         "auto",
         "auto",
         "PATH_BYPASS_ON",
         "PATH_BYPASS_OFF"},
        {"a choice on one half still needs the other", bare, kAceBypass, "MY_BYPASS_ON", "auto", "",
         ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto macros = helix::resolve_bypass_macros(
            discovery_with(row.objects), row.conventional, row.on_choice, row.off_choice);
        CHECK(macros.on == row.on);
        CHECK(macros.off == row.off);
    }
    auto hw = discovery_with({"configfile", "ace", "gcode_macro MY_BYPASS_ON",
                              "gcode_macro ACE_BYPASS_OFF", "gcode_macro PRINT_START"});
    CHECK(helix::bypass_macro_options(hw) ==
          std::vector<std::string>{"auto", "ACE_BYPASS_OFF", "MY_BYPASS_ON"});
    CHECK(helix::bypass_macro_options(discovery_with(bare)).empty());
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
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    AceTestAccess::parse_ace(helper, make_acepro_manager_object(-1));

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
    REQUIRE_FALSE(helper.captured_gcodes.empty());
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
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    AceTestAccess::parse_ace(helper, make_acepro_manager_object(-1));

    REQUIRE(helper.enable_bypass().success());
    REQUIRE_FALSE(helper.captured_gcodes.empty());
    CHECK(helper.captured_gcodes.back() == (overridden ? "MY_BYPASS_ON" : "ACE_BYPASS_ON"));
    REQUIRE(helper.disable_bypass().success());
    CHECK(helper.captured_gcodes.back() == (overridden ? "MY_BYPASS_OFF" : "ACE_BYPASS_OFF"));

    settings.set_ace_bypass_on_macro("auto");
    settings.set_ace_bypass_off_macro("auto");
}

TEST_CASE("ACE applies the REST frames to its slots and path", "[ams][ace][parse][segment]") {
    AmsBackendAceTestHelper helper;
    const auto invalid = [&helper](int index) {
        CAPTURE(index);
        CHECK(helper.get_slot_info(index).slot_index == -1);
        CHECK(helper.get_slot_info(index).global_index == -1);
    };
    invalid(0); // nothing parsed yet
    invalid(-1);

    const json info_frame{{"model", "ACE Pro"}, {"version", "1.2.3"}, {"slot_count", 4}};
    helper.test_parse_info_response(info_frame);
    auto info = helper.get_test_system_info();
    CHECK(info.type_name == "ACE");
    CHECK(info.version == "1.2.3");
    CHECK(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].name == "ACE Pro");
    REQUIRE(info.units[0].slots.size() == 4);
    CHECK(helper.get_slot_info(0).global_index == 0);
    invalid(10);
    invalid(-5);

    helper.test_parse_status_response(json{{"loaded_slot", -1}});
    CHECK(helper.get_test_system_info().current_slot == -1);
    CHECK_FALSE(helper.get_test_system_info().filament_loaded);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);

    // A repeated /info keeps the slots it already knows.
    helper.test_parse_slots_response(json{
        {"slots",
         {{{"index", 0}, {"color", "#FF0000"}, {"material", "PLA"}, {"status", "available"}}}}});
    helper.test_parse_info_response(info_frame);
    CHECK(helper.get_slot_info(0).status == SlotStatus::AVAILABLE);
    CHECK(helper.get_slot_info(1).status == SlotStatus::UNKNOWN);

    // "loaded" reads AVAILABLE; LOADED is for filament in the extruder path.
    REQUIRE(helper.test_parse_slots_response(
        json{{"slots",
              {{{"index", 0}, {"color", "#FF0000"}, {"material", "PLA"}, {"status", "available"}},
               {{"index", 1}, {"color", "#00FF00"}, {"material", "PETG"}, {"status", "empty"}},
               {{"index", 2}, {"color", "#0000FF"}, {"material", "ABS"}, {"status", "loaded"}},
               {{"index", 3}, {"color", "#FFFFFF"}, {"material", ""}, {"status", "unknown"}}}}}));
    CHECK(helper.get_slot_info(0).color_rgb == 0xFF0000);
    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_slot_info(0).status == SlotStatus::AVAILABLE);
    CHECK(helper.get_slot_info(1).status == SlotStatus::EMPTY);
    CHECK(helper.get_slot_info(2).status == SlotStatus::AVAILABLE);

    REQUIRE(helper.test_parse_status_response(json{{"loaded_slot", 2}, {"action", "idle"}}));
    info = helper.get_test_system_info();
    CHECK(info.current_slot == 2);
    CHECK(info.current_tool == 2); // 1:1 mapping
    CHECK(info.filament_loaded);
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);

    helper.test_parse_status_response(
        json{{"dryer", {{"active", true}, {"remaining_minutes", 180}}}});
    CHECK(helper.get_test_dryer_info().active);
    CHECK(helper.get_test_dryer_info().remaining_min == 180);

    helper.test_parse_status_response(json{{"action", "error"}});
    CHECK(helper.infer_error_segment() == PathSegment::HUB);
}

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

// An unloaded strand is retracted to a parking position short of the hub, and
// the manager publishes both path sensors (#1678).
TEST_CASE("ACE filament path follows the driver's sensors", "[ams][ace][segment][1678]") {
    struct Row {
        const char* name;
        int current;
        bool hub;
        bool toolhead;
        int target; // -1 = not stated
        PathSegment segment;
    };
    const Row rows[] = {
        {"neither sensor", -1, false, false, -1, PathSegment::NONE},
        {"hub sensor only", -1, true, false, 2, PathSegment::OUTPUT},
        {"toolhead, nothing seated", -1, true, true, 2, PathSegment::TOOLHEAD},
        {"a seated tool outranks the sensors", 2, true, true, -1, PathSegment::NOZZLE},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsBackendAceTestHelper helper;
        helper.set_running(true);
        AceTestAccess::parse_ace(helper, make_acepro_instance_object());
        json mgr = make_acepro_manager_object(row.current);
        mgr["rdm_sensor"] = row.hub;
        mgr["toolhead_sensor"] = row.toolhead;
        if (row.target >= 0) {
            mgr["target_index"] = row.target;
        }
        AceTestAccess::parse_ace(helper, mgr);
        CHECK(helper.get_filament_segment() == row.segment);
        // The sensors reach the unit, for the path to draw.
        const auto info = helper.get_test_system_info();
        REQUIRE_FALSE(info.units.empty());
        CHECK(info.units[0].has_hub_sensor);
        CHECK(info.units[0].hub_sensor_triggered == row.hub);
        CHECK(info.units[0].has_toolhead_sensor);
    }
}

TEST_CASE("ACE driver-started toolchange shows its target lane before it seats",
          "[ams][ace][segment][klipper_restart_expiry][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    boot_acepro(helper);
    REQUIRE(helper.get_test_system_info().action == AmsAction::IDLE);
    REQUIRE(helper.get_test_system_info().pending_target_slot == -1);
    const auto loading = [&helper](PathSegment segment) {
        const auto info = helper.get_test_system_info();
        CHECK(info.pending_target_slot == 0);
        CHECK(info.action == AmsAction::LOADING);
        CHECK(info.path_active_slot() == 0);
        CHECK(helper.get_filament_segment() == segment);
    };

    notify_ace(helper, {{"current_index", -1}, {"target_index", 0}});
    loading(PathSegment::NONE);
    notify_ace(helper, {{"rdm_sensor", true}}); // target_index not restated
    loading(PathSegment::OUTPUT);
    // The unit's status restated as "ready" mid-change does not end it.
    helper.test_handle_status_update(
        status_notification("ace_instance_0", json{{"status", "ready"}}));
    loading(PathSegment::OUTPUT);
    notify_ace(helper, {{"toolhead_sensor", true}});
    loading(PathSegment::TOOLHEAD);

    notify_ace(helper, {{"current_index", 0}, {"target_index", -1}});
    auto info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == -1);
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.current_slot == 0);
    CHECK(info.path_active_slot() == 0);
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);

    // A Klipper restart forgets a change in progress, and a delta that does not
    // restate target_index must not raise it again.
    notify_ace(helper, {{"current_index", -1}, {"target_index", 0}});
    helper.on_klipper_restarted();
    info = helper.get_test_system_info();
    CHECK(info.action == AmsAction::IDLE);
    CHECK(info.pending_target_slot == -1);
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
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    json seated = make_acepro_manager_object(0);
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
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    json seated = make_acepro_manager_object(0);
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
    REQUIRE_FALSE(info.units.empty());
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
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    json latched = make_acepro_manager_object(3);
    latched["target_index"] = 3;
    AceTestAccess::parse_ace(helper, latched); // cur3 tgt3 rdm1 th1

    for (int frame = 0; frame < 3; ++frame) {
        notify_ace(helper, {{"rdm_sensor", true}, {"toolhead_sensor", true}});
        const auto info = helper.get_test_system_info();
        CHECK(info.filament_loaded);
        CHECK(info.action == AmsAction::IDLE);
        REQUIRE_FALSE(info.units.empty());
        CHECK(info.units[0].slots[3].status == SlotStatus::LOADED);
        CHECK(helper.slot_is_actively_loaded(3));
        CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
        CHECK(helper.get_slot_filament_segment(3) == PathSegment::NOZZLE);
    }
}

TEST_CASE("ACE REST bridge reads target_index and the path sensors from ace_manager",
          "[ams][ace][1678]") {
    AmsBackendAceTestHelper helper;
    json slots = json::array();
    for (int i = 0; i < 4; ++i) {
        slots.push_back(json{{"index", i}, {"status", "ready"}});
    }
    helper.test_parse_slots_response({{"slots", slots}});
    json status = make_acepro_rest_status_result();
    status["ace_manager"] = make_acepro_manager_object(-1);
    status["ace_manager"]["target_index"] = 1;
    CHECK(helper.test_parse_status_response(status));
    auto info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == 1);
    CHECK(info.action == AmsAction::LOADING);

    status["ace_manager"] = make_acepro_manager_object(1);
    CHECK(helper.test_parse_status_response(status));
    info = helper.get_test_system_info();
    CHECK(info.pending_target_slot == -1);
    CHECK(info.action == AmsAction::IDLE);

    status["ace_manager"] = make_acepro_manager_object(3);
    REQUIRE(helper.test_parse_status_response(status));
    REQUIRE(helper.get_test_system_info().filament_loaded);

    // A seat with an empty path is not loaded.
    status["ace_manager"]["rdm_sensor"] = false;
    status["ace_manager"]["toolhead_sensor"] = false;
    CHECK(helper.test_parse_status_response(status));
    info = helper.get_test_system_info();
    CHECK(info.current_slot == 3);
    CHECK_FALSE(info.filament_loaded);
    CHECK(helper.get_filament_segment() == PathSegment::NONE);
}

TEST_CASE("ACE driver signals leave an op sent from the screen and an error alone",
          "[ams][ace][1678]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    boot_acepro(helper);
    const auto action = [&helper] { return helper.get_test_system_info().action; };

    SECTION("an error is not overwritten by LOADING") {
        helper.set_test_action(AmsAction::ERROR);
        notify_ace(helper, {{"target_index", 1}});
        CHECK(action() == AmsAction::ERROR);
        notify_ace(helper, {{"target_index", -1}});
        CHECK(action() == AmsAction::ERROR);
    }
    SECTION("a load waits for its ack, not for target_index to clear") {
        REQUIRE(helper.load_filament(2).success());
        REQUIRE(helper.pending_ack != nullptr);
        notify_ace(helper, {{"target_index", 2}});
        CHECK(helper.get_test_system_info().pending_target_slot == 2);
        notify_ace(helper, {{"current_index", 2}, {"target_index", -1}});
        CHECK(action() == AmsAction::LOADING);
        helper.pending_ack();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(action() == AmsAction::IDLE);
    }
    SECTION("an unload stays UNLOADING through a unit's ready frame") {
        REQUIRE(helper.unload_filament(0).success());
        REQUIRE(helper.pending_ack != nullptr);
        REQUIRE(action() == AmsAction::UNLOADING);
        // The unit reads "ready" while ACE_CHANGE_TOOL TOOL=-1 still runs.
        helper.test_handle_status_update(
            status_notification("ace_instance_0", json{{"status", "ready"}}));
        CHECK(action() == AmsAction::UNLOADING);
        helper.pending_ack();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(action() == AmsAction::IDLE);
    }
    SECTION("a cancelled load leaves a later driver toolchange to end IDLE") {
        REQUIRE(helper.load_filament(2).success());
        REQUIRE(helper.cancel().success());
        REQUIRE(action() == AmsAction::IDLE);
        notify_ace(helper, {{"target_index", 1}});
        REQUIRE(action() == AmsAction::LOADING);
        notify_ace(helper, {{"current_index", 1}, {"target_index", -1}});
        CHECK(action() == AmsAction::IDLE);
    }
}

// A dispatch that never goes out still has to unwind the optimistic action the
// op set before it, or is_busy() refuses every later op (#1720).
TEST_CASE("ACE refuses ops without an API and unwinds a refused send", "[ams][ace][1720]") {
    AmsBackendAceTestHelper bare;
    CHECK_FALSE(bare.load_filament(0).success());
    CHECK_FALSE(bare.unload_active_filament().success());
    CHECK_FALSE(bare.start_drying(45.0f, 240).success());

    AmsBackendAceTestHelper helper;
    helper.set_running(true);
    helper.dispatch_via_base = true;
    // The active-head sentinel: this helper has no slots, and a slot index would
    // be refused before the dispatch.
    REQUIRE_FALSE(helper.unload_active_filament().success());
    REQUIRE(helper.captured_gcodes.empty());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helper.get_test_system_info().action == AmsAction::IDLE);

    // With no on_error to hand the refusal to, no backend state is touched:
    // callers may send while holding the backend's mutex.
    helper.set_test_action(AmsAction::LOADING);
    CHECK_FALSE(helper.execute_gcode("ACE_TEST", nullptr, nullptr, false).success());
    CHECK(helper.get_test_system_info().action == AmsAction::LOADING);
}

// The ack is not proof of a load: the ACEPRO driver answers a toolchange it will
// not perform with respond_info and no error, and no frame follows (#1676).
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
    SECTION("a cancel before the queued ack runs wins") {
        REQUIRE(helper.load_filament(2).success());
        REQUIRE(helper.cancel().success());
        helix::ui::UpdateQueue::instance().drain_until_empty();
        CHECK(helper.get_test_system_info().current_slot != 2);
    }
}

TEST_CASE("ACE load does not seat a slot the driver never moved to", "[ams][ace][1676]") {
    AmsBackendAceTestHelper helper;
    helper.set_running(true);

    // ACEPRO rig with nothing loaded: four ready slots, manager seat -1.
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());
    AceTestAccess::parse_ace(helper, make_acepro_manager_object(-1));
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

// Whether a new spool in a bay clears the record, keeps it or asks. The tag
// reader states rfid as a bool or as 0 (not found), 1 (failed), 2 (identified),
// 3 (identifying); without a read the hub states only its own memory of the bay.
TEST_CASE_METHOD(LVGLUITestFixture, "ACE judges an insert by the tag reading",
                 "[ams][ace][filament_slot_override][1710]") {
    enum class Verdict { Clear, Keep, Ask };
    const json empty = make_ace_slot_payload("empty", 0x000000, "");
    const auto spool = [](uint32_t color, const char* material, const json& rfid) {
        return make_ace_slot_payload("available", color, material, rfid);
    };
    const json pla = spool(0xFF5500, "PLA", true);
    const json petg = spool(0x0055FF, "PETG", true);
    const json pla2 = spool(0xFF5500, "PLA", 2);
    struct Row {
        const char* name;
        std::vector<json> before;
        std::vector<json> holding; // no verdict may be given yet
        std::vector<json> deciding;
        Verdict verdict;
    };
    const Row rows[] = {
        {"different tagged spool", {pla, empty}, {}, {petg}, Verdict::Clear},
        {"same tagged spool", {pla, empty}, {}, {pla}, Verdict::Keep},
        {"rfid 2 is a read", {pla, empty}, {}, {spool(0x0055FF, "PETG", 2)}, Verdict::Clear},
        {"untagged spool",
         {pla, empty},
         {spool(0x0055FF, "PETG", false)},
         std::vector<json>(8, spool(0x0055FF, "PETG", false)),
         Verdict::Ask},
        {"tag read lands late",
         {pla, empty},
         {spool(0x0055FF, "PETG", false)},
         {petg},
         Verdict::Clear},
        // The insert frame still carries the old spool's memory: judged on it,
        // this would read as the same spool.
        {"rfid 3 then 2",
         {pla2, empty},
         {spool(0xFF5500, "PLA", 3)},
         {spool(0x0055FF, "PETG", 2)},
         Verdict::Clear},
        {"rfid 3 then 1",
         {pla2, empty},
         {spool(0xFF5500, "PLA", 3)},
         {spool(0xFF5500, "PLA", 1)},
         Verdict::Ask},
        // 0 is the reader not yet started, not a finished no-tag read.
        {"rfid 0 then 2",
         {pla2, empty},
         {spool(0xFF5500, "PLA", 0)},
         {spool(0x0055FF, "PETG", 2)},
         Verdict::Clear},
        {"rfid 0 then 1",
         {pla2, empty},
         {spool(0xFF5500, "PLA", 0)},
         {spool(0xFF5500, "PLA", 1)},
         Verdict::Ask},
        {"no prior reading", {empty}, {}, {petg}, Verdict::Ask},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockPrinter mock_printer;
        helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&mock_printer.api, nullptr);
        AmsBackendAce& backend = *backend_reg;
        AceTestAccess::inject_override_store(
            backend,
            std::make_unique<helix::ams::FilamentSlotOverrideStore>(&mock_printer.api, "ace"));
        mock_printer.client.mock_db_set("lane_data", "lane1",
                                        json{{"vendor", "Polymaker"},
                                             {"spool_id", 42},
                                             {"material", "PLA"},
                                             {"color", "#FF5500"}});
        helix::ams::FilamentSlotOverride ovr;
        ovr.brand = "Polymaker";
        ovr.spool_name = "PolyLite Orange";
        ovr.spoolman_id = 42;
        ovr.material = "PLA";
        ovr.color_rgb = 0xFF5500;
        AceTestAccess::seed_override(backend, 0, ovr);

        std::vector<ToastSeverity> toasts;
        helix::ui::reset_insert_offers_for_test();
        helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string&, uint32_t) {
            toasts.push_back(severity);
        });
        const auto feed = [&backend](const std::vector<json>& frames) {
            for (const auto& frame : frames) {
                AceTestAccess::parse_ace(backend, frame);
            }
            helix::ui::UpdateQueue::instance().drain();
        };
        feed(row.before);
        CHECK(toasts.empty());
        REQUIRE(AceTestAccess::get_override(backend, 0).has_value());
        if (!row.holding.empty()) {
            feed(row.holding);
            CHECK(toasts.empty());
            CHECK(AceTestAccess::get_override(backend, 0).has_value());
        }
        feed(row.deciding);

        const bool cleared = row.verdict == Verdict::Clear;
        CHECK(AceTestAccess::get_override(backend, 0).has_value() == !cleared);
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null() == cleared);
        if (row.verdict == Verdict::Ask) {
            CHECK(toasts == std::vector<ToastSeverity>{ToastSeverity::INFO});
        } else {
            CHECK(toasts.empty());
        }
        const auto info = backend.get_slot_info(0);
        if (cleared) {
            // The new spool's own reading, with the record's fields gone.
            CHECK(info.brand.empty());
            CHECK(info.spool_name.empty());
            CHECK(info.spoolman_id == 0);
            CHECK(info.color_rgb == 0x0055FFu);
            CHECK(info.material == "PETG");
        }
        if (std::string(row.name) == "untagged spool") {
            // The held insert is gone: later frames never ask again, and tapping
            // Clear is the user's answer.
            feed(std::vector<json>(4, spool(0x0055FF, "PETG", false)));
            CHECK(toasts.size() == 1);
            REQUIRE(helix::ui::fire_last_toast_action());
            CHECK_FALSE(AceTestAccess::get_override(backend, 0).has_value());
            CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
        }
        helix::ui::set_test_toast_hook(nullptr);
    }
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

// Explicit clear_slot_override

TEST_CASE("ACE hands the temperatures back to the hub with the override",
          "[ams][ace][tag_reading]") {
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

// Native Anycubic GoKlipper (filament_hub) schema parsing.
//
// Rinkhals firmware ships native Anycubic GoKlipper, which registers the
// status object as `filament_hub` (singular) and exposes a FLAT, single-hub
// get_status() schema with live dryer state and a "current_filament"
// "<unitId>-<localIndex>" string. These tests lock the parse behavior for that
// schema.

TEST_CASE("ACE parses native filament_hub schema (slots, dryer, current_filament)",
          "[ams][ace][native][parse]") {
    AmsBackendAceTestHelper backend;
    // Through the frame path, with an `ace` key beside it that must lose.
    json status = json::object();
    status["filament_hub"] = make_native_filament_hub_payload();
    status["ace"] = make_ace_slot_payload("empty", 0x000000, "");
    backend.test_handle_status_update({{"params", json::array({status, 12345.0})}});

    auto info = backend.get_system_info();
    REQUIRE(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slots.size() == 4);
    CHECK(backend.get_slot_info(0).status == SlotStatus::EMPTY);
    CHECK(backend.get_slot_info(2).status == SlotStatus::EMPTY);
    CHECK(backend.get_slot_info(3).status == SlotStatus::EMPTY);
    // "ready" is AVAILABLE; current_filament "0-1" promotes this slot (#1199).
    const auto slot1 = backend.get_slot_info(1);
    CHECK(slot1.status == SlotStatus::LOADED);
    CHECK(slot1.material == "PLA");
    CHECK(slot1.color_rgb == 0xFF5500u);
    const auto dryer = backend.get_dryer_info();
    CHECK(dryer.active);
    CHECK(dryer.target_temp_c == Catch::Approx(55.0f));
    CHECK(dryer.duration_min == 240);
    CHECK(dryer.remaining_min == 180); // remain_time is seconds
    CHECK(info.current_slot == 1);
    CHECK(info.current_tool == 1);
    CHECK(info.filament_loaded);

    // An empty current_filament leaves the seat to the load/unload bookkeeping.
    json payload = make_native_filament_hub_payload();
    payload["current_filament"] = "0-2";
    AceTestAccess::parse_ace(backend, payload);
    CHECK(backend.get_system_info().current_slot == 2);
    payload["current_filament"] = "";
    AceTestAccess::parse_ace(backend, payload);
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

// ACEPRO driver REST path (#1069, #1107).
//
// The ACEPRO driver's ace_status.py Moonraker component serves ACE state over
// /server/ace/status + /server/ace/slots (not /info), and its `ace` object or
// `ace_instance_N` objects are managers with no slots. select_ace_object picks
// only a slot-bearing object for the subscription path, preferring
// filament_hub, then ace, then the lowest ace_instance_N; a manager or an empty
// slots array falls through to the REST bridge.

TEST_CASE("ACE subscribes to a slot-bearing object and otherwise falls back to REST",
          "[ams][ace][rest_fallback][acepro]") {
    const json slots_pla = json::array({json{{"status", "available"}, {"type", "PLA"}}});
    const json slots_abs = json::array({json{{"status", "available"}, {"type", "ABS"}}});
    const json manager = json{{"ace_instances", 1}, {"current_index", 0}};
    struct Row {
        const char* name;
        json status;
        const char* key; // nullptr = REST fallback
    };
    const Row rows[] = {
        {"a manager-only ace", {{"ace", manager}}, nullptr},
        {"ValgACE's slot-bearing ace",
         {{"ace", {{"model", "ACE Pro"}, {"slots", slots_pla}}}},
         "ace"},
        {"filament_hub beside a manager ace",
         {{"filament_hub", make_native_filament_hub_payload()}, {"ace", manager}},
         "filament_hub"},
        {"an empty slots array",
         {{"ace", {{"model", "ACE Pro"}, {"slots", json::array()}}}},
         nullptr},
        {"a slot-bearing ace_instance_0",
         {{"ace_instance_0", {{"model", "ACE Pro"}, {"slots", slots_pla}}}},
         "ace_instance_0"},
        {"a manager-shaped ace_instance_0",
         {{"ace_instance_0", {{"current_index", 0}, {"ace_count", 1}}}},
         nullptr},
        {"filament_hub beside a slot-bearing ace_instance_0",
         {{"filament_hub", make_native_filament_hub_payload()},
          {"ace_instance_0", {{"slots", slots_pla}}}},
         "filament_hub"},
        {"the lowest of two slot-bearing instances",
         {{"ace_instance_1", {{"slots", slots_abs}}}, {"ace_instance_0", {{"slots", slots_pla}}}},
         "ace_instance_0"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::string key;
        const json* picked = AceTestAccess::select_ace_object(row.status, &key);
        if (row.key) {
            REQUIRE(picked != nullptr);
            CHECK(key == row.key);
        } else {
            CHECK(picked == nullptr);
            CHECK(key.empty());
        }
    }
}

// #1069 live capture: loaded-slot and live-shape support.
//
// On this driver no slot is ever "loaded" — the manager's current_index is the
// only seat signal, slots carry `material` (not `type`), the dryer nests
// under `dryer_status`, and REST /status carries the seat as
// ace_manager.current_index.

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
    call.success_cb(make_acepro_objects_query_response(2));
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

TEST_CASE("ACE applies manager and instance frames to the same seat", "[ams][ace][1069]") {
    AmsBackendAceTestHelper helper;
    AceTestAccess::parse_ace(helper, make_acepro_instance_object());

    // A toolchange starting moves only target_index beside the instance's
    // "loading": the manager half must not swallow it.
    json moving = make_acepro_manager_object(2);
    moving.erase("current_index");
    moving["target_index"] = 3;
    json frame = json::object();
    frame["ace"] = moving;
    frame["ace_instance_0"] = json{{"status", "loading"}};
    helper.test_handle_status_update({{"params", json::array({frame, 4244.0})}});
    CHECK(helper.get_test_system_info().action == AmsAction::LOADING);
    CHECK(helper.get_slot_info(0).material == "PLA");

    AceTestAccess::parse_ace(helper, make_acepro_manager_object(2));
    REQUIRE(helper.get_test_system_info().filament_loaded);
    REQUIRE(helper.get_slot_info(2).status == SlotStatus::LOADED);

    notify_ace(helper, make_acepro_manager_object(-1));
    auto info = helper.get_test_system_info();
    CHECK_FALSE(info.filament_loaded);
    CHECK(info.current_tool == -1);
    CHECK(info.current_slot == -1);
    CHECK(helper.get_slot_info(2).status != SlotStatus::LOADED);
    CHECK(helper.get_slot_info(0).color_rgb == 0x00E676u);

    // One frame carrying a swapped spool and the manager's seat lands both.
    json changed = make_acepro_instance_object();
    changed["slots"][3]["material"] = "ABS";
    changed["slots"][3]["color"] = json::array({63, 81, 181});
    frame = json::object();
    frame["ace"] = make_acepro_manager_object(2);
    frame["ace_instance_0"] = changed;
    helper.test_handle_status_update({{"params", json::array({frame, 4243.0})}});
    CHECK(helper.get_slot_info(3).material == "ABS");
    CHECK(helper.get_slot_info(3).color_rgb == 0x3F51B5u);
    CHECK(helper.get_test_system_info().filament_loaded);
    CHECK(helper.get_slot_info(2).status == SlotStatus::LOADED);

    // Unit 1's whole slot array does not overwrite unit 0, which takes its temp.
    json unit1 = make_acepro_instance_object();
    unit1["instance"] = 1;
    unit1["slots"][0]["material"] = "ABS";
    unit1["slots"][0]["color"] = json::array({63, 81, 181});
    frame = json::object();
    frame["ace_instance_0"] = json{{"temp", 35.2}};
    frame["ace_instance_1"] = unit1;
    helper.test_handle_status_update({{"params", json::array({frame, 4245.0})}});
    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_slot_info(0).color_rgb == 0x00E676u);
    CHECK(helper.get_slot_info(4).material == "ABS");
    CHECK(helper.get_test_dryer_info().current_temp_c == 35.2f);
}

namespace {
template <typename Api> void serve(Api& api, const char* path, json result) {
    RestResponse resp;
    resp.success = true;
    resp.status_code = 200;
    resp.data = {{"result", std::move(result)}};
    api.rest_mock().mock_set_get_response(path, resp);
}

template <typename Api> void serve_404(Api& api, const char* path) {
    RestResponse resp;
    resp.success = false;
    resp.status_code = 404;
    resp.error = "Not Found";
    api.rest_mock().mock_set_get_response(path, resp);
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ACE REST fallback seats from ace_manager current_index",
                 "[ams][ace][1069]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    serve_404(api, "/server/ace/info");
    serve(api, "/server/ace/status", make_acepro_rest_status_result());
    serve(api, "/server/ace/slots", json{{"slots", make_acepro_slots_array()}});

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

TEST_CASE_METHOD(LVGLTestFixture, "ACE REST unit-status idle keeps an in-flight load",
                 "[ams][ace][1069]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    serve(api, "/server/ace/status", make_acepro_rest_status_result());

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
    json errored = make_acepro_rest_status_result();
    errored["status"] = "error";
    serve(api, "/server/ace/status", errored);

    AceTestAccess::poll_status(backend);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(backend.get_system_info().action == AmsAction::ERROR);
}

// The missing-bridge toast is gated on the data endpoints, not /info, which
// ACEPRO lacks (#1069). A bridge asked for an instance it does not have answers
// HTTP 200 with only `error`: that is a failed poll, never an empty unit 0.
TEST_CASE_METHOD(LVGLTestFixture, "ACE REST polls fail only when the data endpoints give nothing",
                 "[ams][ace][rest_fallback][acepro]") {
    enum class Data { Ok, ErrorResult, Missing };
    const Data data = GENERATE(Data::Ok, Data::ErrorResult, Data::Missing);
    CAPTURE(static_cast<int>(data));
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    RestResponse error_result;
    error_result.success = true;
    error_result.status_code = 200;
    error_result.data = {
        {"result", {{"error", "Requested ACE instance 0 is unavailable"}, {"instance_index", 0}}}};
    auto break_data = [&] {
        for (const char* path : {"/server/ace/status", "/server/ace/slots"}) {
            if (data == Data::Missing) {
                serve_404(api, path);
            } else {
                api.rest_mock().mock_set_get_response(path, error_result);
            }
        }
    };
    serve_404(api, "/server/ace/info");
    if (data == Data::Ok) {
        // /slots falls through to the mock's canned 4-slot answer.
        serve(api, "/server/ace/status",
              {{"model", "ACE Pro"}, {"firmware", "2.5.1"}, {"loaded_slot", -1}});
    } else {
        break_data();
    }

    helix::test::RegisteredBackend<AmsBackendAce> backend_reg(&api, nullptr);
    AmsBackendAce& backend = *backend_reg;
    int error_events = 0;
    backend.set_event_callback([&error_events](const std::string& ev, const std::string&) {
        if (ev == AmsBackend::kEventError)
            ++error_events;
    });
    helix::test::ToastLog toasts;
    auto poll = [&] {
        for (int i = 0; i < 5; ++i) {
            AceTestAccess::poll_info(backend);
            AceTestAccess::poll_status(backend);
            AceTestAccess::poll_slots(backend);
            helix::ui::UpdateQueue::instance().drain();
        }
    };
    poll();

    if (data == Data::Ok) {
        CHECK(error_events == 0);
        const auto info = backend.get_system_info();
        CHECK(info.type_name == "ACE");
        CHECK(info.version == "2.5.1");
        REQUIRE(info.units.size() == 1);
        REQUIRE(info.units[0].slots.size() == 4);
        // An error answer later keeps the inventory already shown.
        const std::string material = backend.get_slot_info(0).material;
        error_result.data["result"]["available_instances"] = json::array({1});
        for (const char* path : {"/server/ace/status", "/server/ace/slots"}) {
            api.rest_mock().mock_set_get_response(path, error_result);
        }
        poll();
        CHECK(backend.get_slot_info(0).material == material);
        CHECK(backend.get_system_info().total_slots == 4);
    } else {
        CHECK(backend.get_system_info().units.empty());
        CHECK(error_events == 1);
        toasts.expect_one(ToastSeverity::WARNING,
                          "ACE Moonraker bridge not found. Install ace_status.py for full support.",
                          6000);
    }
}

// Two units behind the ACEPRO bridge with T1 loaded. Asked for no instance the
// bridge serves the instance whose number equals current_index, so the second
// unit; the backend pins instance 0 and takes each slot's tool from the slot.
TEST_CASE_METHOD(LVGLTestFixture, "ACE REST bridge serves instance 0 with its own tool numbers",
                 "[ams][ace][rest_fallback][acepro]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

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
    const auto status = [&manager](int index) {
        return json{{"model", "ACE Pro"},
                    {"status", "ready"},
                    {"instance_index", index},
                    {"ace_manager", manager}};
    };
    serve(api, "/server/ace/status?instance=0", status(0));
    serve(api, "/server/ace/slots?instance=0", {{"slots", slots_with_tools(0, "PLA")}});
    serve(api, "/server/ace/status", status(1));
    serve(api, "/server/ace/slots", {{"slots", slots_with_tools(4, "ABS")}});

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
// Endless spool (prestonbrown/helixscreen#1679)

TEST_CASE("ACE endless spool switch and match mode send the driver commands",
          "[ams][ace][endless][1679]") {
    AmsBackendAceTestHelper helper;

    SECTION("nothing is offered before the driver publishes it") {
        helper.set_running(true);
        AceTestAccess::parse_ace(helper, make_ace_slot_payload("ready", 0xFF5500, "PLA"));
        CHECK_FALSE(helper.get_endless_spool_capabilities().available());
        CHECK_FALSE(helper.get_endless_spool_capabilities().switchable);
        CHECK(helper.get_device_actions().size() == 3);
        CHECK_FALSE(helper.set_endless_spool_enabled(true).success());
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("a switch rejected after the send reports it") {
        std::vector<std::string> events;
        helper.set_event_callback(
            [&](const std::string& event, const std::string&) { events.push_back(event); });
        // The real dispatch refuses with no API: the on_error leg of a rejection.
        helper.dispatch_via_base = true;
        REQUIRE(helper.send_endless_spool_switch("ACE_ENABLE_ENDLESS_SPOOL").result ==
                helix::AmsResult::NOT_CONNECTED);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(std::count(events.begin(), events.end(),
                         std::string(helix::AmsBackend::kEventEndlessSpoolRefused)) == 1);
    }
    SECTION("switch and match mode") {
        seed_endless(helper, false, "exact");
        std::any mode;
        for (const auto& a : helper.get_device_actions()) {
            // The on/off switch is the generic Endless Spool row, not an action.
            CHECK(a.id != "ace_endless_spool_toggle");
            if (a.id == "ace_endless_spool_mode") {
                mode = a.current_value;
            }
        }
        CHECK(std::any_cast<std::string>(mode) == "exact");
        CHECK(helper.get_endless_spool_capabilities().switchable);
        const auto sections = helper.get_device_sections();
        CHECK(std::any_of(sections.begin(), sections.end(),
                          [](const auto& s) { return s.id == "endless_spool"; }));
        REQUIRE(helper.set_endless_spool_enabled(true).success());
        REQUIRE(helper.set_endless_spool_enabled(false).success());
        REQUIRE(helper.execute_device_action("ace_endless_spool_mode", std::string("material"))
                    .success());
        CHECK_FALSE(
            helper.execute_device_action("ace_endless_spool_mode", std::string("bogus")).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"ACE_ENABLE_ENDLESS_SPOOL", "ACE_DISABLE_ENDLESS_SPOOL",
                                       "ACE_SET_ENDLESS_SPOOL_MODE MODE=material"});
    }
}

TEST_CASE("ACE endless spool groups and state follow the driver", "[ams][ace][endless][1679]") {
    using helix::printer::EndlessSpoolEnabled;
    using Groups = std::vector<std::vector<int>>;
    const auto with = [](int slot, const char* field, const json& value) {
        json unit = make_acepro_instance_object();
        unit["slots"][slot][field] = value;
        return unit;
    };
    const json stock = make_acepro_instance_object();
    json unknown = with(0, "material", "unknown");
    unknown["slots"][3]["material"] = "";
    struct Row {
        const char* name;
        json unit;
        bool on;
        const char* mode;
        EndlessSpoolEnabled enabled;
        Groups groups;
    };
    const EndlessSpoolEnabled on = EndlessSpoolEnabled::On;
    const EndlessSpoolEnabled alone = EndlessSpoolEnabled::OnWithoutBackup;
    // Slots: 0 green PLA, 1 white PETG, 2 red PETG, 3 white PLA, all ready.
    const Row rows[] = {
        {"off", stock, false, "exact", EndlessSpoolEnabled::Off, {}},
        {"exact finds no pair", stock, true, "exact", alone, {}},
        {"same material", stock, true, "material", on, {{0, 3}, {1, 2}}},
        {"next", stock, true, "next", on, {{0, 1, 2, 3}}},
        {"an empty slot", with(3, "status", "empty"), true, "next", on, {{0, 1, 2}}},
        {"a preload slot", with(3, "status", "preload"), true, "next", on, {{0, 1, 2}}},
        {"case and edge spaces",
         with(3, "material", " pla "),
         true,
         "material",
         on,
         {{0, 3}, {1, 2}}},
        {"unknown materials in material mode", unknown, true, "material", on, {{1, 2}}},
        {"unknown materials in next mode", unknown, true, "next", on, {{0, 1, 2, 3}}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsBackendAceTestHelper helper;
        helper.set_running(true);
        AceTestAccess::parse_ace(helper, row.unit);
        AceTestAccess::parse_ace(helper, acepro_manager_with_endless(row.on, row.mode));
        // Frames that omit the endless fields keep the state.
        AceTestAccess::parse_ace(helper, row.unit);
        AceTestAccess::parse_ace(helper, json{{"current_index", -1}});

        const auto caps = helper.get_endless_spool_capabilities();
        CHECK(caps.available());
        CHECK((row.on || !caps.editable()));
        CHECK(caps.enabled == row.enabled);
        CHECK(helper.get_system_info().endless_spool_enabled == row.on);
        CHECK(endless_groups(helper) == row.groups);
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
    REQUIRE(helper.get_test_system_info().total_slots == 1);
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

    send({{"ace_instance_0", make_acepro_instance_object()},
          {"ace", acepro_manager_with_endless(true, "exact")}});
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
        json slots = make_acepro_slots_array();
        slots[3]["color"] = json::array({0, 230, 118}); // green PLA, as slot 0
        send({{"ace_instance_0", {{"slots", slots}}}});
        CHECK(endless_kind() == EndlessSpoolStatusKind::On);
        CHECK(endless_groups(helper) == std::vector<std::vector<int>>{{0, 3}});
    }
}

// Per-slot park_state (prestonbrown/helixscreen#1678)
//
// The driver marks a slot "parked" after a sensor-verified unload or smart
// load. An idle parked slot draws its strand staged at the hub; every in-flight
// and sensor rule still outranks it.

TEST_CASE("ACE draws a slot by its park_state, under the seat and the sensors",
          "[ams][ace][segment][park][1678]") {
    using States = std::vector<std::optional<std::string>>;
    const States parked{"unknown", "parked", "unknown", std::nullopt};
    const States loaded{"parked", "loaded", "parked", "parked"};
    json empty_bay = kobra_instance_with_park_states({"parked"});
    empty_bay["slots"][0]["status"] = "empty";
    json clear_seat = make_acepro_manager_object(0);
    clear_seat["rdm_sensor"] = false;
    clear_seat["toolhead_sensor"] = false;
    const PathSegment spool = PathSegment::SPOOL;
    const PathSegment hub = PathSegment::OUTPUT;
    struct Row {
        const char* name;
        std::vector<json> frames;
        int slot; // checked slot, -1 = all four
        PathSegment segment;
    };
    const json idle = kobra_idle_manager();
    const Row rows[] = {
        {"parked", {kobra_instance_with_park_states(parked), idle}, 1, hub},
        {"unknown", {kobra_instance_with_park_states(parked), idle}, 0, spool},
        {"a missing field", {kobra_instance_with_park_states(parked), idle}, 3, spool},
        {"older driver", {make_acepro_instance_object(), idle}, -1, spool},
        {"restart: every slot unknown",
         {kobra_instance_with_park_states({"unknown", "unknown", "unknown", "unknown"}), idle},
         -1,
         spool},
        {"a string nobody knows",
         {kobra_instance_with_park_states({"retracted", "PARKED", "", "staged"}), idle},
         -1,
         spool},
        {"empty bay stays empty", {empty_bay, idle}, 0, PathSegment::NONE},
        {"a later frame clears the park",
         {kobra_instance_with_park_states(parked), idle,
          kobra_instance_with_park_states({"unknown", "unknown", "unknown", "unknown"})},
         1,
         spool},
        {"loaded, nothing seated", {kobra_instance_with_park_states(loaded), idle}, 1, spool},
        {"a seated slot the driver calls parked",
         {kobra_instance_with_park_states(loaded), make_acepro_manager_object(0)},
         0,
         PathSegment::NOZZLE},
        {"a seat with the path clear",
         {kobra_instance_with_park_states(loaded), clear_seat},
         0,
         spool},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsBackendAceTestHelper helper;
        helper.set_running(true);
        for (const auto& frame : row.frames) {
            AceTestAccess::parse_ace(helper, frame);
        }
        for (int slot = 0; slot < 4; ++slot) {
            if (row.slot == -1 || slot == row.slot) {
                CHECK(helper.get_slot_filament_segment(slot) == row.segment);
            }
        }
        CHECK(helper.get_filament_segment() ==
              (row.segment == PathSegment::NOZZLE ? PathSegment::NOZZLE : PathSegment::NONE));
    }

    // The REST /slots bridge carries park_state too.
    AmsBackendAceTestHelper rest;
    json slots = make_acepro_slots_array();
    slots[2]["park_state"] = "parked";
    slots[3]["park_state"] = "loaded";
    REQUIRE(rest.test_parse_slots_response({{"slots", slots}}));
    CHECK(rest.get_slot_filament_segment(2) == hub);
    CHECK(rest.get_slot_filament_segment(3) == spool);
    CHECK(rest.get_slot_filament_segment(0) == spool);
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

// Device actions: unit + slot addressing per driver (prestonbrown/helixscreen#1821)

TEST_CASE("ACE slot actions address the loaded slot the way each driver names it",
          "[ams][ace][device_actions][acepro]") {
    struct Row {
        const char* surface;
        bool second_unit;
        int seat;            // -1 = nothing loaded
        const char* address; // what every command names
    };
    const Row rows[] = {
        {"filament_hub", false, 2, "INDEX=2"},
        {"ace", false, 2, "INDEX=2"},
        {"rest", false, 2, "INDEX=2"},
        {"filament_hub", false, -1, "INDEX=0"},
        {"ace", false, -1, "INDEX=0"},
        {"rest", false, -1, "INDEX=0"},
        {"ace_instance_0", false, 2, "INSTANCE=0 INDEX=2"},
        {"rest+ace_manager", false, 2, "INSTANCE=0 INDEX=2"},
        {"ace_instance_0", true, 5, "INSTANCE=1 INDEX=1"},
        // The instance number is the driver's own, not the unit's position.
        {"ace_instance_1", false, 6, "INSTANCE=1 INDEX=2"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.surface, row.second_unit, row.seat);
        AmsBackendAceTestHelper b;
        present_driver_surface(b, row.surface);
        if (row.second_unit) {
            AceTestAccess::append_unit(b, 4);
        }
        const std::string at = std::string(" ") + row.address;
        const std::string tail = " LENGTH=50 SPEED=50";
        if (row.seat < 0) {
            // Feed assist needs a loaded slot, so only the feed is offered.
            REQUIRE(b.get_current_slot() == -1);
            b.captured_gcodes.clear();
            REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
            CHECK(b.captured_gcodes == std::vector<std::string>{"ACE_FEED" + at + tail});
            continue;
        }
        AceTestAccess::set_seat(b, row.seat, true);
        CHECK(run_slot_actions(b) == std::vector<std::string>{"ACE_FEED" + at + tail,
                                                              "ACE_RETRACT" + at + tail,
                                                              "ACE_ENABLE_FEED_ASSIST" + at,
                                                              "ACE_DISABLE_FEED_ASSIST" + at});
    }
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

// ace_instance_N.feed_assist_slot names the unit-local slot the driver is
// assisting, -1 for none; the toggle is on only when that is the loaded slot.
TEST_CASE("ACE Feed Assist shows the driver's feed_assist_slot for the loaded slot",
          "[ams][ace][device_actions][acepro][1853]") {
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

    // The backend refuses on its own: a caller that read the list while a slot
    // was loaded can still reach execute after the unload.
    b.captured_gcodes.clear();
    for (const bool on : {true, false}) {
        CAPTURE(on);
        CHECK(b.execute_device_action("ace_feed_assist_toggle", std::any(on)).result ==
              helix::AmsResult::WRONG_STATE);
        const auto err = b.do_execute_device_action("ace_feed_assist_toggle", std::any(on));
        CHECK(err.result == helix::AmsResult::WRONG_STATE);
        CHECK(err.technical_msg == "No filament loaded for feed assist");
    }
    CHECK(b.captured_gcodes.empty());
}

// A restart re-reads every unit from the bootstrap answer, so a
// feed_assist_slot from the old session says nothing about the new one.
TEST_CASE_METHOD(LVGLTestFixture, "ACE Feed Assist forgets the driver's report on a restart",
                 "[ams][ace][device_actions][acepro][1853]") {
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
TEST_CASE("ACE slotless instance delta leaves a REST rig on the REST path", "[ams][ace][acepro]") {
    AmsBackendAceTestHelper b;
    b.set_running(true);
    present_driver_surface(b, "rest+ace_manager");
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"status", "loading"}, {"temp", 44}}));

    CHECK(b.get_test_system_info().action == AmsAction::IDLE);
    b.captured_gcodes.clear();
    REQUIRE(b.start_drying(50.0f, 60, -1, 0).success());
    REQUIRE_FALSE(b.captured_gcodes.empty());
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
          "[ams][ace][device_actions][acepro]") {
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
        REQUIRE_FALSE(b.captured_gcodes.empty());
        CHECK(b.captured_gcodes.back() == "ACE_START_DRYING INSTANCE=1 TEMP=50 DURATION=60");
        AceTestAccess::set_seat(b, 2, true);
        CHECK(run_slot_actions(b).front() == "ACE_FEED INSTANCE=1 INDEX=2 LENGTH=50 SPEED=50");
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

// Native GoKlipper: current_filament is the seated signal

TEST_CASE("ACE stamps LOADED on the one seated slot and keeps it", "[ams][ace][1199]") {
    AmsBackendAceTestHelper ace;

    SECTION("native current_filament, through repeated frames and a toolchange") {
        ace.test_handle_status_update(ace_frame("filament_hub", native_hub("0-1")));
        REQUIRE(ace.get_current_slot() == 1);
        REQUIRE(ace.is_filament_loaded());
        CHECK(ace.can_unload_from_toolhead(1));
        CHECK(ace.get_slot_info(2).status == SlotStatus::AVAILABLE);
        CHECK_FALSE(ace.slot_is_actively_loaded(2));
        CHECK_FALSE(ace.can_unload_from_toolhead(2));
        CHECK(ace.get_slot_info(0).status == SlotStatus::EMPTY);
        // Each parse rewrites the slot statuses, so the stamp is derived again.
        ace.test_handle_status_update(ace_frame("filament_hub", native_hub("0-1")));
        CHECK(ace.get_slot_info(1).status == SlotStatus::LOADED);
        CHECK(ace.slot_is_actively_loaded(1));
        ace.test_handle_status_update(ace_frame("filament_hub", native_hub("0-2")));
        CHECK(ace.get_slot_info(2).status == SlotStatus::LOADED);
        CHECK(ace.get_slot_info(1).status == SlotStatus::AVAILABLE);
        CHECK_FALSE(ace.slot_is_actively_loaded(1));
    }
    SECTION("ValgACE says loaded twice: one slot is seated, then none") {
        ace.test_handle_status_update(
            ace_frame("ace", valgace({"loaded", "loaded", "empty", "ready"})));
        REQUIRE(ace.get_current_slot() == 0);
        CHECK(ace.get_slot_info(0).status == SlotStatus::LOADED);
        CHECK(ace.can_unload_from_toolhead(0));
        CHECK(ace.get_slot_info(1).status == SlotStatus::AVAILABLE);
        CHECK(ace.get_slot_info(1).is_present());
        CHECK_FALSE(ace.slot_is_actively_loaded(1));
        CHECK(ace.get_slot_info(2).status == SlotStatus::EMPTY);
        CHECK(ace.get_slot_info(3).status == SlotStatus::AVAILABLE);

        json unloaded = valgace({"available", "available", "empty", "ready"});
        unloaded["loaded_slot"] = -1;
        ace.test_handle_status_update(ace_frame("ace", unloaded));
        REQUIRE_FALSE(ace.is_filament_loaded());
        for (int i = 0; i < 4; ++i) {
            CHECK(ace.get_slot_info(i).status != SlotStatus::LOADED);
            CHECK_FALSE(ace.slot_is_actively_loaded(i));
            CHECK_FALSE(ace.can_unload_from_toolhead(i));
        }
    }
    SECTION("REST: a /slots poll carries no seat and must not wipe it") {
        const json slots{
            {"slots", json::array({json{{"status", "ready"}}, json{{"status", "ready"}},
                                   json{{"status", "empty"}}})}};
        ace.test_parse_slots_response(slots);
        ace.test_parse_status_response(json{{"loaded_slot", 1}});
        REQUIRE(ace.get_current_slot() == 1);
        ace.test_parse_slots_response(slots);
        CHECK(ace.get_slot_info(1).status == SlotStatus::LOADED);
        CHECK(ace.can_unload_from_toolhead(1));
        // Nor report a change, which would emit STATE_CHANGED on every poll.
        CHECK_FALSE(ace.test_parse_slots_response(slots));
        ace.test_parse_status_response(json{{"loaded_slot", -1}});
        CHECK(ace.get_slot_info(1).status == SlotStatus::AVAILABLE);
        CHECK_FALSE(ace.slot_is_actively_loaded(1));
    }
}

// ValgACE: the per-slot "loaded" string, arbitrated

// REST fallback: /status and /slots are separate polls

// Where an edit is written: the ACEPRO inventory, else the lane record

TEST_CASE("ACE on the ACEPRO driver writes edits to the hub's inventory",
          "[ams][ace][acepro][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    const auto hub_reads = [&b](const char* material, const char* color) {
        json slots = slot_reading(material, color);
        slots[0]["temp"] = 215;
        b.test_handle_status_update(status_notification("ace_instance_0", json{{"slots", slots}}));
    };
    // A record from another client does not cover the hub's reading.
    helix::ams::FilamentSlotOverride record;
    record.material = "ASA";
    record.color_rgb = 0x123456;
    record.color_set = true;
    AceTestAccess::seed_override(b, 0, record);
    hub_reads("PLA", "#FF5500");
    CHECK(b.get_slot_info(0).material == "PLA");
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);

    // A color-only edit re-sends the temperature the hub holds; a rejected
    // write stays out of the record.
    SlotInfo edit = b.get_slot_info(0);
    edit.color_rgb = 0x00FF80;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    REQUIRE(b.captured_gcodes.size() == 1);
    CHECK(b.captured_gcodes[0].find("TEMP=215") != std::string::npos);
    REQUIRE(b.pending_error);
    MoonrakerError err;
    err.message = "ACE_SET_SLOT error";
    b.pending_error(err);
    CHECK_FALSE(helix::ams::lane_sources(harness.lane(0)).pending.has_value());
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);

    edit.material = "PETG";
    edit.nozzle_temp_min = 240;
    edit.nozzle_temp_max = 250;
    b.captured_gcodes.clear();
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    CHECK(b.captured_gcodes ==
          std::vector<std::string>{"ACE_SET_SLOT INSTANCE=0 INDEX=0 COLOR=0,255,128 "
                                   "MATERIAL=\"PETG\" TEMP=245"});
    // The hub restates what it was told: the edit is no longer waiting.
    hub_reads("PETG", "#00FF80");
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
}

TEST_CASE("ACE a Clear while the hub write is out waits for the hub's answer",
          "[ams][ace][acepro][filament_slot_override]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> harness;
    AmsBackendAceTestHelper& b = *harness;
    b.test_handle_status_update(
        status_notification("ace_instance_0", json{{"slots", slot_reading("PLA", "#FF5500")}}));
    const auto edit = [&b](const char* brand) {
        SlotInfo info = b.get_slot_info(0);
        info.brand = brand;
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), info).success());
    };
    edit("Sunlu");
    b.pending_ack();
    REQUIRE(b.get_slot_info(0).brand == "Sunlu");

    // A second edit is out when the Clear arrives; nothing is erased yet.
    edit("Elegoo");
    b.clear_slot_override(0);
    SECTION("the hub runs the write: the record is erased, not saved") {
        b.pending_ack();
        CHECK(b.get_slot_info(0).brand.empty());
    }
    SECTION("the hub rejects it: the record stands") {
        b.pending_error(MoonrakerError{});
        CHECK(b.get_slot_info(0).brand == "Sunlu");
    }
}

TEST_CASE("ACE on the ACEPRO driver refuses an edit the inventory cannot hold",
          "[ams][ace][acepro][filament_slot_override]") {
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
// down on a '%'. Other text, UTF-8 included, goes out quoted.
TEST_CASE("ACE on the ACEPRO driver refuses a material name the inventory cannot save",
          "[ams][ace][acepro][filament_slot_override][gcode_param]") {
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
    SECTION("a UTF-8 name goes out quoted") {
        edit.material = "PLA+ \xE9\xAB\x98\xE9\x80\x9F #1; x"; // "PLA+ 高速 #1; x"
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
        CHECK(b.captured_gcodes ==
              std::vector<std::string>{"ACE_SET_SLOT INSTANCE=0 INDEX=0 COLOR=0,255,128 "
                                       "MATERIAL=\"PLA+ \xE9\xAB\x98\xE9\x80\x9F #1; x\" "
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
    b.test_handle_status_update(
        status_notification("ace", json{{"slots", slot_reading("PLA", "#FF5500")}}));
    CHECK(b.get_slot_info(0).material == "PLA");
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);
}

// ACEPRO: each instance is its own unit

namespace {
json acepro_unit_object(int unit, const std::string& slot0_material) {
    json object = unit == 0 ? make_acepro_instance_object() : make_acepro_second_unit_object();
    object["slots"][0]["material"] = slot0_material;
    return object;
}

json frame_of(const std::string& key, const json& object) {
    json frame = json::object();
    frame[key] = object;
    return frame;
}

void send_status_frame(AmsBackendAceTestHelper& b, const json& frame) {
    b.test_handle_status_update({{"params", json::array({frame, 5000.0})}});
}

void expect_slot_actions_refused(AmsBackendAceTestHelper& b) {
    b.captured_gcodes.clear();
    CHECK_FALSE(b.execute_device_action("ace_manual_feed", {}).success());
    CHECK_FALSE(b.execute_device_action("ace_manual_retract", {}).success());
    CHECK_FALSE(b.execute_device_action("ace_feed_assist_toggle", std::any(true)).success());
    CHECK_FALSE(b.execute_device_action("ace_feed_assist_toggle", std::any(false)).success());
    CHECK(b.captured_gcodes.empty());
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "ACE INSTANCE= follows the unit a slot belongs to, not a delta",
                 "[ams][ace][device_actions][acepro][1835]") {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper b(&client);
    b.test_on_started();

    SECTION("a status-only delta for instance 1 does not move slot 2 off unit 0") {
        json status = json::object();
        status["ace_instance_0"] = make_acepro_instance_object();
        status["ace_instance_1"] = make_acepro_second_unit_object();
        answer_initial_query(client, status);
        send_status_frame(b, frame_of("ace_instance_1", json{{"status", "ready"}}));
        AceTestAccess::set_seat(b, 2, true);
        b.captured_gcodes.clear();
        REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
        CHECK(b.captured_gcodes ==
              std::vector<std::string>{"ACE_FEED INSTANCE=0 INDEX=2 LENGTH=50 SPEED=50"});
    }

    SECTION("instance 0 answered without slots leaves slot 6 on unit 1") {
        json status = json::object();
        status["ace_instance_0"] = json{{"status", "ready"}};
        status["ace_instance_1"] = make_acepro_second_unit_object();
        answer_initial_query(client, status);
        AceTestAccess::set_seat(b, 6, true);
        b.captured_gcodes.clear();
        REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
        CHECK(b.captured_gcodes ==
              std::vector<std::string>{"ACE_FEED INSTANCE=1 INDEX=2 LENGTH=50 SPEED=50"});
    }

    SECTION("a restart onto a driver with one object names no instance") {
        answer_initial_query(client, json{{"ace_instance_1", json{{"slots", four_slot_array()}}}});
        b.test_on_started();
        answer_initial_query(client, json{{"ace", json{{"slots", four_slot_array()}}}});
        const auto info = b.get_test_system_info();
        REQUIRE(info.units.size() == 1);
        REQUIRE(info.units[0].slots.size() == 4);
        CHECK_FALSE(info.units[0].absent);
        AceTestAccess::set_seat(b, 2, true);
        b.captured_gcodes.clear();
        REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
        CHECK(b.captured_gcodes == std::vector<std::string>{"ACE_FEED INDEX=2 LENGTH=50 SPEED=50"});
    }
}

TEST_CASE("ACE slot actions on the ACEPRO driver while no slot is current",
          "[ams][ace][device_actions][acepro]") {
    const std::string surface = GENERATE(as<std::string>{}, "ace_instance_0", "rest+ace_manager");
    CAPTURE(surface);
    AmsBackendAceTestHelper b;
    present_driver_surface(b, surface);
    REQUIRE(b.get_current_slot() == -1);
    b.captured_gcodes.clear();
    REQUIRE(b.execute_device_action("ace_manual_feed", {}).success());
    CHECK(b.captured_gcodes ==
          std::vector<std::string>{"ACE_FEED INSTANCE=0 INDEX=0 LENGTH=50 SPEED=50"});

    if (surface == "rest+ace_manager") {
        // A seated tool no unit holds refuses every slot action.
        b.test_parse_status_response(
            json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", 5}}}});
        CHECK(b.get_current_slot() == -1);
        CHECK(b.get_test_system_info().current_tool == 5);
        expect_slot_actions_refused(b);
        const auto assist = feed_assist_action(b);
        CHECK_FALSE(assist.enabled);
        CHECK(assist.disable_reason == "The loaded slot is not known yet");
    }
}

TEST_CASE("ACE reads connection_state from the ACEPRO driver only", "[ams][ace][acepro]") {
    AmsBackendAceTestHelper helper;
    json payload = make_ace_slot_payload("ready", 0xFF5500, "PLA");
    payload["connection_state"] = "reconnecting";
    AceTestAccess::parse_ace(helper, payload);
    REQUIRE(helper.get_test_system_info().units.size() == 1);
    CHECK(helper.get_test_system_info().units[0].connected);
}

TEST_CASE("ACE REST slots take the tool each slot names", "[ams][ace][rest_fallback][acepro]") {
    AmsBackendAceTestHelper b;

    SECTION("slots naming tools 0..3") {
        b.test_parse_slots_response(json{{"slots", make_acepro_slots_array()}});
        const auto info = b.get_test_system_info();
        REQUIRE(info.units.size() == 1);
        for (int i = 0; i < 4; ++i) {
            CHECK(info.units[0].slots[static_cast<size_t>(i)].mapped_tool == i);
        }
    }

    SECTION("slots with no tool leave the seated tool without a slot") {
        json slots = make_acepro_slots_array();
        for (auto& slot : slots) {
            slot.erase("tool");
        }
        b.test_parse_slots_response(json{{"slots", slots}});
        b.test_parse_status_response(
            json{{"model", "ACE Pro"}, {"ace_manager", json{{"current_index", 5}}}});
        CHECK(b.get_test_system_info().current_slot == -1);

        SECTION("until the slots name the tools") {
            json named = make_acepro_slots_array();
            const int tools[] = {6, 5, 4, 7};
            for (size_t i = 0; i < 4; ++i) {
                named[i]["tool"] = tools[i];
            }
            CHECK(b.test_parse_slots_response(json{{"slots", named}}));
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
            REQUIRE_FALSE(b.captured_gcodes.empty());
            CHECK(b.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=6");
        }
    }
}

TEST_CASE("ACE a repeated REST slots poll reports no change", "[ams][ace][1199]") {
    AmsBackendAceTestHelper ace;
    const json slots{{"slots", json::array({json{{"status", "ready"}, {"material", "PLA"}}})}};
    ace.test_parse_slots_response(slots);
    CHECK_FALSE(ace.test_parse_slots_response(slots));
}

TEST_CASE("ACE started backend stores an edit in lane_data", "[ams][ace][filament_slot_override]") {
    MockPrinter mock_printer;
    helix::test::RegisteredBackend<AmsBackendAce> reg(&mock_printer.api, &mock_printer.client);
    REQUIRE(reg->start().success());
    helix::ui::UpdateQueue::instance().drain();
    AceTestAccess::parse_ace(
        *reg, json{{"model", "ACE Pro"}, {"slots", json::array({json{{"status", "empty"}}})}});

    SlotInfo edit;
    edit.brand = "Polymaker";
    edit.material = "PLA";
    edit.color_rgb = 0xFF5500;
    REQUIRE(helix::test::apply_edit(*reg, 0, edit).success());
    const json stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE_FALSE(stored.is_null());
    CHECK(stored["vendor_name"] == "Polymaker");
}
