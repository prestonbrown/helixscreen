// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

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

TEST_CASE_METHOD(AutoStateTargetFixture, "LedAutoState: strips round-trip through config",
                 "[led][auto_state]") {
    auto& as = helix::led::LedAutoState::instance();
    as.set_strips({"neopixel sb_leds"});
    as.save_config();
    as.set_strips({});
    as.load_config();
    CHECK(as.strips() == std::vector<std::string>{"neopixel sb_leds"});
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

TEST_CASE_METHOD(AutoStateTargetFixture,
                 "LedAutoState: a 'color' action is fitted to each target's channels",
                 "[led][autostate]") {
    auto& ctrl = LedController::instance();
    LedStripInfo lamp; // a [led] with only a white_pin
    lamp.id = "led lamp";
    lamp.backend = LedBackendType::NATIVE;
    lamp.supports_color = false;
    lamp.supports_white = true;
    ctrl.native().add_strip(lamp);
    LedStripInfo rgb;
    rgb.id = "neopixel rgb";
    rgb.backend = LedBackendType::NATIVE;
    rgb.supports_color = true;
    rgb.supports_white = false;
    ctrl.native().add_strip(rgb);
    LedStripInfo pin;
    pin.id = "output_pin cabinet";
    pin.backend = LedBackendType::OUTPUT_PIN;
    pin.is_pwm = true;
    ctrl.output_pin().add_pin(pin);
    auto& ps = get_printer_state();
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(helix::ConnectionState::CONNECTED));
    ps.set_klippy_state_sync(helix::KlippyState::READY);
    drain();
    client.clear_gcode_script_history();

    LedAutoState::instance().set_strips({"led lamp", "neopixel rgb", "output_pin cabinet"});
    LedAutoStateTestAccess::apply({"color", 0xFF0000, 60, "", 0, ""});
    drain();

    // Single channel: the look's brightness, not the red's luminance.
    const auto w = ctrl.native().get_strip_color("led lamp");
    CHECK(w.r == Catch::Approx(0.0).margin(0.001));
    CHECK(w.w == Catch::Approx(0.6).margin(0.01));
    const auto c = ctrl.native().get_strip_color("neopixel rgb");
    CHECK(c.r == Catch::Approx(0.6).margin(0.01));
    CHECK(c.g == Catch::Approx(0.0).margin(0.001));
    CHECK(c.w == Catch::Approx(0.0).margin(0.001));
    const auto& h = client.gcode_script_history();
    CHECK(std::any_of(h.begin(), h.end(), [](const std::string& g) {
        return g.find("SET_PIN PIN=cabinet VALUE=0.6000") != std::string::npos;
    }));
}

// After init() subscribes observers, a change to an observed PrinterState
// subject must drive LedController via apply_action (the end-to-end auto-state
// path that production activates).
TEST_CASE_METHOD(AutoStateTargetFixture,
                 "LedAutoState observer fires after init and applies action", "[led][autostate]") {
    auto& auto_state = LedAutoState::instance();
    auto_state.deinit();

    auto& ps = get_printer_state();
    // The PrinterState subjects observed by LedAutoState (print state enum,
    // klippy state, extruder target) are plain lv_subject_t that only become
    // settable after init_subjects(); lv_subject_set_int() is a no-op on an
    // uninitialized subject. register_xml=false keeps these out of the global
    // XML scope so they don't collide with other tests in the shard.
    ps.init_subjects(false);

    // Establish a known non-printing baseline BEFORE init so the later flip to
    // PRINTING is a genuine state transition (the dedup in on_state_changed()
    // skips re-applying an unchanged key). Clearing klippy ERROR and zeroing the
    // extruder target keeps compute_state_key() at "idle" for the baseline.
    auto* print_subj = ps.print_state().get_print_state_enum_subject();
    REQUIRE(print_subj != nullptr);
    lv_subject_set_int(print_subj, static_cast<int>(helix::PrintJobState::STANDBY));
    if (auto* klippy_subj = ps.network_state().get_klippy_state_subject()) {
        lv_subject_set_int(klippy_subj, static_cast<int>(helix::KlippyState::READY));
    }
    if (auto* ext_target = ps.temperature_state().get_active_extruder_target_subject()) {
        lv_subject_set_int(ext_target, 0);
    }

    auto_state.init(ps);
    // Map every state to "off" except the one we will drive to, so whatever
    // value the shared PrinterState subjects currently hold cannot turn the
    // light on before our targeted change.
    LedStateAction off_action{"off", 0xFFFFFF, 100, "", 0, ""};
    for (const char* k : {"idle", "heating", "printing", "paused", "error", "complete"}) {
        auto_state.set_mapping(k, off_action);
    }
    auto_state.set_mapping("printing", {"color", 0x00FF00, 100, "", 0, ""});
    auto_state.set_enabled(true);

    // Drain the immediate evaluate() from set_enabled() so we start from a known
    // ("idle" -> off) baseline, then change the observed subject.
    drain();
    REQUIRE(chamber_power() == PowerState::Off);

    // Drive the print-state subject to PRINTING — this is an observed subject,
    // so on_state_changed() should fire and apply the "color" action.
    lv_subject_set_int(print_subj, static_cast<int>(helix::PrintJobState::PRINTING));
    drain();

    CHECK(chamber_power() == PowerState::On);

    // Restore subject state so a STANDBY/idle baseline doesn't leak into other
    // tests sharing the PrinterState singleton.
    lv_subject_set_int(print_subj, static_cast<int>(helix::PrintJobState::STANDBY));
    auto_state.deinit();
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
