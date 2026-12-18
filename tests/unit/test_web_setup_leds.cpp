// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_leds.cpp
 * @brief Web Setup's LED settings: startup, Automatic LED Control and macro devices as
 *        LED Settings shows them, every part checked against what the page offers (its
 *        sliders' bounds, its lists, the macro editor's own check) before anything is
 *        stored, and an exact revert.
 */

#include "ui_settings_led.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/modal_answer.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "web_setup_leds.h"
#include "web_setup_settings.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using json = nlohmann::json;

namespace {

struct LedsFixture : LVGLUITestFixture {
    LedsEndpoint endpoint;
    bool on_before = false;
    int brightness_before = 0;

    LedsFixture() {
        auto& ctrl = led::LedController::instance();
        ctrl.deinit();
        ctrl.init(nullptr, nullptr);
        led::LedStripInfo s;
        s.id = "neopixel chamber_light";
        s.name = "chamber_light";
        s.backend = led::LedBackendType::NATIVE;
        s.supports_color = true;
        ctrl.native().add_strip(s);
        on_before = ctrl.get_led_on_at_start();
        brightness_before = ctrl.get_startup_brightness();
        led::LedAutoState::instance().set_strips({"neopixel chamber_light"});
    }
    ~LedsFixture() override {
        auto& ctrl = led::LedController::instance();
        ctrl.set_led_on_at_start(on_before);
        ctrl.set_startup_brightness(brightness_before);
        ctrl.set_configured_macros({});
        ctrl.save_config();
        auto& as = led::LedAutoState::instance();
        as.set_strips({});
        as.set_mapping("idle", {});
        as.save_config();
        ctrl.deinit();
    }

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint.handle(route, body);
        status = r.status;
        return json::parse(r.body, nullptr, false);
    }

    static json lamp(const std::string& name = "Lamp") {
        return {{"name", name}, {"type", "on_off"}, {"on", "LIGHTS_ON"}, {"off", "LIGHTS_OFF"}};
    }
};

} // namespace

TEST_CASE_METHOD(LedsFixture, "web leds: GET carries the page's bounds, states and devices",
                 "[web_setup][web_leds]") {
    int status = 0;
    const json j = call(SetupRoute::GetLeds, "", status);
    REQUIRE(status == 200);
    // The bounds the page's own slider row declares.
    for (const XmlSettingRow& r : scan_page_rows(read_ui_xml, "led_settings_overlay")) {
        if (r.row == "row_startup_brightness") {
            CHECK(j["startup"]["min"] == text_io::parse_int<int>(r.min).value_or(-1));
            CHECK(j["startup"]["max"] == text_io::parse_int<int>(r.max).value_or(-1));
        }
    }
    CHECK(j["auto"]["states"].size() == settings::led_state_rows().size());
    CHECK(j["auto"]["devices"].size() == 1);
    // The macro editor's own words, from its form: each field's label, the three types.
    const json& words = j["macro_devices"]["words"];
    for (const char* field : {"macro_name_input", "macro_type_dropdown", "macro_on_text",
                              "macro_off_text", "macro_toggle_text", "add_preset"}) {
        CAPTURE(field);
        CHECK_FALSE(words.value(field, std::string()).empty());
    }
    CHECK(words["macro_on_text"] != words["macro_off_text"]);
    CHECK(words["types"].size() == 3);
}

TEST_CASE_METHOD(LedsFixture,
                 "web leds: a change stores through the page's functions and reverts exactly",
                 "[web_setup][web_leds]") {
    auto& ctrl = led::LedController::instance();
    const int brightness = brightness_before == 42 ? 43 : 42;
    const json body = {
        {"startup", {{"on", !on_before}, {"brightness", brightness}}},
        {"macro_devices", json::array({lamp("  Lamp  ")})},
        {"auto",
         {{"states", {{"idle", {{"type", "color"}, {"color", "#00FF00"}, {"brightness", 30}}}}}}}};
    int status = 0;
    call(SetupRoute::ApplyLeds, body.dump(), status);
    REQUIRE(status == 202);
    helix::test::answer_top_modal("btn_primary");
    REQUIRE(endpoint.confirmation() == "confirmed");
    CHECK(ctrl.get_led_on_at_start() == !on_before);
    CHECK(ctrl.get_startup_brightness() == brightness);
    REQUIRE(ctrl.configured_macros().size() == 1);
    // Trimmed as the editor's Save trims it.
    CHECK(ctrl.configured_macros()[0].display_name == "Lamp");
    const auto* idle = led::LedAutoState::instance().get_mapping("idle");
    REQUIRE(idle != nullptr);
    CHECK(idle->color == 0x00FF00);

    call(SetupRoute::RevertLeds, "", status);
    CHECK(status == 200);
    CHECK(ctrl.get_led_on_at_start() == on_before);
    CHECK(ctrl.get_startup_brightness() == brightness_before);
    CHECK(ctrl.configured_macros().empty());
    const auto* idle_after = led::LedAutoState::instance().get_mapping("idle");
    CHECK((idle_after == nullptr || idle_after->color != 0x00FF00));
}

