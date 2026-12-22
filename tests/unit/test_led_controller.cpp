// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/observer_guard.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "led/led_controller.h"
#include "led/led_device_page.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

/// The fixture-less TEST_CASEs below drive LedController::init(), whose
/// connection-state observer defers its first notification through the
/// UpdateQueue, and set_power()/toggle_power() paths that defer
/// LedController::led_cmd_settled. With no fixture they returned with that work
/// still queued and handed it to whichever test drained next
/// (prestonbrown/helixscreen#1167). The drain sits in the derived destructor body
/// so it runs while the controller and its subjects are still alive, before
/// HelixTestFixture's own teardown.
struct LedControllerFixture : public HelixTestFixture {
    ~LedControllerFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        // A discovery over a saved selection stages the light selection; later
        // tests must see a config that has not migrated yet.
        auto* cfg = Config::get_instance();
        cfg->set(cfg->df() + "leds/auto_state/strips", nlohmann::json());
        cfg->set(cfg->df() + "leds/light_button_pending", nlohmann::json());
        cfg->set(cfg->df() + "leds/selected_strips", nlohmann::json());
    }
};

/// The controller initialized without an API for one case, and deinitialized after.
struct InitedLedControllerFixture : public LedControllerFixture {
    helix::led::LedController& ctrl = helix::led::LedController::instance();
    InitedLedControllerFixture() {
        ctrl.deinit();
        ctrl.init(nullptr, nullptr);
    }
    ~InitedLedControllerFixture() override {
        ctrl.deinit();
    }
};

TEST_CASE_METHOD(InitedLedControllerFixture, "LedController has_any_backend empty", "[led]") {
    REQUIRE(!ctrl.has_any_backend());
    REQUIRE(ctrl.available_backends().empty());
}

TEST_CASE_METHOD(LedControllerFixture,
                 "LedController discover_from_hardware populates native backend", "[led]") {
    // Use PrinterDiscovery to populate
    helix::PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array(
        {"neopixel chamber_light", "dotstar status_led", "led case_light", "extruder"});
    discovery.parse_objects(objects);

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    ctrl.discover_from_hardware(discovery);

    REQUIRE(ctrl.has_any_backend());
    REQUIRE(ctrl.native().is_available());
    REQUIRE(ctrl.native().strips().size() == 3);

    // Check strip details
    auto& strips = ctrl.native().strips();
    REQUIRE(strips[0].id == "neopixel chamber_light");
    REQUIRE(strips[0].name == "Chamber Light");
    REQUIRE(strips[0].supports_color == true);
    REQUIRE(strips[0].supports_white == true);

    REQUIRE(strips[1].id == "dotstar status_led");
    REQUIRE(strips[1].name == "Status LED");
    // Addressable strips have color at discovery; a dotstar has no W channel.
    REQUIRE(strips[1].supports_color == true);
    REQUIRE(strips[1].supports_white == false);

    REQUIRE(strips[2].id == "led case_light");
    REQUIRE(strips[2].name == "Case Light");
    // Generic [led] is fail-closed to white-only at discovery (no color picker)
    // until the configfile parse proves RGB pins exist.
    REQUIRE(strips[2].supports_color == false);
    REQUIRE(strips[2].supports_white == true);

    // Other backends should be empty
    REQUIRE(!ctrl.effects().is_available());
    REQUIRE(!ctrl.wled().is_available());
    REQUIRE(!ctrl.macro().is_available());

    auto backends = ctrl.available_backends();
    REQUIRE(backends.size() == 1);
    REQUIRE(backends[0] == helix::led::LedBackendType::NATIVE);

    ctrl.deinit();
}

TEST_CASE_METHOD(LedControllerFixture, "LedController deinit clears all backends", "[led]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    // Add some data
    helix::led::LedStripInfo strip;
    strip.name = "Test";
    strip.id = "neopixel test";
    strip.backend = helix::led::LedBackendType::NATIVE;
    strip.supports_color = true;
    strip.supports_white = false;
    ctrl.native().add_strip(strip);

    helix::led::LedEffectInfo effect;
    effect.name = "led_effect test";
    effect.display_name = "Test";
    effect.icon_hint = "auto_awesome";
    ctrl.effects().add_effect(effect);

    REQUIRE(ctrl.has_any_backend());

    ctrl.deinit();

    REQUIRE(!ctrl.has_any_backend());
    REQUIRE(ctrl.native().strips().empty());
    REQUIRE(ctrl.effects().effects().empty());
}

TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController: apply_startup_preference does nothing when disabled",
                 "[led][controller]") {
    ctrl.set_led_on_at_start(false);
    // set_startup_brightness() also moves last_brightness, so move it back after.
    ctrl.set_startup_brightness(40);
    ctrl.set_last_brightness(100);
    const int before = ctrl.last_brightness();

    ctrl.apply_startup_preference({"neopixel a"});

    // Disabled: the startup brightness is not applied.
    REQUIRE(ctrl.last_brightness() == before);
}

TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController: the selectable strips, their backends and the first one picked",
                 "[led][controller]") {
    using helix::led::LedBackendType;
    REQUIRE(ctrl.first_available_strip().empty());

    // A PRESET macro is listed but never selectable or picked.
    helix::led::LedMacroInfo party;
    party.display_name = "Party Mode";
    party.type = helix::led::MacroLedType::PRESET;
    helix::led::LedMacroInfo cabinet;
    cabinet.display_name = "Cabinet Light";
    cabinet.type = helix::led::MacroLedType::ON_OFF;
    cabinet.on_macro = "LIGHTS_ON";
    cabinet.off_macro = "LIGHTS_OFF";
    helix::led::LedMacroInfo desk;
    desk.display_name = "Desk Lamp";
    desk.type = helix::led::MacroLedType::TOGGLE;
    desk.toggle_macro = "TOGGLE_DESK";
    ctrl.macro().add_macro(cabinet);
    ctrl.set_configured_macros({party, cabinet, desk});
    CHECK(ctrl.first_available_strip() == "macro:Cabinet Light");

    // WLED is preferred over a macro, and a native strip over both.
    helix::led::LedStripInfo wled;
    wled.id = "wled_printer_led";
    wled.backend = LedBackendType::WLED;
    ctrl.wled().add_strip(wled);
    CHECK(ctrl.first_available_strip() == "wled_printer_led");
    helix::led::LedStripInfo native;
    native.id = "neopixel chamber_light";
    native.backend = LedBackendType::NATIVE;
    ctrl.native().add_strip(native);
    CHECK(ctrl.first_available_strip() == "neopixel chamber_light");

    const auto strips = ctrl.all_selectable_strips();
    REQUIRE(strips.size() == 4);
    CHECK(strips[0].id == "neopixel chamber_light");
    CHECK(strips[1].id == "wled_printer_led");
    CHECK(strips[2].id == "macro:Cabinet Light");
    CHECK(strips[2].backend == LedBackendType::MACRO);
    CHECK(strips[3].id == "macro:Desk Lamp");

    // A macro resolves with or without its prefix, and an id nothing owns not at all.
    CHECK(ctrl.backend_for_strip("neopixel chamber_light") == LedBackendType::NATIVE);
    CHECK(ctrl.backend_for_strip("wled_printer_led") == LedBackendType::WLED);
    CHECK(ctrl.backend_for_strip("macro:Cabinet Light") == LedBackendType::MACRO);
    CHECK(ctrl.backend_for_strip("Cabinet Light") == LedBackendType::MACRO);
    CHECK_FALSE(ctrl.backend_for_strip("unknown_strip").has_value());
}

