// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_print_light_timelapse.h"
#include "ui_utils.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_home_layout.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "led/led_devices.h"
#include "led/ui_led_control_overlay.h"
#include "light_button_config.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_config.h"
#include "print_start_phase.h"
#include "printer_calibration_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "src/ui/panel_widgets/led_widget.h"

#include <algorithm>
#include <array>
#include <memory>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::led;

/// LedAutoState::init() registers a print-state observer whose first
/// notification is deferred through the UpdateQueue, and apply_action() routes
/// through LedController. With no fixture these TEST_CASEs returned with that
/// work still queued and handed it to whichever test drained next
/// (prestonbrown/helixscreen#1167). The drain sits in the derived destructor body
/// so it runs while the subjects are still alive, before HelixTestFixture's own
/// teardown.
struct LedAutoStateFixture : public HelixTestFixture {
    ~LedAutoStateFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

namespace {

/// Write a persisted auto-state config to the SAME per-printer path that
/// LedAutoState::load_config() reads (`<df()>leds/auto_state/...`). Returns the
/// df()-relative base so tests can clean up afterward.
std::string write_persisted_auto_state(bool enabled, const std::string& state_key,
                                       const std::string& action_type, const std::string& hex_color,
                                       int brightness) {
    auto* cfg = helix::Config::get_instance();
    const std::string base = cfg->df() + "leds/auto_state/";

    cfg->set(base + "enabled", enabled);

    nlohmann::json mappings = nlohmann::json::object();
    nlohmann::json entry;
    entry["action"] = action_type;
    entry["color"] = hex_color;
    entry["brightness"] = brightness;
    mappings[state_key] = entry;
    cfg->set(base + "mappings", mappings);

    cfg->save();
    return base;
}

/// Remove the persisted auto-state keys so the shared Config singleton does not
/// leak state into later tests (random test order).
void clear_persisted_auto_state() {
    auto* cfg = helix::Config::get_instance();
    cfg->set(cfg->df() + "leds/auto_state/enabled", nlohmann::json());
    cfg->set(cfg->df() + "leds/auto_state/mappings", nlohmann::json());
    // Also clear the legacy migration source so it cannot re-seed.
    cfg->set("/led/auto_state/enabled", nlohmann::json());
    cfg->set("/led/auto_state/mappings", nlohmann::json());
    cfg->save();
}

} // namespace

// printer_discovery calls init() and application teardown calls deinit(), once
// per printer switch.
TEST_CASE_METHOD(LedAutoStateFixture,
                 "LedAutoState: init loads the per-printer config, again after a deinit",
                 "[led][autostate]") {
    auto& state = LedAutoState::instance();
    state.deinit();
    write_persisted_auto_state(/*enabled=*/true, /*state_key=*/"idle",
                               /*action_type=*/"color", /*hex_color=*/"#00FF00",
                               /*brightness=*/40);

    for (const char* pass : {"first init", "after a deinit"}) {
        INFO(pass);
        state.init(get_printer_state());
        REQUIRE(state.is_initialized());
        REQUIRE(state.is_enabled());
        const auto* mapping = state.get_mapping("idle");
        REQUIRE(mapping != nullptr);
        CHECK(mapping->action_type == "color");
        CHECK(mapping->color == 0x00FF00u);
        CHECK(mapping->brightness == 40);
        state.evaluate();
        helix::ui::UpdateQueue::instance().drain_until_empty();

        state.deinit();
        REQUIRE_FALSE(state.is_initialized());
        REQUIRE_FALSE(state.is_enabled());
        REQUIRE(state.mappings().empty());
    }
    clear_persisted_auto_state();
}

namespace helix::led {
class LedAutoStateTestAccess {
  public:
    static void apply(const LedStateAction& a) {
        LedAutoState::instance().apply_action(a);
    }
};
} // namespace helix::led

namespace {
struct AutoStateTargetFixture : public LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;

