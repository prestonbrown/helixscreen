// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_nav_manager.h"
#include "ui_printer_status_icon.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "ams_state.h"
#include "app_globals.h"
#include "capability_overrides.h"
#include "cleanup_hold.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "discovery_steps.h"
#include "discovery_wiring.h"
#include "filament_sensor_manager.h"
#include "first_run_tour.h"
#include "glass_painter.h"
#include "http_request_epoch.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "moonraker_api.h"
#include "print_history_manager.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "runtime_config.h"
#include "service_mode.h"
#include "session_wiring.h"
#include "standard_macros.h"
#include "tool_state.h"
#include "width_sensor_manager.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PrinterDiscovery;
using helix::ServiceMode;

// wire_discovery(): the discovery callbacks desktop and the ESP32 firmware share.
//
// The client's two callbacks are fired by hand and the UI queue drained, as the WebSocket
// thread and the main loop would. A pass queued for a previous printer (the HTTP epoch
// moved) or a closed session must not reach the API, the subjects or the steps.

namespace {

struct CountingClient : helix::test::FakeMoonrakerClient {
    int dispatches = 0;
    bool last_cached = false;
    bool last_whole_objects = false;
    void dispatch_status_update(const nlohmann::json&, bool from_cached_snapshot,
                                bool whole_objects) override {
        ++dispatches;
        last_cached = from_cached_snapshot;
        last_whole_objects = whole_objects;
    }
};

PrinterDiscovery discovery_of(std::initializer_list<const char*> objects) {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json(std::vector<std::string>(objects.begin(), objects.end())));
    return hw;
}

struct SessionWiringFixture : public LVGLTestFixture {
    CountingClient client;
    MoonrakerAPI api{client, get_printer_state()};
    helix::HardwareChangeTracker changes;
    bool alive = true;
    int cycles = 0;
    std::vector<bool> passes; ///< hw_changed of each pass that reached after_core
    int dispatches_at_after_core = -1;
    int history_lists_at_after_core = -1;

    SessionWiringFixture() {
        auto& ts = helix::ToolState::instance();
        ts.deinit_subjects();
        ts.init_subjects(false);
        helix::FilamentSensorManager::instance().init_subjects();
        helix::sensors::WidthSensorManager::instance().init_subjects();
        helix::wire_discovery(api, client,
                              {changes, [this] { return alive; }, [this] { ++cycles; },
                               [this](helix::DiscoveryContext& ctx) {
                                   passes.push_back(ctx.hw_changed);
                                   dispatches_at_after_core = client.dispatches;
                                   history_lists_at_after_core = history_lists();
                               }});
    }

    ~SessionWiringFixture() override {
        drain();
        helix::init_subsystems_from_hardware(PrinterDiscovery{}, nullptr, nullptr);
        drain();
        // Discovery creates the global print-select panel on `api`.
        StaticPanelRegistry::instance().destroy_all();
        // A backend discovery built unregisters on `client` as it stops, so it
        // stops here, while the client is still alive.
        helix::AmsState::instance().clear_backends();
        helix::led::LedAutoState::instance().deinit();
        helix::led::LedController::instance().deinit();
        StandardMacros::instance().reset();
    }

    int history_lists() const {
        int n = 0;
        for (const auto& call : client.rpc_calls) {
            n += call.method == "server.history.list" ? 1 : 0;
        }
        return n;
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// One discovery as the WebSocket thread delivers it.
    void fire(const PrinterDiscovery& hw) {
        REQUIRE(client.on_hardware_discovered);
        REQUIRE(client.on_discovery_complete);
        client.on_hardware_discovered(hw);
        client.on_discovery_complete(hw, nlohmann::json{{"webhooks", {{"state", "ready"}}}}, 0);
    }
};

} // namespace

TEST_CASE_METHOD(SessionWiringFixture,
                 "a discovery fills the API's hardware and dispatches the status once",
                 "[session_wiring]") {
    fire(discovery_of({"extruder", "heater_bed", "gcode_macro PAUSE"}));
    drain();

    CHECK(api.hardware().has_heater_bed());
    CHECK(api.hardware().has_macro("PAUSE"));
    CHECK(StandardMacros::instance().is_initialized());
    // Dispatched as a replayed whole-object subscription.
    CHECK(client.dispatches == 1);
    CHECK(client.last_cached);
    CHECK(client.last_whole_objects);
    CHECK(cycles == 1);
    CHECK(passes == std::vector<bool>{true});
}