TEST_CASE_METHOD(LedControllerFixture, "MacroBackend: only an ON_OFF macro has a readable state",
                 "[led][macro]") {
    helix::led::MacroBackend backend;
    helix::led::LedMacroInfo on_off;
    on_off.display_name = "Cabinet Light";
    on_off.type = helix::led::MacroLedType::ON_OFF;
    backend.add_macro(on_off);
    helix::led::LedMacroInfo toggle;
    toggle.display_name = "Desk Lamp";
    toggle.type = helix::led::MacroLedType::TOGGLE;
    backend.add_macro(toggle);

    CHECK(backend.has_known_state("Cabinet Light"));
    CHECK_FALSE(backend.has_known_state("Desk Lamp"));
    CHECK_FALSE(backend.has_known_state("No Such Macro"));
    backend.clear();
    CHECK_FALSE(backend.has_known_state("Cabinet Light"));
}

TEST_CASE_METHOD(LedControllerFixture, "OutputPinBackend: a status frame sets a known pin's value",
                 "[led][output_pin]") {
    helix::led::OutputPinBackend backend;
    helix::led::LedStripInfo pin;
    pin.id = "output_pin test_led";
    pin.is_pwm = true;
    backend.add_pin(pin);
    CHECK(backend.get_value(pin.id) == Catch::Approx(0.0));

    backend.update_from_status(
        {{"output_pin test_led", {{"value", 0.75}}}, {"output_pin other_led", {{"value", 0.42}}}});
    CHECK(backend.get_value(pin.id) == Catch::Approx(0.75));
    CHECK(backend.brightness_pct(pin.id) == 75);
    CHECK(backend.get_value("output_pin other_led") == Catch::Approx(0.0));
    backend.update_from_status({{"output_pin test_led", {{"value", 0.0}}}});
    CHECK(backend.get_value(pin.id) == Catch::Approx(0.0));

    CHECK(backend.is_pwm(pin.id));
    backend.set_pin_pwm(pin.id, false);
    CHECK_FALSE(backend.is_pwm(pin.id));
}

TEST_CASE_METHOD(LedControllerFixture, "OutputPinBackend: no API safety", "[led][output_pin]") {
    helix::led::OutputPinBackend backend;
    std::vector<std::string> errors;
    auto on_error = [&errors](const std::string& e) { errors.push_back(e); };

    // With no API every command reports an error instead of sending.
    backend.set_value("output_pin test", 0.5, nullptr, on_error);
    backend.turn_on("output_pin test", nullptr, on_error);
    backend.turn_off("output_pin test", nullptr, on_error);
    backend.set_brightness("output_pin test", 50, nullptr, on_error);

    REQUIRE(errors.size() == 4);
    for (const auto& e : errors) {
        CHECK(e.find("no API") != std::string::npos);
    }
}

TEST_CASE_METHOD(LedControllerFixture, "LedController: version observer fires on bump",
                 "[led][version]") {
    lv_init_safe();

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    int before = lv_subject_get_int(ctrl.get_led_config_version_subject());

    int user_data[2] = {0, -1}; // [count, last_value]
    auto cb = [](lv_observer_t* observer, lv_subject_t* subject) {
        int* count_ptr = static_cast<int*>(lv_observer_get_user_data(observer));
        int* value_ptr = count_ptr + 1;
        (*count_ptr)++;
        *value_ptr = lv_subject_get_int(subject);
    };

    lv_observer_t* obs =
        lv_subject_add_observer(ctrl.get_led_config_version_subject(), cb, user_data);

    // LVGL auto-fires on add
    REQUIRE(user_data[0] == 1);
    REQUIRE(user_data[1] == before);

    helix::PrinterDiscovery discovery;
    ctrl.discover_from_hardware(discovery);
    REQUIRE(user_data[0] >= 2);
    REQUIRE(user_data[1] > before);

    lv_observer_delete(obs);
    ctrl.deinit();
}

// Preset LED name vs firmware mismatch (issue #360)

TEST_CASE_METHOD(
    LedControllerFixture,
    "LedController: a legacy selection naming a missing strip is not the chamber light",
    "[led][controller]") {
    // A preset's LED name the firmware does not have. No discovered strip uses a
    // chamber-light spelling, so only the fallback decides the chamber light.
    auto* cfg = Config::get_instance();
    cfg->set(cfg->df() + "leds/selected_strips", nlohmann::json::array({"neopixel ghost"}));

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    helix::PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array({"neopixel sb_leds", "extruder"});
    discovery.parse_objects(objects);
    ctrl.discover_from_hardware(discovery);

    REQUIRE(ctrl.chamber_light() == "neopixel sb_leds");
    REQUIRE(ctrl.light_targets("") == std::vector<std::string>{"neopixel sb_leds"});

    ctrl.deinit();
}