    AutoStateTargetFixture() {
        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit();
        ctrl.init(api.get(), &client);
        for (const char* id : {"neopixel chamber_light", "neopixel sb_leds"}) {
            helix::led::LedStripInfo s;
            s.id = id;
            s.name = id;
            s.backend = helix::led::LedBackendType::NATIVE;
            s.supports_color = true;
            s.supports_white = true;
            ctrl.native().add_strip(s);
        }
    }
    ~AutoStateTargetFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        helix::led::LedAutoState::instance().set_strips({});
        auto* cfg = helix::Config::get_instance();
        cfg->set(cfg->df() + "leds/auto_state/strips", nlohmann::json());

        clear_persisted_auto_state();
        helix::led::LedController::instance().deinit();
    }
};
} // namespace

TEST_CASE_METHOD(AutoStateTargetFixture, "LedAutoState: targets fall back to the chamber light",
                 "[led][auto_state]") {
    auto& as = helix::led::LedAutoState::instance();
    as.set_strips({});
    CHECK(as.targets() == std::vector<std::string>{"neopixel chamber_light"});
    as.set_strips({"neopixel gone"});
    CHECK(as.targets() == std::vector<std::string>{"neopixel chamber_light"});
    as.set_strips({"neopixel sb_leds"});
    CHECK(as.targets() == std::vector<std::string>{"neopixel sb_leds"});
}

namespace {
PowerState chamber_power() {
    return LedController::instance().device_state("neopixel chamber_light").power;
}
void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}
} // namespace

TEST_CASE_METHOD(AutoStateTargetFixture, "LedAutoState: each action drives only its targets",
                 "[led][autostate]") {
    auto& ctrl = LedController::instance();
    LedAutoState::instance().set_strips({"neopixel sb_leds"});
    LedAutoStateTestAccess::apply({"color", 0xFF0000, 100, "", 0, ""});
    drain();
    CHECK(ctrl.native().has_strip_color("neopixel sb_leds"));
    CHECK_FALSE(ctrl.native().has_strip_color("neopixel chamber_light"));
    REQUIRE(chamber_power() == PowerState::Unknown);

    LedAutoState::instance().set_strips({});
    LedAutoStateTestAccess::apply({"color", 0xFF0000, 100, "", 0, ""});
    drain();
    CHECK(chamber_power() == PowerState::On);
    CHECK(ctrl.device_state("neopixel chamber_light").rgb == 0xFF0000);

    LedAutoStateTestAccess::apply({"off", 0xFFFFFF, 100, "", 0, ""});
    drain();
    CHECK(chamber_power() == PowerState::Off);

    LedAutoStateTestAccess::apply({"brightness", 0xFFFFFF, 50, "", 0, ""});
    drain();
    CHECK(chamber_power() == PowerState::On);
    CHECK(ctrl.device_state("neopixel chamber_light").brightness == 50);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "LedAutoState: the chamber light falls back to the auto-state choice",
                 "[led][auto_state][2244]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    for (const char* id : {"neopixel sb_leds", "neopixel bar"}) {
        helix::led::LedStripInfo s;
        s.id = id;
        s.name = id;
        s.backend = helix::led::LedBackendType::NATIVE;
        ctrl.native().add_strip(s);
    }
    // No chamber spelling and no light word: the first strip, until the user's
    // Automatic LED Control choice names another.
    REQUIRE(ctrl.chamber_light() == "neopixel sb_leds");
    helix::led::LedAutoState::instance().set_strips({"neopixel bar"});
    CHECK(ctrl.chamber_light() == "neopixel bar");

    helix::led::LedAutoState::instance().set_strips({});
    ctrl.deinit();
}

using namespace helix;

namespace {

/// Native `chamber_light` and `sb_leds` on a mock API, with the XML the overlay
/// is built from registered.
struct EntryFixture : public LVGLUITestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState& ps = state();
    std::unique_ptr<MoonrakerAPIMock> api;

    EntryFixture() {
        api = std::make_unique<MoonrakerAPIMock>(client, ps);
        auto& ctrl = LedController::instance();
        ctrl.deinit();
        ctrl.init(api.get(), &client);
        for (const char* id : {"neopixel chamber_light", "neopixel sb_leds"}) {
            LedStripInfo s;
            s.id = id;
            s.name = id;
            s.backend = LedBackendType::NATIVE;
            s.supports_color = true;
            s.supports_white = true;
            ctrl.native().add_strip(s);
        }

        helix::ui::destroy_static_panels();
        drain();
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels) {
            p = lv_obj_create(test_screen());
        }
        NavigationManager::instance().set_panels(panels.data());
    }

    ~EntryFixture() override {
        drain();
        NavigationManager::instance().shutdown();
        helix::ui::destroy_static_panels();
        drain();
        LedController::instance().deinit();
    }
};

} // namespace