TEST_CASE_METHOD(SessionWiringFixture,
                 "before a reconnect's pass completes, the subsystems see its objects and the "
                 "readers keep the last completed pass",
                 "[session_wiring][discovery_owner]") {
    const auto& ps = get_printer_state();
    fire(discovery_of({"extruder", "heater_bed", "bed_mesh"}));
    drain();

    client.on_hardware_discovered(discovery_of({"extruder", "extruder1", "heater_bed"}));
    drain();

    CHECK(ps.temperature_state().extruders().count("extruder1") == 1);
    CHECK(ps.get_discovery().has_bed_mesh());
    CHECK(api.hardware().has_bed_mesh());
    CHECK(ps.get_capability_overrides().has_bed_mesh());
}

TEST_CASE_METHOD(SessionWiringFixture,
                 "after_core runs after the core steps and before the print history is released",
                 "[session_wiring]") {
    PrintHistoryManager history(&api, &client);
    history.hold_until_discovery();
    history.ensure_loaded(helix::HistoryScope::RECENT);
    REQUIRE(history_lists() == 0);
    set_print_history_manager(&history);

    fire(discovery_of({"extruder", "heater_bed"}));
    drain();
    set_print_history_manager(nullptr);

    CHECK(dispatches_at_after_core == 1);
    CHECK(history_lists_at_after_core == 0);
    CHECK(history_lists() >= 1);
}

TEST_CASE_METHOD(SessionWiringFixture, "a finished discovery tells the first-run tour",
                 "[session_wiring][tour]") {
    auto* cfg = helix::Config::get_instance();
    cfg->set<bool>("/tour/completed", true);
    cfg->set<int>("/tour/last_seen_version", helix::tour::kTourVersion);
    auto& tour = helix::tour::FirstRunTour::instance();
    tour.set_printer_ready(false);

    fire(discovery_of({"extruder", "heater_bed"}));
    drain();

    CHECK(tour.is_printer_ready());
}

TEST_CASE_METHOD(SessionWiringFixture,
                 "a pass for the previous printer or a closed session is dropped",
                 "[session_wiring]") {
    fire(discovery_of({"extruder", "heater_bed"}));
    // The switch to the next printer moves the epoch before the queue drains.
    helix::http_epoch::advance();
    drain();
    CHECK(passes.empty());

    fire(discovery_of({"extruder", "heater_bed"}));
    alive = false;
    drain();

    CHECK_FALSE(api.hardware().has_heater_bed());
    CHECK(client.dispatches == 0);
    CHECK(cycles == 0);
    CHECK(passes.empty());
}

// create_app_layout(): the app shell desktop and the ESP32 firmware both build. The
//        panels it holds are set up by setup_app_panels(), which needs a whole app.
//
// The navbar's printer menu reaches the session only through the callbacks the shell
// registers, and the navbar's printer icon only moves once its observers are installed.

namespace {

struct SessionShellFixture : public LVGLUITestFixture {
    lv_obj_t* shell = nullptr;
    std::string switched_to;
    int adds = 0;

    SessionShellFixture() {
        // A fresh icon: one some earlier case initialised would pass on its own.
        PrinterStatusIcon::instance().deinit_subjects();
        PrinterStatusIcon::instance().init_subjects();
        shell = helix::create_app_layout(
            test_screen(), [this](const std::string& id) { switched_to = id; }, [this] { ++adds; });
    }

    ~SessionShellFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        NavigationManager::instance().set_printer_callbacks(nullptr, nullptr);
        PrinterStatusIcon::instance().deinit_subjects();
        // The navigation holds the layout, the navbar and the widgets wire_events() made;
        // released here, before the shell they point into is deleted.
        NavigationManager::instance().deinit_subjects();
        if (shell) {
            lv_obj_delete(shell);
        }
    }

    static int icon_state() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "printer_icon_state"));
    }
};

} // namespace