TEST_CASE_METHOD(LedControllerFixture,
                 "LedController: an output_pin-only printer's light targets that pin",
                 "[led][controller]") {
    // K2 Plus / K1C: the only LED is `[output_pin LED]`, and the light has to reach it.
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    helix::PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array({"output_pin LED", "extruder"});
    discovery.parse_objects(objects);
    ctrl.discover_from_hardware(discovery);

    REQUIRE(ctrl.light_targets("") == std::vector<std::string>{"output_pin LED"});
    REQUIRE(lv_subject_get_int(ctrl.get_led_controllable_subject()) == 1);

    ctrl.deinit();
}

TEST_CASE_METHOD(LedControllerFixture,
                 "LedController: led_controllable reflects whether a chamber light resolves",
                 "[led][controller][led_controllable]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    auto* subj = ctrl.get_led_controllable_subject();
    REQUIRE(subj != nullptr);

    // No devices at all → 0
    REQUIRE(lv_subject_get_int(subj) == 0);

    // A PRESET macro is listed but cannot be switched: still no chamber light
    helix::led::LedMacroInfo party;
    party.display_name = "Party";
    party.type = helix::led::MacroLedType::PRESET;
    party.presets = {"LED_PARTY"};
    ctrl.set_configured_macros({party});
    REQUIRE(ctrl.chamber_light().empty());
    REQUIRE(lv_subject_get_int(subj) == 0);

    // A switchable macro device flips it to 1; removing it flips it back
    helix::led::LedMacroInfo lamp;
    lamp.display_name = "Lamp";
    lamp.type = helix::led::MacroLedType::TOGGLE;
    lamp.toggle_macro = "LAMP_TOGGLE";
    ctrl.set_configured_macros({lamp});
    REQUIRE(ctrl.chamber_light() == "macro:Lamp");
    REQUIRE(lv_subject_get_int(subj) == 1);
    ctrl.set_configured_macros({});
    REQUIRE(lv_subject_get_int(subj) == 0);

    // Discovery of an output_pin-only printer (K2 Plus / K1C) flips it to 1
    helix::PrinterDiscovery discovery;
    nlohmann::json objects = nlohmann::json::array({"output_pin LED", "extruder"});
    discovery.parse_objects(objects);
    ctrl.discover_from_hardware(discovery);

    REQUIRE(lv_subject_get_int(subj) == 1);

    ctrl.deinit();
}

// Mock-API fixture for tests that verify actual color values sent

namespace {
/// The strip setup_controller_with_strip() adds by default.
const std::string kChamber = "neopixel chamber";
} // namespace

struct LedMockApiFixture : public HelixTestFixture {
    MoonrakerClientMock mock_client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> mock_api;

    LedMockApiFixture() {
        state.init_subjects(false);
        // Also init the global singleton that LedController::init() observes for
        // connection-state changes (get_printer_state() != this->state).
        get_printer_state().init_subjects(false);
        mock_api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    ~LedMockApiFixture() {
        auto& ctrl = helix::led::LedController::instance();
        // ORDERING: deinit() (which resets conn_observer_) MUST precede deinit_subjects()
        // (which frees the connection-state subject conn_observer_ is observing).
        ctrl.deinit();
        get_printer_state().deinit_subjects();
    }

    static bool chamber_on() {
        return helix::led::LedController::instance().device_state(kChamber).power ==
               helix::led::PowerState::On;
    }

    void setup_controller_with_strip(const std::string& strip_id = "neopixel chamber") {
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);

        helix::led::LedStripInfo strip;
        strip.name = "Chamber";
        strip.id = strip_id;
        strip.backend = helix::led::LedBackendType::NATIVE;
        strip.supports_color = true;
        strip.supports_white = false;
        ctrl.native().add_strip(strip);
    }

    void setup_controller_with_rgbw_strip(const std::string& strip_id = "neopixel chamber") {
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);

        helix::led::LedStripInfo strip;
        strip.name = "Chamber";
        strip.id = strip_id;
        strip.backend = helix::led::LedBackendType::NATIVE;
        strip.supports_color = true;
        strip.supports_white = true;
        ctrl.native().add_strip(strip);
    }
};