TEST_CASE_METHOD(EntryFixture, "the LED controls tile opens on the last focused device",
                 "[led][entry]") {
    REQUIRE(helix::open_led_control_overlay(test_screen(), "neopixel sb_leds") != nullptr);
    drain();
    NavigationManager::instance().go_back();
    drain();
    REQUIRE(helix::open_led_control_overlay(test_screen()) != nullptr); // what the tile calls
    drain();
    CHECK(get_led_control_overlay().focused_device() == "neopixel sb_leds");
    NavigationManager::instance().go_back();
    drain();
}

TEST_CASE_METHOD(EntryFixture, "a light button's › opens the overlay on that button's device",
                 "[led][entry][light_button]") {
    struct Case {
        const char* key;
        const char* expected;
        const char* focused_before; ///< differs from expected, so "last focused" cannot pass
    };
    const Case c = GENERATE(Case{"neopixel sb_leds", "neopixel sb_leds", "neopixel chamber_light"},
                            Case{"all", "neopixel chamber_light", "neopixel sb_leds"});
    INFO("light key: " << c.key);

    REQUIRE(helix::open_led_control_overlay(test_screen(), c.focused_before) != nullptr);
    drain();
    NavigationManager::instance().go_back();
    drain();
    REQUIRE_FALSE(NavigationManager::instance().has_open_overlays());

    LedWidget w("led", ps, api.get());
    w.set_config({{"led", c.key}});
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_t* more = lv_obj_create(root);
    lv_obj_add_event_cb(more, LedWidget::light_more_cb, LV_EVENT_CLICKED, nullptr);
    w.attach_tile(root, test_screen());

    lv_obj_send_event(more, LV_EVENT_CLICKED, nullptr);
    drain();

    CHECK(NavigationManager::instance().has_open_overlays());
    CHECK(get_led_control_overlay().focused_device() == c.expected);
    NavigationManager::instance().go_back();
    drain();
    w.detach_tile();
}

TEST_CASE_METHOD(EntryFixture,
                 "the print-status light and chip follow the home light button, else the chamber",
                 "[led][entry][light_button]") {
    constexpr const char* kBulbOff = "\xF3\xB0\x8C\xB6";
    constexpr const char* kBulbOn = "\xF3\xB0\x9B\xA8";
    struct Case {
        bool home_button; ///< a home light button set to sb_leds
        const char* driven;
        const char* other;
    };
    const Case c = GENERATE(Case{false, "neopixel chamber_light", "neopixel sb_leds"},
                            Case{true, "neopixel sb_leds", "neopixel chamber_light"});
    CAPTURE(c.home_button);
    helix::test::ScopedHomeLayout layout(
        c.home_button ? nlohmann::json::array({helix::test::placed_light("led", 0)})
                      : nlohmann::json::array());
    if (c.home_button) {
        auto* cfg = Config::get_instance();
        cfg->set(cfg->df() + kLightButtonPendingPath, std::string(c.driven));
    }
    auto& ctrl = LedController::instance();
    const auto report = [&](const char* id, double level) {
        ctrl.update_from_status({{id, {{"color_data", {{level, level, level, 0.0}}}}}});
        drain();
    };
    {
        PrintLightTimelapseControls press;
        press.handle_light_button();
        drain();
    }
    CHECK(ctrl.native().has_strip_color(c.driven));
    CHECK_FALSE(ctrl.native().has_strip_color(c.other));
    report(c.driven, 0.0);

    PrintLightTimelapseControls controls;
    controls.init_subjects();
    lv_subject_t* icon = lv_xml_get_subject(nullptr, "light_button_icon");
    REQUIRE(icon != nullptr);
    drain();
    const auto shows = [&] { return std::string(lv_subject_get_string(icon)); };
    REQUIRE(shows() == kBulbOff);

    // Another light coming on moves no icon; the chip is the chamber light's alone.
    report(c.other, 1.0);
    CHECK(shows() == kBulbOff);
    CHECK(helix::led::chamber_light_on() == c.home_button);
    report(c.driven, 1.0);
    CHECK(shows() == kBulbOn);
    CHECK(helix::led::chamber_light_on());
    report(c.driven, 0.0);
    CHECK(shows() == kBulbOff);
    CHECK(helix::led::chamber_light_on() == c.home_button);

    controls.deinit_subjects();
}