TEST_CASE_METHOD(LedsFixture, "web leds: revert leaves what the screen changed since, and says so",
                 "[web_setup][web_leds]") {
    auto& ctrl = led::LedController::instance();
    const int brightness = brightness_before == 42 ? 43 : 42;
    const json body = {{"startup", {{"on", !on_before}, {"brightness", brightness}}}};
    int status = 0;
    call(SetupRoute::ApplyLeds, body.dump(), status);
    REQUIRE(status == 200);

    // The screen's slider moves after the POST.
    settings::apply_startup_brightness(brightness + 10);

    const json j = call(SetupRoute::RevertLeds, "", status);
    CHECK(status == 200);
    CHECK(ctrl.get_led_on_at_start() == on_before);
    CHECK(ctrl.get_startup_brightness() == brightness + 10);
    CHECK(j["changed_on_device"] == json::array({"startup.brightness"}));
}

TEST_CASE_METHOD(LedsFixture,
                 "web leds: a device the list drops leaves the targets, and revert puts both back",
                 "[web_setup][web_leds]") {
    auto& ctrl = led::LedController::instance();
    auto& as = led::LedAutoState::instance();
    settings::apply_macro_devices(
        {led::LedMacroInfo{"Lamp", led::MacroLedType::ON_OFF, "LIGHTS_ON", "LIGHTS_OFF", "", {}}});
    const std::vector<std::string> targets = {"macro:Lamp", "neopixel chamber_light"};
    as.set_strips(targets);

    int status = 0;
    call(SetupRoute::ApplyLeds, json{{"macro_devices", json::array()}}.dump(), status);
    REQUIRE(status == 200);
    CHECK(ctrl.configured_macros().empty());
    CHECK(as.strips() == std::vector<std::string>{"neopixel chamber_light"});

    call(SetupRoute::RevertLeds, "", status);
    CHECK(status == 200);
    CHECK(ctrl.configured_macros().size() == 1);
    CHECK(as.strips() == targets);
}

TEST_CASE_METHOD(LedsFixture, "web leds: anything outside the page's rules stores nothing",
                 "[web_setup][web_leds]") {
    auto& ctrl = led::LedController::instance();
    json same = lamp();
    same["off"] = "LIGHTS_ON";
    json long_macro = lamp();
    long_macro["on"] = std::string(kMaxMacroFieldChars + 1, 'A');
    json newline = lamp();
    newline["on"] = "LIGHTS_ON\nFIRMWARE_RESTART";
    json too_many = json::array();
    for (size_t i = 0; i <= kMaxMacroDevices; ++i) {
        too_many.push_back(lamp("Lamp " + std::to_string(i)));
    }
    const std::vector<std::pair<const char*, json>> refused = {
        {"an unnamed device", {{"macro_devices", json::array({lamp("   ")})}}},
        {"on and off the same", {{"macro_devices", json::array({same})}}},
        {"a macro longer than the field", {{"macro_devices", json::array({long_macro})}}},
        {"a macro of two lines", {{"macro_devices", json::array({newline})}}},
        {"too many devices", {{"macro_devices", too_many}}},
        {"a brightness past the slider",
         {{"auto", {{"states", {{"idle", {{"type", "brightness"}, {"brightness", 101}}}}}}}}},
        {"an action this printer cannot take",
         {{"auto", {{"states", {{"idle", {{"type", "wled_preset"}, {"wled_preset", 1}}}}}}}}},
        {"a device the page does not list", {{"auto", {{"strips", json::array({"neopixel x"})}}}}},
        {"a startup brightness past the row",
         {{"startup", {{"brightness", 101}}}, {"macro_devices", json::array({lamp()})}}},
    };
    int status = 0;
    for (const auto& [what, body] : refused) {
        CAPTURE(what);
        call(SetupRoute::ApplyLeds, body.dump(), status);
        CHECK(status == 400);
    }
    CHECK(ctrl.configured_macros().empty());
    CHECK_FALSE(endpoint.can_revert());
}