// The last look (color, white channel, brightness) is what power-on and a
// brightness change send, scaled by the brightness; an all-zero look falls back
// to full white so power-on never emits an off state.
TEST_CASE_METHOD(LedMockApiFixture, "LedController: power-on and brightness send the saved look",
                 "[led][controller][regression][rgbw]") {
    enum class Op { PowerOn, Toggle, Brightness };
    enum class Strip { Rgb, Rgbw, WhiteOnly };
    struct Row {
        const char* label;
        Strip strip;
        uint32_t color;
        double white;   // < 0: left unset
        int brightness; // < 0: left unset
        Op op;
        int op_brightness;
        double r, g, b;
        double w; // < 0: not checked
    };
    const Row rows[] = {
        {"white at 50%", Strip::Rgb, 0xFFFFFF, -1, 50, Op::PowerOn, 0, 0.5, 0.5, 0.5, -1},
        {"red at 100%", Strip::Rgb, 0xFF0000, -1, 100, Op::PowerOn, 0, 1.0, 0.0, 0.0, -1},
        {"blue at 80%", Strip::Rgb, 0x0000FF, -1, 80, Op::PowerOn, 0, 0.0, 0.0, 0.8, -1},
        {"toggle on, white at 50%", Strip::Rgb, 0xFFFFFF, -1, 50, Op::Toggle, 0, 0.5, 0.5, 0.5, -1},
        {"gold at brightness 100", Strip::Rgb, 0xFFD700, -1, -1, Op::Brightness, 100, 1.0, 0.843,
         0.0, -1},
        {"red at brightness 50", Strip::Rgb, 0xFF0000, -1, -1, Op::Brightness, 50, 0.5, 0.0, 0.0,
         -1},
        {"RGBW white channel at 80%", Strip::Rgbw, 0x000000, 1.0, 80, Op::PowerOn, 0, 0.0, 0.0, 0.0,
         0.8},
        {"RGBW white channel at brightness 50", Strip::Rgbw, 0x000000, 1.0, -1, Op::Brightness, 50,
         0.0, 0.0, 0.0, 0.5},
        {"RGBW half white at 80%", Strip::Rgbw, 0x000000, 0.5, 80, Op::PowerOn, 0, 0.0, 0.0, 0.0,
         0.4},
        {"grey at 50%, no white", Strip::Rgb, 0x808080, 0.0, 50, Op::PowerOn, 0, 0.25, 0.25, 0.25,
         0.0},
        {"all-zero look powers on full white", Strip::Rgb, 0, 0.0, 0, Op::PowerOn, 0, 1.0, 1.0, 1.0,
         -1},
        {"all-zero look at brightness 75", Strip::Rgb, 0, 0.0, 50, Op::Brightness, 75, 0.75, 0.75,
         0.75, -1},
        {"W-only look lights RGB white", Strip::Rgb, 0, 1.0, 100, Op::PowerOn, 0, 1.0, 1.0, 1.0,
         0.0},
        {"W-only look dimmed on RGB", Strip::Rgb, 0, 1.0, 100, Op::Brightness, 50, 0.5, 0.5, 0.5,
         0.0},
        {"red on a white-only strip is its level", Strip::WhiteOnly, 0xFF0000, 0.0, 60, Op::PowerOn,
         0, 0.0, 0.0, 0.0, 0.6},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.label) {
            if (row.strip == Strip::Rgbw) {
                setup_controller_with_rgbw_strip();
            } else {
                setup_controller_with_strip();
            }
            auto& ctrl = helix::led::LedController::instance();
            std::string id = kChamber;
            if (row.strip == Strip::WhiteOnly) {
                helix::led::LedStripInfo lamp;
                lamp.id = id = "led lamp";
                lamp.backend = helix::led::LedBackendType::NATIVE;
                lamp.supports_white = true;
                lamp.supports_color = false;
                ctrl.native().add_strip(lamp);
            }
            ctrl.set_last_color(row.color);
            if (row.white >= 0) {
                ctrl.set_last_white(row.white);
            }
            if (row.brightness >= 0) {
                ctrl.set_last_brightness(row.brightness);
            }
            switch (row.op) {
            case Op::PowerOn:
                ctrl.set_power({id}, true);
                break;
            case Op::Toggle:
                ctrl.set_power({id}, false);
                ctrl.toggle_power({id});
                break;
            case Op::Brightness:
                ctrl.set_brightness({id}, row.op_brightness);
                break;
            }
            CHECK(ctrl.device_state(id).power == helix::led::PowerState::On);
            auto color = ctrl.native().get_strip_color(id);
            CHECK(color.r == Catch::Approx(row.r).margin(0.01));
            CHECK(color.g == Catch::Approx(row.g).margin(0.01));
            CHECK(color.b == Catch::Approx(row.b).margin(0.01));
            if (row.w >= 0) {
                CHECK(color.w == Catch::Approx(row.w).margin(0.01));
            }
        }
    }
}

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: apply_startup_preference uses startup_brightness with last_color",
                 "[led][controller]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();

    ctrl.set_led_on_at_start(true);
    ctrl.set_last_color(0xFF6B35); // Orange
    ctrl.set_startup_brightness(80);

    ctrl.apply_startup_preference(ctrl.light_targets(""));
    REQUIRE(chamber_on());

    // #FF6B35 at 80%.
    const auto color = ctrl.native().get_strip_color("neopixel chamber");
    CHECK(color.r == Catch::Approx(0.8).margin(0.01));
    CHECK(color.g == Catch::Approx(0.336).margin(0.01));
}

// "LED on at start" means AT START — not on every rediscovery
//
// notify_klippy_ready re-triggers the connected callback unconditionally, and the
// tail of that callback calls apply_startup_preference(). printer_discovery also
// re-runs LedController::init() on every discovery. So a user who turned the
// lights off and then restarted Klipper (FIRMWARE_RESTART, M112, a klippy crash)
// got them switched back on behind their back.