// The LED sends that are NOT user commands must not claim the busy toast.
//
// The busy gate itself — a silent discretionary send queues fire-and-forget
// without claiming the once-per-episode toast — is pinned in
// test_moonraker_api_guards.cpp against execute_gcode() directly. These
// cases pin the CALLER chain above it: LedAutoState's theme apply on a
// print-state transition, every branch of LedController::set_power() it
// reaches (native turn-off, output-pin turn-off, LED-effect stop), and the
// discovery-triggered startup-preference apply. All of them fire during print
// start, inside the gate's window, so a dropped `silent` anywhere in the chain
// claims the toast and the claim below fails.

namespace {

struct SilentSendFixture : public LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;

    SilentSendFixture() {
        // Detach any LedAutoState observers an earlier test left pointed at
        // another PrinterState.
        helix::led::LedAutoState::instance().deinit();

        state.init_subjects(false);
        state.set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        lv_subject_set_int(state.temperature_state().get_active_extruder_target_subject(), 0);

        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, state);

        auto& ctrl = helix::led::LedController::instance();
        ctrl.deinit(); // fresh startup-preference latch for every case
        ctrl.init(api.get(), &client);

        helix::led::LedStripInfo chamber;
        chamber.id = "neopixel chamber_light";
        chamber.name = "neopixel chamber_light";
        chamber.backend = helix::led::LedBackendType::NATIVE;
        chamber.supports_color = true;
        chamber.supports_white = true;
        ctrl.native().add_strip(chamber);

        helix::led::LedStripInfo pin;
        pin.id = "output_pin cabinet";
        pin.name = "output_pin cabinet";
        pin.backend = helix::led::LedBackendType::OUTPUT_PIN;
        pin.is_pwm = true;
        ctrl.output_pin().add_pin(pin);

        // set_power(false) stops effects targeting the strips being turned
        // off, so one must exist for that branch to run.
        helix::led::LedEffectInfo breathing;
        breathing.name = "led_effect breathing";
        breathing.display_name = "Breathing";
        breathing.target_leds = {"neopixel chamber_light"};
        ctrl.effects().add_effect(breathing);
    }

    ~SilentSendFixture() override {
        drain();
        helix::led::LedAutoState::instance().deinit();
        helix::led::LedController::instance().deinit();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Arm the print-start window the busy gate reads. The phase subject is
    /// not one LedAutoState observes, so arming it triggers no LED send.
    void arm_print_start() {
        lv_subject_set_int(state.print_state().get_print_start_phase_subject(),
                           static_cast<int>(helix::PrintStartPhase::HOMING));
        REQUIRE(state.print_state().is_in_print_start());
    }

    bool sent_gcode_containing(const char* needle) const {
        const auto& history = client.gcode_script_history();
        return std::any_of(history.begin(), history.end(), [needle](const std::string& g) {
            return g.find(needle) != std::string::npos;
        });
    }
};

} // namespace