TEST_CASE_METHOD(SessionShellFixture,
                 "the shell holds the navbar, reaches the session and follows the connection",
                 "[session_wiring][ui_integration]") {
    REQUIRE(shell != nullptr);
    CHECK(lv_obj_find_by_name(shell, "navbar") != nullptr);
    CHECK(lv_obj_find_by_name(shell, "panel_container") != nullptr);

    NavigationManager::instance().trigger_printer_switch("bravo");
    CHECK(switched_to == "bravo");
    NavigationManager::instance().trigger_add_printer();
    CHECK(adds == 1);

    REQUIRE(icon_state() == static_cast<int>(PrinterIconState::DISCONNECTED));
    auto& ps = get_printer_state();
    ps.set_klippy_state_sync(KlippyState::READY);
    lv_subject_set_int(ps.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(icon_state() == static_cast<int>(PrinterIconState::READY));
}

TEST_CASE("RuntimeConfig: a service is mocked only in test mode without its --real flag",
          "[runtime_config]") {
    struct Row {
        const char* service;
        bool (RuntimeConfig::*mocked)() const;
        bool RuntimeConfig::*use_real; // null: no --real flag
    };
    const Row rows[] = {
        {"wifi", &RuntimeConfig::should_mock_wifi, &RuntimeConfig::use_real_wifi},
        {"ethernet", &RuntimeConfig::should_mock_ethernet, &RuntimeConfig::use_real_ethernet},
        {"moonraker", &RuntimeConfig::should_mock_moonraker, &RuntimeConfig::use_real_moonraker},
        {"files", &RuntimeConfig::should_use_test_files, &RuntimeConfig::use_real_files},
        {"ams", &RuntimeConfig::should_mock_ams, &RuntimeConfig::use_real_ams},
        {"sensors", &RuntimeConfig::should_mock_sensors, &RuntimeConfig::use_real_sensors},
        {"usb", &RuntimeConfig::should_mock_usb, nullptr},
        {"mdns", &RuntimeConfig::should_mock_mdns, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.service);
        RuntimeConfig config;
        CHECK_FALSE((config.*row.mocked)()); // production
        config.test_mode = true;
        CHECK((config.*row.mocked)());
        if (row.use_real) {
            config.*row.use_real = true;
            CHECK_FALSE((config.*row.mocked)());
        }
    }

    RuntimeConfig no_ams;
    no_ams.test_mode = true;
    no_ams.disable_mock_ams = true;
    CHECK_FALSE(no_ams.should_mock_ams());
    no_ams.use_real_ams = true;
    CHECK_FALSE(no_ams.should_mock_ams());
}

TEST_CASE("RuntimeConfig: the splash is skipped by --skip-splash or test mode",
          "[runtime_config]") {
    struct Row {
        bool test_mode, skip_splash, skipped;
    };
    for (const Row& row :
         {Row{false, false, false}, Row{false, true, true}, Row{true, false, true}}) {
        CAPTURE(row.test_mode, row.skip_splash);
        RuntimeConfig config;
        config.test_mode = row.test_mode;
        config.skip_splash = row.skip_splash;
        CHECK(config.should_skip_splash() == row.skipped);
        CHECK(config.is_test_mode() == row.test_mode);
    }
}

namespace {

struct FakeRig {
    PrintState lifecycle = PrintState::Idle;
    bool ready = true;
    std::vector<std::string> calls;
    std::vector<bool> changes;

    ServiceMode mode{{
        [this] { return lifecycle; },
        [this] { return ready; },
        [this] { calls.emplace_back("hold"); },
        [this] { calls.emplace_back("release"); },
        [this] { calls.emplace_back("heaters_off"); },
        [this] { calls.emplace_back("motors_off"); },
        [this](bool a) { changes.push_back(a); },
    }};
};

} // namespace

TEST_CASE("service mode: entering holds the light, cools the heaters and releases the motors",
          "[service_mode]") {
    FakeRig rig;
    rig.mode.exit();
    CHECK(rig.calls.empty());
    CHECK(rig.changes.empty());

    CHECK(rig.mode.enter() == ServiceMode::EnterResult::Entered);
    CHECK(rig.mode.active());
    CHECK(rig.calls == std::vector<std::string>{"hold", "heaters_off", "motors_off"});
    CHECK(rig.changes == std::vector<bool>{true});

    CHECK(rig.mode.enter() == ServiceMode::EnterResult::AlreadyActive);
    CHECK(rig.calls.size() == 3);

    rig.mode.exit();
    CHECK_FALSE(rig.mode.active());
    CHECK(rig.calls.back() == "release");
    CHECK(rig.changes == std::vector<bool>{true, false});
}

TEST_CASE("service mode: a print starting from elsewhere ends it", "[service_mode]") {
    FakeRig rig;
    REQUIRE(rig.mode.enter() == ServiceMode::EnterResult::Entered);
    rig.mode.on_lifecycle(PrintState::Idle);
    CHECK(rig.mode.active());
    rig.mode.on_lifecycle(PrintState::Preparing);
    CHECK_FALSE(rig.mode.active());
    CHECK(rig.calls.back() == "release");
}

// What one SIGTERM delivery does (prestonbrown/helixscreen#2011).

TEST_CASE("heater hold: held until every holder releases or dies", "[sigterm][heater_hold]") {
    using helix::CleanupHold;
    REQUIRE_FALSE(CleanupHold::any_held_signal_safe());
    CleanupHold first;
    auto second = std::make_unique<CleanupHold>();
    first.set(true);
    first.set(true); // a repeat is not a second hold
    second->set(true);
    first.set(false);
    first.set(false); // nor is a repeat release
    CHECK(CleanupHold::any_held_signal_safe());
    second.reset();
    CHECK_FALSE(CleanupHold::any_held_signal_safe());
}