namespace {

/// Put both PrinterStates in the state a real dispatch needs. execute_gcode()
/// refuses gcode outright while Klipper is halted, and MoonrakerAPI reads the
/// PrinterState it was constructed with (the fixture's own instance, which
/// defaults to SHUTDOWN) — without this, nothing reaches the mock wire and any
/// "no gcode was sent" assertion passes for the wrong reason.
void make_led_dispatch_real(helix::PrinterState& api_state) {
    api_state.set_klippy_state_sync(helix::KlippyState::READY);
    auto& ps = get_printer_state();
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(helix::ConnectionState::CONNECTED));
    ps.set_klippy_state_sync(helix::KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain();
}

/// Count SET_LED commands that actually hit the mock wire.
size_t count_set_led(const std::vector<std::string>& history) {
    size_t n = 0;
    for (const auto& script : history) {
        if (script.find("SET_LED") != std::string::npos)
            ++n;
    }
    return n;
}

} // namespace

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: startup preference applies once, not on every rediscovery",
                 "[led][controller][regression]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    make_led_dispatch_real(state);

    ctrl.set_led_on_at_start(true);
    ctrl.set_last_color(0xFFFFFF);
    ctrl.set_startup_brightness(80);

    // --- First discovery completes: the preference applies, lights come up. ---
    mock_client.clear_gcode_script_history();
    ctrl.apply_startup_preference(ctrl.light_targets(""));
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(chamber_on());
    // Assert on the wire, not just the flag: a SET_LED really went to Klipper.
    REQUIRE(count_set_led(mock_client.gcode_script_history()) == 1);
    REQUIRE(ctrl.native().get_strip_color("neopixel chamber").r == Catch::Approx(0.8).margin(0.01));

    // --- The user turns the lights off. ---
    ctrl.set_power({kChamber}, false);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(chamber_on());
    REQUIRE(ctrl.native().get_strip_color("neopixel chamber").r == Catch::Approx(0.0).margin(0.01));

    // --- Klipper restarts. Moonraker itself never went away, so
    // notify_klippy_ready re-fires the connected callback → full rediscovery.
    // printer_discovery re-runs init() WITHOUT a deinit(); init()'s load_config()
    // restores the persisted preference (stood in for here by the explicit
    // setters — the values are written by save_config).
    mock_client.clear_gcode_script_history();
    ctrl.init(mock_api.get(), &mock_client);
    ctrl.set_led_on_at_start(true);
    ctrl.set_startup_brightness(80);
    make_led_dispatch_real(state);

    // ...and the connected callback calls apply_startup_preference() again.
    ctrl.apply_startup_preference(ctrl.light_targets(""));
    helix::ui::UpdateQueue::instance().drain();

    // The user's OFF has to survive the restart: startup already happened.
    CHECK(count_set_led(mock_client.gcode_script_history()) == 0);
    CHECK_FALSE(chamber_on());
    CHECK(ctrl.native().get_strip_color("neopixel chamber").r == Catch::Approx(0.0).margin(0.01));
}

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: startup preference still fires when strips arrive late",
                 "[led][controller][regression]") {
    // The guard must not burn its one shot on a discovery that had no strips to
    // act on — WLED strips are discovered asynchronously, so the first
    // discovery-complete callback can legitimately find no light at all.
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(mock_api.get(), &mock_client);
    make_led_dispatch_real(state);

    ctrl.set_led_on_at_start(true);
    ctrl.set_last_color(0xFFFFFF);
    ctrl.set_startup_brightness(80);

    // First discovery: no light yet — no-op, and no shot spent.
    REQUIRE(ctrl.light_targets("").empty());
    ctrl.apply_startup_preference(ctrl.light_targets(""));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(chamber_on());

    // Strips show up on the next pass.
    helix::led::LedStripInfo strip;
    strip.name = "Chamber";
    strip.id = "neopixel chamber";
    strip.backend = helix::led::LedBackendType::NATIVE;
    strip.supports_color = true;
    ctrl.native().add_strip(strip);

    mock_client.clear_gcode_script_history();
    ctrl.apply_startup_preference(ctrl.light_targets(""));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(chamber_on());
    CHECK(count_set_led(mock_client.gcode_script_history()) == 1);
}

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: switching printers re-arms the startup preference",
                 "[led][controller][regression]") {
    // A printer switch runs PrinterSession::tear_down_printer_state() (which calls
    // LedController::deinit()) followed by a fresh init — that is a genuine
    // startup for the new printer, so the preference must apply again.
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    make_led_dispatch_real(state);

    ctrl.set_led_on_at_start(true);
    ctrl.set_last_color(0xFFFFFF);
    ctrl.set_startup_brightness(80);
    ctrl.apply_startup_preference(ctrl.light_targets(""));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(chamber_on());

    ctrl.set_power({kChamber}, false);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(chamber_on());

    // Printer switch: teardown + re-init.
    setup_controller_with_strip();
    ctrl.set_led_on_at_start(true);
    ctrl.set_last_color(0xFFFFFF);
    ctrl.set_startup_brightness(80);
    make_led_dispatch_real(state);

    mock_client.clear_gcode_script_history();
    ctrl.apply_startup_preference(ctrl.light_targets(""));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(chamber_on());
    CHECK(count_set_led(mock_client.gcode_script_history()) == 1);
}

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: last_white persists through save_config/load_config round-trip",
                 "[led][controller][regression][rgbw]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();

    ctrl.set_last_color(0x123456);
    ctrl.set_last_brightness(42);
    ctrl.set_last_white(0.5);

    ctrl.save_config();

    // Clobber in-memory state, then reload from config
    ctrl.set_last_white(0.0);
    REQUIRE(ctrl.last_white() == Catch::Approx(0.0));

    ctrl.load_config();
    REQUIRE(ctrl.last_white() == Catch::Approx(0.5).margin(0.001));
}

// The command-in-flight counter greys the light buttons until each send settles.
TEST_CASE_METHOD(LedMockApiFixture, "LedController: in-flight counts up on send and back on ACK",
                 "[led][controller][inflight]") {
    struct Row {
        const char* name;
        std::vector<std::string> ids;
        bool error;
    };
    const Row rows[] = {
        {"native", {"neopixel a"}, false},
        {"native, error reply", {"neopixel a"}, true},
        {"two devices at once", {"neopixel a", "neopixel b"}, false},
        {"WLED", {"wled_printer_led"}, false},
    };
    auto& ctrl = helix::led::LedController::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);
        for (const char* id : {"neopixel a", "neopixel b"}) {
            helix::led::LedStripInfo strip;
            strip.id = id;
            strip.backend = helix::led::LedBackendType::NATIVE;
            strip.supports_color = true;
            ctrl.native().add_strip(strip);
        }
        helix::led::LedStripInfo wled;
        wled.id = "wled_printer_led";
        wled.backend = helix::led::LedBackendType::WLED;
        ctrl.wled().add_strip(wled);
        if (row.error) {
            mock_client.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "forced timeout",
                                               "SET_LED");
        }
        lv_subject_t* s = ctrl.get_led_command_in_flight_subject();

        ctrl.set_power(row.ids, true);
        CHECK(lv_subject_get_int(s) == 1);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(lv_subject_get_int(s) == 0);
        CHECK_FALSE(ctrl.light_command_in_flight());
    }
}

// A Klippy restart leaves the Moonraker WebSocket UP (#1129)
//
// printer_connection_state only tracks the Moonraker WebSocket, so a Klipper
// restart never moves it off CONNECTED. The klippy-state observer is the safety net for any
// dispatch that leaks its settle callback.

namespace {

/// Arrange the #1129 wedge: Moonraker CONNECTED, then dispatch an LED command whose
/// RPC response is dropped so the settle callback never fires. Leaves
/// in_flight_count_ pinned at 1 with a fully drained UpdateQueue.
/// @p global_klippy is the klippy state the LedController sees at dispatch time.
void wedge_in_flight_led_command(helix::PrinterState& api_state, MoonrakerClientMock& mock_client,
                                 helix::KlippyState global_klippy = helix::KlippyState::READY) {
    // execute_gcode() refuses gcode outright while Klipper is halted, and the API
    // reads the PrinterState it was constructed with (the fixture's own instance),
    // which defaults to SHUTDOWN. Make the dispatch actually reach the wire.
    api_state.set_klippy_state_sync(helix::KlippyState::READY);

    // The LedController observes the GLOBAL PrinterState, not the API's.
    auto& ps = get_printer_state();
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(helix::ConnectionState::CONNECTED));
    ps.set_klippy_state_sync(global_klippy);
    helix::ui::UpdateQueue::instance().drain();