TEST_CASE_METHOD(SilentSendFixture,
                 "LedAutoState: a print-start action sends without claiming the busy toast",
                 "[led][silent_send]") {
    struct Case {
        helix::led::LedStateAction action;
        std::vector<std::string> strips;
        std::vector<const char*> sent;
    };
    // "off" takes every set_power(false) branch: effect stop, native and output-pin off.
    const Case c =
        GENERATE(Case{{"color", 0x00FF00, 100, "", 0, ""}, {"neopixel chamber_light"}, {"SET_LED"}},
                 Case{{"off", 0xFFFFFF, 100, "", 0, ""},
                      {"neopixel chamber_light", "output_pin cabinet"},
                      {"SET_LED_EFFECT", "SET_LED", "SET_PIN"}});
    CAPTURE(c.action.action_type);
    auto& as = helix::led::LedAutoState::instance();
    as.init(state);
    as.set_mapping("printing", c.action);
    as.set_strips(c.strips);
    as.set_enabled(true); // evaluate() applies the idle default outside the gate
    drain();
    client.clear_gcode_script_history();

    arm_print_start();
    lv_subject_set_int(state.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    drain();

    for (const char* needle : c.sent) {
        INFO(needle);
        CHECK(sent_gcode_containing(needle)); // the send reached Klipper
    }
    CHECK(state.calibration_state().claim_busy_queue_toast()); // and claimed nothing
}

TEST_CASE_METHOD(
    SilentSendFixture,
    "LedController: a restored look sends the strip's own color and restarts its effect",
    "[led][chamber_light_sleep]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.update_from_status({{"neopixel chamber_light", {{"color_data", {{0.3, 0.2, 0.1, 0.4}}}}},
                             {"led_effect breathing", {{"enabled", true}}}});

    const auto look = ctrl.capture_look("neopixel chamber_light");
    REQUIRE(look.has_color);
    CHECK(look.w == Catch::Approx(0.4));
    REQUIRE(look.effects == std::vector<std::string>{"led_effect breathing"});

    client.clear_gcode_script_history();
    ctrl.restore_look("neopixel chamber_light", look, /*silent=*/true);
    drain();

    // The strip's own channels, not the controller's last look.
    CHECK(sent_gcode_containing("RED=0.3"));
    CHECK(sent_gcode_containing("WHITE=0.4"));
    CHECK(sent_gcode_containing("SET_LED_EFFECT EFFECT=breathing"));
    CHECK(state.calibration_state().claim_busy_queue_toast());
}

namespace {

nlohmann::json entry(const std::string& id, bool placed, nlohmann::json config = nullptr) {
    nlohmann::json e = {
        {"id", id},     {"enabled", placed}, {"col", placed ? 0 : -1}, {"row", placed ? 0 : -1},
        {"colspan", 2}, {"rowspan", 2}};
    if (!config.is_null()) {
        e["config"] = config;
    }
    return e;
}

PanelWidgetConfig load_panel(const std::string& panel_id, const nlohmann::json& widgets) {
    auto* cfg = Config::get_instance();
    // Multi-page format, matching test_widget_catalog_placement.cpp's make_layout():
    // a flat array with no entry holding a grid position reads as a pre-grid
    // config and is replaced wholesale by PanelWidgetConfig::load(), which would
    // mask exactly the placement states these tests construct.
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id,
                             {{"main_page_index", 0},
                              {"next_page_id", 1},
                              {"pages", {{{"id", "main"}, {"widgets", widgets}}}}});
    PanelWidgetConfig pc(panel_id, *cfg);
    pc.load();
    return pc;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "adopt_pending_light_button: fills unset buttons once, never a chosen one",
                 "[led][light_button]") {
    auto* cfg = Config::get_instance();
    nlohmann::json second = entry("led:1", true, {{"led", "neopixel b"}});
    second["col"] = 2;
    auto pc = load_panel("t_lb_two", nlohmann::json::array({entry("led", true), second}));
    CHECK(home_light_button_keys(pc, "all") == std::vector<std::string>{"all", "neopixel b"});

    cfg->set(cfg->df() + led::kLightButtonPendingPath, std::string("neopixel a"));
    CHECK(adopt_pending_light_button(*cfg, pc));
    CHECK(pc.get_widget_config("led")["led"] == "neopixel a");
    CHECK(pc.get_widget_config("led:1")["led"] == "neopixel b");
    CHECK(cfg->try_get_json(cfg->df() + led::kLightButtonPendingPath)->is_null());
    CHECK_FALSE(adopt_pending_light_button(*cfg, pc));

    // With every button chosen, a staged selection changes nothing.
    cfg->set(cfg->df() + led::kLightButtonPendingPath, std::string("all"));
    CHECK_FALSE(adopt_pending_light_button(*cfg, pc));
    CHECK(pc.get_widget_config("led")["led"] == "neopixel a");
    CHECK(pc.get_widget_config("led:1")["led"] == "neopixel b");
}