TEST_CASE_METHOD(LedsFixture,
                 "web leds: a new G-code line waits for Save on the printer, and only Save "
                 "stores it",
                 "[web_setup][web_leds]") {
    auto& ctrl = led::LedController::instance();
    const json body = {{"macro_devices", json::array({lamp()})}};
    int status = 0;
    const json held = call(SetupRoute::ApplyLeds, body.dump(), status);
    REQUIRE(status == 202);
    CHECK(held["lines"] == json::array({"LIGHTS_ON", "LIGHTS_OFF"}));
    CHECK(ctrl.configured_macros().empty());
    // The printer shows the exact lines it is asked to store.
    const std::string asked = helix::test::top_modal_text();
    CHECK(asked.find("LIGHTS_ON") != std::string::npos);
    CHECK(asked.find("LIGHTS_OFF") != std::string::npos);
    CHECK(call(SetupRoute::GetLeds, "", status)["confirm"] == "waiting");
    call(SetupRoute::ApplyLeds, body.dump(), status);
    CHECK(status == 409);
    CHECK_FALSE(endpoint.can_revert());

    helix::test::answer_top_modal("btn_primary");
    CHECK(endpoint.confirmation() == "confirmed");
    REQUIRE(ctrl.configured_macros().size() == 1);
    CHECK(ctrl.configured_macros()[0].on_macro == "LIGHTS_ON");
}

TEST_CASE_METHOD(LedsFixture, "web leds: a declined or dismissed question stores nothing",
                 "[web_setup][web_leds]") {
    auto& ctrl = led::LedController::instance();
    const bool decline = GENERATE(true, false);
    CAPTURE(decline);
    const json body = {{"startup", {{"on", !on_before}}}, {"macro_devices", json::array({lamp()})}};
    int status = 0;
    call(SetupRoute::ApplyLeds, body.dump(), status);
    REQUIRE(status == 202);
    if (decline) {
        helix::test::answer_top_modal("btn_secondary");
    } else {
        helix::test::dismiss_top_modal();
    }
    CHECK(endpoint.confirmation() == "declined");
    CHECK(ctrl.configured_macros().empty());
    CHECK(ctrl.get_led_on_at_start() == on_before);
    CHECK_FALSE(endpoint.can_revert());
}

TEST_CASE_METHOD(LedsFixture, "web leds: lines the stored devices already hold need no question",
                 "[web_setup][web_leds]") {
    settings::apply_macro_devices(
        {led::LedMacroInfo{"Lamp", led::MacroLedType::ON_OFF, "LIGHTS_ON", "LIGHTS_OFF", "", {}}});
    int status = 0;
    call(SetupRoute::ApplyLeds, json{{"macro_devices", json::array({lamp("Desk")})}}.dump(),
         status);
    CHECK(status == 200);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(led::LedController::instance().configured_macros()[0].display_name == "Desk");
}

namespace {

/// A printer that records the G-code it is sent, with Automatic LED Control watching it.
struct LedsLiveFixture : LVGLUITestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    LedsEndpoint endpoint;

    LedsLiveFixture() {
        led::LedAutoState::instance().deinit();
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        auto& ctrl = led::LedController::instance();
        ctrl.deinit();
        ctrl.init(api.get(), &client);
        led::LedStripInfo s;
        s.id = "neopixel chamber_light";
        s.name = "chamber_light";
        s.backend = led::LedBackendType::NATIVE;
        s.supports_color = true;
        ctrl.native().add_strip(s);
        settings::apply_macro_devices(
            {led::LedMacroInfo{"Lamp", led::MacroLedType::TOGGLE, "", "", "LAMP_TOGGLE", {}}});
        auto& as = led::LedAutoState::instance();
        as.init(state);
        as.set_strips({"neopixel chamber_light"});
        as.set_enabled(true);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        client.clear_gcode_script_history();
    }
    ~LedsLiveFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        auto& as = led::LedAutoState::instance();
        as.set_enabled(false);
        as.set_strips({});
        as.set_mapping("idle", {});
        as.set_mapping("heating", {});
        as.save_config();
        as.deinit();
        settings::apply_macro_devices({});
        led::LedController::instance().deinit();
    }

    long toggles() const {
        const auto& history = client.gcode_script_history();
        return std::count_if(history.begin(), history.end(), [](const std::string& g) {
            return g.find("LAMP_TOGGLE") != std::string::npos;
        });
    }
};

} // namespace

TEST_CASE_METHOD(LedsLiveFixture,
                 "web leds: a POST and its revert each run the current state's action once",
                 "[web_setup][web_leds]") {
    const json toggle = {{"type", "macro"}, {"macro", "LAMP_TOGGLE"}};
    const json body = {{"auto",
                        {{"strips", json::array({"neopixel chamber_light"})},
                         {"states", {{"idle", toggle}, {"heating", toggle}}}}}};
    const SetupReply r = endpoint.handle(SetupRoute::ApplyLeds, body.dump());
    REQUIRE(r.status == 200);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(toggles() == 1);

    // The revert puts idle back to what it was: its action runs once, the toggle not at all.
    client.clear_gcode_script_history();
    REQUIRE(endpoint.handle(SetupRoute::RevertLeds, "").status == 200);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(toggles() == 0);
}