    // The RPC goes out; the response never comes back. Neither on_success nor
    // on_error ever runs, so note_command_settled() is never reached.
    mock_client.force_next_gcode_dropped_response("SET_LED");
    helix::led::LedController::instance().set_power({kChamber}, true);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: a disconnect or Klippy leaving READY clears in-flight (#1129)",
                 "[led][controller][inflight]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    lv_subject_t* s = ctrl.get_led_command_in_flight_subject();
    auto& ps = get_printer_state();

    wedge_in_flight_led_command(state, mock_client);
    REQUIRE(lv_subject_get_int(s) == 1);

    SECTION("Moonraker disconnects") {
        lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(helix::ConnectionState::DISCONNECTED));
    }
    // Klippy restarting leaves the WebSocket up, so the connection state never moves.
    SECTION("M112 shutdown") {
        ps.set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
    }
    SECTION("klippy error") {
        ps.set_klippy_state_sync(helix::KlippyState::ERROR);
    }
    SECTION("FIRMWARE_RESTART startup") {
        ps.set_klippy_state_sync(helix::KlippyState::STARTUP);
    }

    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(s) == 0);
    CHECK_FALSE(ctrl.light_command_in_flight());
}

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: Klippy coming back READY does not clear an in-flight command",
                 "[led][controller][inflight]") {
    // The new observer must fire only on a READY *exit*. A klippy transition INTO
    // READY (recovery finished) must leave a genuinely in-flight toggle greyed out,
    // or the button un-greys before its command has landed.
    // Note: lv_subject_set_int() uses notify_if_changed, so this has to be a real
    // value transition — re-asserting the same value notifies nobody and would make
    // this test vacuous.
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    lv_subject_t* s = ctrl.get_led_command_in_flight_subject();
    auto& ps = get_printer_state();

    wedge_in_flight_led_command(state, mock_client, helix::KlippyState::SHUTDOWN);
    REQUIRE(lv_subject_get_int(s) == 1);

    ps.set_klippy_state_sync(helix::KlippyState::READY);
    REQUIRE(lv_subject_get_int(ps.network_state().get_klippy_state_subject()) ==
            static_cast<int>(helix::KlippyState::READY));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(s) == 1);
    CHECK(ctrl.light_command_in_flight());
}

// SET_LED and SET_PIN are discretionary: behind a blocking op (bed mesh, QGL, a
// manual probe) they are queued in Klipper and no reply ever comes, so the queued
// disposition itself has to settle the counter.
TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: sends queued behind a blocking op settle in-flight (#1129)",
                 "[led][controller][inflight]") {
    struct Row {
        const char* name;
        std::vector<std::string> ids;
    };
    const Row rows[] = {
        {"one strip", {"neopixel toolhead_rgb"}},
        {"two strips at once", {"led main_led", "neopixel toolhead_rgb"}},
        {"an output_pin", {"output_pin case_light"}},
    };
    auto& ctrl = helix::led::LedController::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        ctrl.deinit();
        ctrl.init(mock_api.get(), &mock_client);
        for (const char* id : {"led main_led", "neopixel toolhead_rgb"}) {
            helix::led::LedStripInfo strip;
            strip.id = id;
            strip.backend = helix::led::LedBackendType::NATIVE;
            ctrl.native().add_strip(strip);
        }
        helix::led::LedStripInfo pin;
        pin.id = "output_pin case_light";
        pin.backend = helix::led::LedBackendType::OUTPUT_PIN;
        ctrl.output_pin().add_pin(pin);

        // Both safety-net observers held open, so neither can force-clear the counter.
        auto& ps = get_printer_state();
        lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(helix::ConnectionState::CONNECTED));
        ps.set_klippy_state_sync(helix::KlippyState::READY);
        // Klippy first: its transition resets the volatile subjects set below it.
        state.set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        helix::PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, true);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(state.is_external_blocking_operation_active());
        mock_client.clear_gcode_script_history();

        mock_client.force_next_gcode_dropped_response("SET_LED");
        ctrl.toggle_power(row.ids);
        helix::ui::UpdateQueue::instance().drain();

        CHECK_FALSE(mock_client.gcode_script_history().empty());
        CHECK(lv_subject_get_int(ctrl.get_led_command_in_flight_subject()) == 0);
        CHECK_FALSE(ctrl.light_command_in_flight());
    }
}

// The + Add button appends a blank device for the editor to fill in. It keeps its
// place in the configured list and is hidden from everything else until named.
TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController: a draft macro keeps its index and is hidden until named",
                 "[led][controller][macro]") {
    helix::led::LedMacroInfo draft;
    draft.type = helix::led::MacroLedType::ON_OFF;
    ctrl.set_configured_macros({draft});
    REQUIRE(ctrl.configured_macros().size() == 1);
    CHECK(ctrl.configured_macros()[0].display_name.empty());
    CHECK(ctrl.all_selectable_strips().empty());
    CHECK(ctrl.first_available_strip().empty());
    CHECK(ctrl.macro().macros().empty());
    CHECK_FALSE(ctrl.macro().is_available());

    helix::led::LedMacroInfo named = draft;
    named.display_name = "Cabinet Light";
    named.on_macro = "LED_ON";
    named.off_macro = "LED_OFF";
    // The editor's index comes from the list's size: a compacted list points past the end.
    ctrl.set_configured_macros({named, draft});
    REQUIRE(ctrl.configured_macros().size() == 2);
    CHECK(ctrl.configured_macros()[1].display_name.empty());

    // Naming the draft makes it a real device.
    ctrl.set_configured_macros({named});
    CHECK(ctrl.macro().macros().size() == 1);
    CHECK(ctrl.macro().is_available());
    const auto strips = ctrl.all_selectable_strips();
    REQUIRE(strips.size() == 1);
    CHECK(strips[0].id == "macro:Cabinet Light");
    CHECK(strips[0].backend == helix::led::LedBackendType::MACRO);
    CHECK(ctrl.first_available_strip() == "macro:Cabinet Light");
}

namespace {
void led_lifetime_noop_cb(lv_observer_t*, lv_subject_t*) {}
} // namespace

TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController registry deinit expires its token before freeing its subjects",
                 "[led][observer][crash_hardening]") {
    REQUIRE(ctrl.is_initialized());

    auto token = ctrl.get_subjects_lifetime();
    REQUIRE(token != nullptr);
    REQUIRE(*token);

    // A guard built the way observe_*() builds one: observer attached, token
    // set. The registry deinit must expire the token BEFORE lv_subject_deinit()
    // frees the observer node, or the reset() below removes a freed node.
    ObserverGuard guard(ctrl.get_led_controllable_subject(), led_lifetime_noop_cb, nullptr);
    guard.set_alive_token(token);

    REQUIRE(StaticSubjectRegistry::instance().deinit_one("LedController"));

    CHECK_FALSE(*token);
    guard.reset();
}

TEST_CASE_METHOD(
    LedControllerFixture,
    "LedController init restores its registry deinit entry after the registry is cleared",
    "[led][controller]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);

    // Drops only this entry; clear() would strip every other singleton's too.
    REQUIRE(StaticSubjectRegistry::instance().unregister("LedController"));
    ctrl.init(nullptr, nullptr);

    REQUIRE(StaticSubjectRegistry::instance().deinit_one("LedController"));
    ctrl.deinit();
}

TEST_CASE_METHOD(LedMockApiFixture, "LedController: set_power sends nothing to an undiscovered id",
                 "[led][controller]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    make_led_dispatch_real(state);
    mock_client.clear_gcode_script_history();

    ctrl.set_power({"neopixel not_discovered"}, true);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(count_set_led(mock_client.gcode_script_history()) == 0);
    CHECK_FALSE(ctrl.native().has_strip_color("neopixel not_discovered"));
    CHECK(ctrl.device_state("neopixel not_discovered").power == helix::led::PowerState::Unknown);
}

namespace {
bool history_mentions(const std::vector<std::string>& history, const std::string& needle) {
    for (const auto& script : history) {
        if (script.find(needle) != std::string::npos)
            return true;
    }
    return false;
}
} // namespace

TEST_CASE_METHOD(LedMockApiFixture, "LedController: set_brightness 0 turns every backend off",
                 "[led][controller][brightness_zero]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    helix::led::LedStripInfo pin;
    pin.id = "output_pin case_light";
    pin.backend = helix::led::LedBackendType::OUTPUT_PIN;
    pin.is_pwm = true;
    ctrl.output_pin().add_pin(pin);
    helix::led::LedStripInfo wled;
    wled.id = "wled_printer_led";
    wled.backend = helix::led::LedBackendType::WLED;
    ctrl.wled().add_strip(wled);
    helix::led::LedMacroInfo cabinet;
    cabinet.display_name = "Cabinet";
    cabinet.type = helix::led::MacroLedType::ON_OFF;
    cabinet.on_macro = "CABINET_ON";
    cabinet.off_macro = "CABINET_OFF";
    ctrl.set_configured_macros({cabinet});
    make_led_dispatch_real(state);
    const auto& history = mock_client.gcode_script_history();
    const auto drain = [] { helix::ui::UpdateQueue::instance().drain(); };

    ctrl.set_last_color(0xFF0000);
    ctrl.set_power({kChamber, "wled_printer_led"}, true);
    drain();
    REQUIRE(chamber_on());
    REQUIRE(ctrl.device_state("wled_printer_led").power == helix::led::PowerState::On);

    ctrl.set_brightness({kChamber, "wled_printer_led"}, 0);
    drain();
    CHECK(ctrl.device_state(kChamber).power == helix::led::PowerState::Off);
    CHECK(ctrl.native().get_strip_color(kChamber).r == Catch::Approx(0.0).margin(0.001));
    CHECK(ctrl.native().get_strip_color(kChamber).w == Catch::Approx(0.0).margin(0.001));
    CHECK(ctrl.device_state("wled_printer_led").power == helix::led::PowerState::Off);

    mock_client.clear_gcode_script_history();
    ctrl.set_brightness({"output_pin case_light"}, 0);
    drain();
    REQUIRE(history.size() == 1);
    CHECK(history_mentions(history, "PIN=case_light"));
    CHECK(history_mentions(history, "VALUE=0"));

    ctrl.set_brightness({"macro:Cabinet"}, 0);
    drain();
    CHECK(history_mentions(history, "CABINET_OFF"));
    // What was last sent is off, so the next toggle turns it on.
    CHECK(ctrl.toggle_power({"macro:Cabinet"}));
}

// Configfile capabilities survive discovery, in the order production runs them

TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController: configfile capabilities applied before discovery survive it",
                 "[led][controller][configfile]") {
    // The discovery sequence's configfile query lands before discover_from_hardware.
    const nlohmann::json cfg = {
        {"neopixel chamber", {{"pin", "PA1"}, {"color_order", "GRBW"}}},
        {"led caselight", {{"white_pin", "PB1"}}},
        {"led status", {{"red_pin", "PC1"}, {"green_pin", "PC2"}, {"blue_pin", "PC3"}}},
        {"led_effect breathe", {{"leds", "neopixel:chamber"}}},
        {"output_pin LED", {{"pwm", false}}}};
    ctrl.apply_configfile(cfg);

    helix::PrinterDiscovery discovery;
    discovery.parse_objects(
        nlohmann::json::array({"neopixel chamber", "led caselight", "led status",
                               "led_effect breathe", "output_pin LED", "extruder"}));
    ctrl.discover_from_hardware(discovery);

    const auto& strips = ctrl.native().strips();
    const auto* chamber = helix::led::find_strip(strips, "neopixel chamber");
    const auto* caselight = helix::led::find_strip(strips, "led caselight");
    const auto* status = helix::led::find_strip(strips, "led status");
    REQUIRE(chamber != nullptr);
    REQUIRE(caselight != nullptr);
    REQUIRE(status != nullptr);

    CHECK(chamber->supports_color);
    CHECK(chamber->supports_white);
    CHECK_FALSE(caselight->supports_color);
    CHECK(caselight->supports_white);
    CHECK(status->supports_color);
    CHECK_FALSE(status->supports_white);

    // An effect with no targets would show on every strip.
    REQUIRE(ctrl.effects().effects().size() == 1);
    CHECK(ctrl.effects().effects()[0].target_leds == std::vector<std::string>{"neopixel chamber"});
    CHECK_FALSE(ctrl.effects().effects_for_strip("neopixel chamber").empty());
    CHECK(ctrl.effects().effects_for_strip("led status").empty());

    REQUIRE_FALSE(ctrl.output_pin().pins().empty());
    CHECK_FALSE(ctrl.output_pin().is_pwm("output_pin LED"));

    // A printer switch starts from nothing: the last printer's configfile does not
    // carry over to the next discovery.
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    ctrl.discover_from_hardware(discovery);
    REQUIRE(ctrl.effects().effects().size() == 1);
    CHECK(ctrl.effects().effects()[0].target_leds.empty());
    CHECK_FALSE(helix::led::find_strip(ctrl.native().strips(), "led status")->supports_color);
}

TEST_CASE_METHOD(LedMockApiFixture,
                 "LedController: set_power off stops only the effects targeting those devices",
                 "[led][controller][effects]") {
    setup_controller_with_strip();
    auto& ctrl = helix::led::LedController::instance();
    helix::led::LedStripInfo sb;
    sb.name = "SB";
    sb.id = "neopixel sb";
    sb.backend = helix::led::LedBackendType::NATIVE;
    sb.supports_color = true;
    ctrl.native().add_strip(sb);
    for (const auto& [name, target] :
         {std::pair<std::string, std::string>{"led_effect chamber_glow", kChamber},
          std::pair<std::string, std::string>{"led_effect sb_glow", "neopixel sb"}}) {
        helix::led::LedEffectInfo effect;
        effect.name = name;
        effect.target_leds = {target};
        ctrl.effects().add_effect(effect);
    }
    make_led_dispatch_real(state);
    mock_client.clear_gcode_script_history();

    ctrl.set_power({kChamber}, false);
    helix::ui::UpdateQueue::instance().drain();

    const auto& history = mock_client.gcode_script_history();
    CHECK(history_mentions(history, "EFFECT=chamber_glow STOP=1"));
    CHECK_FALSE(history_mentions(history, "sb_glow"));
    CHECK_FALSE(history_mentions(history, "STOP_LED_EFFECTS"));
    CHECK(ctrl.device_state(kChamber).power == helix::led::PowerState::Off);
}

TEST_CASE_METHOD(LedMockApiFixture, "LedController: an output_pin with no pwm line is on/off only",
                 "[led][controller][configfile][output_pin]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(mock_api.get(), &mock_client);
    // Klipper's output_pin reads `pwm` with a default of False.
    ctrl.apply_configfile({{"output_pin caselight", {{"pin", "PA1"}}}});
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"output_pin caselight", "extruder"}));
    ctrl.discover_from_hardware(discovery);

    const auto* pin = helix::led::find_strip(ctrl.output_pin().pins(), "output_pin caselight");
    REQUIRE(pin != nullptr);
    CHECK_FALSE(pin->is_pwm);
    const auto page =
        helix::led::classify_device_page(*pin, helix::led::MacroLedType::ON_OFF, false);
    CHECK(page.lamp == helix::led::LampControl::PowerOnly);
    CHECK(page.list == helix::led::ListKind::None);

    // Nothing sends a fractional value to it, whichever path asks.
    make_led_dispatch_real(state);
    mock_client.clear_gcode_script_history();
    ctrl.set_look({"output_pin caselight"}, 0xFFFFFF, 0.0, 30);
    ctrl.set_brightness({"output_pin caselight"}, 40);
    ctrl.output_pin().set_value("output_pin caselight", 0.5);
    helix::ui::UpdateQueue::instance().drain();
    const auto& history = mock_client.gcode_script_history();
    CHECK(std::count_if(history.begin(), history.end(), [](const std::string& s) {
              return s.find("SET_PIN PIN=caselight VALUE=1.0000") != std::string::npos;
          }) == 3);

    // An explicit `pwm: True` keeps the pin dimmable.
    ctrl.apply_configfile({{"output_pin caselight", {{"pin", "PA1"}, {"pwm", "True"}}}});
    CHECK(ctrl.output_pin().is_pwm("output_pin caselight"));
    ctrl.deinit();
}

TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController: an addressable strip's white channel comes from its color_order",
                 "[led][controller][configfile]") {
    // Production order: configfile, then discovery, then a status frame. Klipper
    // reports four color_data channels for every LED type.
    ctrl.apply_configfile({{"neopixel grb", {{"pin", "PA1"}}},
                           {"neopixel grbw", {{"pin", "PA2"}, {"color_order", "GRBW"}}},
                           {"neopixel chain", {{"pin", "PA3"}, {"color_order", "GRB, GRBW"}}},
                           {"dotstar star", {{"data_pin", "PA4"}, {"clock_pin", "PA5"}}}});
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array(
        {"neopixel grb", "neopixel grbw", "neopixel chain", "dotstar star", "extruder"}));
    ctrl.discover_from_hardware(discovery);
    const nlohmann::json frame = {{"color_data", {{0.1, 0.2, 0.3, 0.0}}}};
    ctrl.native().update_from_status({{"neopixel grb", frame},
                                      {"neopixel grbw", frame},
                                      {"neopixel chain", frame},
                                      {"dotstar star", frame}});

    const auto& strips = ctrl.native().strips();
    const auto page = [&](const char* id) {
        const auto* s = helix::led::find_strip(strips, id);
        REQUIRE(s != nullptr);
        CHECK(s->supports_color);
        CHECK(s->pin_config_known);
        return helix::led::classify_device_page(*s, helix::led::MacroLedType::ON_OFF, false);
    };
    CHECK(page("neopixel grb").white == helix::led::WhiteMode::Mixed);
    CHECK(page("neopixel grbw").white == helix::led::WhiteMode::WChannel);
    // A chain is white-capable only when every LED in it has W.
    CHECK(page("neopixel chain").white == helix::led::WhiteMode::Mixed);
    CHECK(page("dotstar star").white == helix::led::WhiteMode::Mixed);
}

TEST_CASE_METHOD(InitedLedControllerFixture,
                 "LedController: an addressable chip name with no instance is not a strip type",
                 "[led][controller][configfile]") {
    // Only "<chip> <name>" is an addressable strip. A bare chip, or one whose name is empty,
    // keeps the fail-closed white-only default and learns nothing from color_order.
    ctrl.apply_configfile({{"neopixel ", {{"pin", "PA1"}, {"color_order", "GRBW"}}},
                           {"dotstar ", {{"data_pin", "PA2"}, {"clock_pin", "PA3"}}}});
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(
        nlohmann::json::array({"neopixel ", "dotstar ", "neopixel", "dotstar"}));
    ctrl.discover_from_hardware(discovery);

    const auto& strips = ctrl.native().strips();
    REQUIRE(strips.size() == 4);
    for (const auto& strip : strips) {
        INFO("strip id: '" << strip.id << "'");
        CHECK_FALSE(strip.supports_color);
        CHECK_FALSE(strip.supports_white);
        CHECK_FALSE(strip.pin_config_known);
    }
}
