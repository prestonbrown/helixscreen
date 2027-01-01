// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A printer whose Klipper is already broken when the screen starts: a config
// error at boot leaves Klippy in `error` before HelixScreen ever connects.
// Discovery's gate stops at that state, so nothing subscribed carries Klippy's
// reason, and the recovery dialog has no edge to fire on. These pin the whole
// path from the gate to the dialog, including the setup wizard in between.

#include "ui_emergency_stop.h"
#include "ui_wizard.h"
#include "ui_wizard_connection.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/fake_connection_test.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "error_wording.h"
#include "klippy_state.h"
#include "moonraker_client_mock.h"
#include "power_device_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "test_helpers/mock_client_subclass.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Klipper's own reason, verbatim from a Snapmaker U1 that refused to start.
constexpr const char* kConfigError =
    "Option 'preload_length' in section 'filament_feed left' must have maximum of 1500.0";

/// Runs the REAL discovery sequence; MoonrakerClientMock overrides
/// discover_printer() and would skip the gate.
class GateClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    void discover_printer_real() {
        MoonrakerClient::discover_printer([] {}, [](const std::string&) {});
    }

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                 uint32_t timeout_ms = 0, bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        if (hold_printer_info && method == "printer.info") {
            held = std::move(success_cb);
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    bool hold_printer_info = false;
    helix::SharedCallback<void(const json&)> held;
};

KlippyState klippy_state(PrinterState& ps) {
    return static_cast<KlippyState>(
        lv_subject_get_int(ps.network_state().get_klippy_state_subject()));
}

lv_obj_t* recovery_card() {
    return lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card");
}

/// The Connection step's status label, once the step's auto-probe (which writes it too) is done.
lv_obj_t* show_connection_step(LVGLTestFixture& fixture) {
    WizardConnectionStep* step = get_wizard_connection_step();
    helix::test::ScopedFakeConnectionTest net; // runs the probe inline
    ui_wizard_init_subjects();
    step->init_subjects();
    lv_obj_t* root = step->create(fixture.test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* status = lv_obj_find_by_name(root, "connection_status_text");
    REQUIRE(status != nullptr);
    fixture.process_lvgl(150); // fires the probe's one-shot timer
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "connection_testing")) == 0);
    return status;
}

std::string recovery_label(const char* name) {
    lv_obj_t* card = recovery_card();
    REQUIRE(card != nullptr);
    lv_obj_t* label = lv_obj_find_by_name(card, name);
    REQUIRE(label != nullptr);
    return lv_label_get_text(label);
}

/// The overlay wired the way PrinterSession wires it, on a fresh PrinterState
/// that has heard nothing from Moonraker yet.
class StartupFaultFixture : public LVGLUITestFixture {
  public:
    StartupFaultFixture() {
        // The overlay is a process-wide singleton: a fresh subject cycle drops any
        // dialog an earlier test left it holding.
        auto& estop = EmergencyStopOverlay::instance();
        estop.deinit_subjects();
        estop.init_subjects();
        set_wizard_active(false);
        estop.init(state(), api());
        estop.create();
        process_lvgl(50);
    }
    ~StartupFaultFixture() override {
        set_wizard_active(false);
        EmergencyStopOverlay::instance().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain();
    }

    void report(const char* klippy, const std::string& message) {
        state().apply_klippy_status(json{{"state", klippy}, {"state_message", message}});
        process_lvgl(100);
    }
};

} // namespace

TEST_CASE("Discovery onto an errored Klippy fetches its state and reason",
          "[klippy_startup_fault][discovery]") {
    LVGLTestFixture fixture;
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    ps.network_state().reset_klippy_state_freshness();

    helix::testing::ShutdownFirst<GateClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::ERROR);
    client.set_klippy_error_message(kConfigError);

    client.discover_printer_real();
    helix::ui::UpdateQueue::instance().drain();

    // The gate stops discovery before any subscription, and it is the only
    // thing that knew Klippy's state: without the fetch this stays at the
    // SHUTDOWN placeholder with no reason at all.
    CHECK(ps.network_state().klippy_state_reported());
    CHECK(klippy_state(ps) == KlippyState::ERROR);
    CHECK(ps.network_state().get_klippy_fault_message() == kConfigError);
}

TEST_CASE_METHOD(StartupFaultFixture,
                 "a printer broken at connect shows Klipper's own words once, under the wording",
                 "[klippy_startup_fault][recovery][error-wording][config_error][qidi]") {
    struct Row {
        const char* state;
        const char* reported;
        const char* klipper; ///< Klipper's words as the dialog must carry them
        const char* title;   ///< the exact title, where the row pins one
        bool worded_title;   ///< neither of the generic titles
        bool wording_above;
    };
    const Row row = GENERATE(values<Row>({
        {"error", "MCU 'mcu' shutdown: Some reason no row words", "Some reason no row words",
         "Printer Error", false, false},
        // A firmware envelope with an opaque code, carrying Klipper's own config error.
        {"error",
         R"({"coded": "0003-0522-0000-0003", "msg": "Option 'sensor_typ' is not )"
         R"(valid in section 'extruder'"})",
         "Option 'sensor_typ' is not valid in section 'extruder'",
         "Unknown setting in the configuration", false, true},
        {"shutdown", "Code:QDE_004_008; Message:Extruder unloading failure.",
         "Extruder unloading failure.", nullptr, false, false},
        {"shutdown", "MCU 'mcu' shutdown: Timer too close", "MCU 'mcu' shutdown: Timer too close",
         nullptr, true, true},
        // The same state as the placeholder, so the subject has no change to announce.
        {"shutdown", "Shutdown due to M112 command", "Shutdown due to M112 command", nullptr, false,
         false},
        {"error", kConfigError, kConfigError, "A setting has a value Klipper can't use", false,
         true},
    }));
    CAPTURE(row.reported);
    PrinterDiscovery hw;
    if (std::string(row.reported).find("QDE_") != std::string::npos) {
        hw.parse_objects(json::array({"box_extras", "extruder"}));
    }
    get_printer_state().set_hardware(hw);
    struct Restore {
        ~Restore() {
            get_printer_state().set_hardware(PrinterDiscovery{});
        }
    } restore;

    report(row.state, row.reported);

    REQUIRE(recovery_card() != nullptr);
    const std::string message = recovery_label("recovery_message");
    const auto at = message.find(row.klipper);
    REQUIRE(at != std::string::npos);
    CHECK(message.find(row.klipper, at + 1) == std::string::npos);
    if (row.wording_above)
        CHECK(at > 0);
    if (row.title) {
        CHECK(recovery_label("recovery_title") == lv_tr(row.title));
    }
    if (row.worded_title) {
        CHECK(recovery_label("recovery_title") != lv_tr("Printer Shutdown"));
        CHECK(recovery_label("recovery_title") != lv_tr("Printer Error"));
    }
    if (std::string(row.reported) == kConfigError) {
        CHECK(message.find(lv_tr("Correct the value in the printer's configuration, then "
                                 "restart Klipper.")) != std::string::npos);
        // Firmware Restart is what reloads the fixed file, so the row stays.
        lv_obj_t* actions = lv_obj_find_by_name(recovery_card(), "recovery_restart_actions");
        REQUIRE(actions != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(actions));
    }
}

TEST_CASE_METHOD(StartupFaultFixture,
                 "a Klippy in error at connect shows as that while printer.info hangs",
                 "[klippy_startup_fault][recovery][discovery][slow]") {
    // An older fault's reason must not pass for this one's.
    state().apply_klippy_status(json{{"state_message", "MCU 'mcu' shutdown: Timer too close"}});
    state().network_state().reset_klippy_state_freshness();
    helix::testing::ShutdownFirst<GateClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::ERROR);
    client.hold_printer_info = true;
    int disconnects = 0;
    client.register_event_handler([&](const MoonrakerEvent& evt) {
        disconnects += evt.type == MoonrakerEventType::KLIPPY_DISCONNECTED;
    });

    client.discover_printer_real();
    process_lvgl(100);
    CHECK(klippy_state(state()) == KlippyState::ERROR);
    CHECK(recovery_card() == nullptr); // waiting a moment for the reason

    process_lvgl(2500);
    REQUIRE(recovery_card() != nullptr);
    CHECK(recovery_label("recovery_title") == lv_tr("Printer Error"));
    CHECK(recovery_label("recovery_message").find("Timer too close") == std::string::npos);

    MoonrakerClientTestAccess::age_klippy_state_poll(client, std::chrono::seconds(121));
    MoonrakerClientTestAccess::health_tick(client);
    process_lvgl(100);
    CHECK(disconnects == 0);

    REQUIRE(client.held);
    client.held(json{{"result", {{"state", "error"}, {"state_message", kConfigError}}}});
    process_lvgl(100);
    CHECK(recovery_label("recovery_message").find("preload_length") != std::string::npos);
}

TEST_CASE_METHOD(StartupFaultFixture,
                 "the startup dialog waits for a report and the wizard, and leaves when ready",
                 "[klippy_startup_fault][recovery][wizard]") {
    // The placeholder is SHUTDOWN, and a dialog for it flashes on every launch.
    REQUIRE_FALSE(state().network_state().klippy_state_reported());
    process_lvgl(200);
    CHECK(recovery_card() == nullptr);

    // Nor does it prove Klipper has halted: a restart still asks.
    lv_xml_get_event_cb(nullptr, "advanced_firmware_restart_clicked")(nullptr);
    process_lvgl(50);
    REQUIRE_FALSE(helix::test::top_modal_text().empty());
    helix::test::answer_top_modal("btn_secondary");
    process_lvgl(50);

    set_wizard_active(true);
    process_lvgl(50);
    report("ready", "Printer is ready");
    set_wizard_active(false);
    process_lvgl(200);
    CHECK(recovery_card() == nullptr);

    set_wizard_active(true);
    process_lvgl(50);
    report("error", kConfigError);
    process_lvgl(200);
    REQUIRE(recovery_card() == nullptr);
    set_wizard_active(false);
    process_lvgl(100);
    REQUIRE(recovery_card() != nullptr);
    CHECK(recovery_label("recovery_message").find("preload_length") != std::string::npos);

    report("ready", "Printer is ready");
    process_lvgl(100);
    CHECK(recovery_card() == nullptr);
}

TEST_CASE_METHOD(StartupFaultFixture, "a powered-off device explains a stopped Klipper, or not",
                 "[klippy_startup_fault][power][recovery]") {
    constexpr const char* kUnreachable = "mcu 'mcu': Unable to connect";
    constexpr const char* kTimer = "MCU 'mcu' shutdown: Timer too close";
    struct Row {
        const char* name;
        const char* printer_power;
        const char* bound;    ///< device bound to Klipper, or nullptr
        const char* reported; ///< nullptr: Klipper stops with no message after a power-off
        bool dialog;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"MCU unreachable, power off", "off", nullptr, kUnreachable, false},
        {"MCU unreachable, power on", "on", nullptr, kUnreachable, true},
        {"config error, power off", "off", nullptr, kConfigError, true},
        {"bound device off", "off", "printer", nullptr, false},
        {"bound device on", "off", "light", nullptr, true},
        {"unrelated device off", "off", nullptr, nullptr, true},
        {"bound device in error", "error", "printer", nullptr, true},
        {"reported fault, bound device off", "off", "printer", kTimer, true},
    }));
    INFO(row.name);
    struct PowerReset {
        ~PowerReset() {
            PowerDeviceState::instance().deinit_subjects();
        }
    } power_reset;
    auto& power = PowerDeviceState::instance();
    power.set_devices(
        {PowerDevice{"printer", "gpio", "off", false}, PowerDevice{"light", "gpio", "on", false}});
    power.set_klipper_bound_devices({});
    if (row.bound)
        power.set_klipper_bound_devices({row.bound});
    power.update_device_status("printer", row.printer_power);

    const bool silent_stop = row.reported == nullptr;
    const bool stop_of_running_klipper = silent_stop || row.reported == kTimer;
    if (stop_of_running_klipper) {
        report("ready", "");
        REQUIRE(recovery_card() == nullptr);
    }
    if (silent_stop) {
        // A power-off arms a suppression window, and notify_klippy_disconnected carries no
        // message, so the decision is made when the window expires.
        EmergencyStopOverlay::instance().suppress_recovery_dialog(50);
        state().set_klippy_state(KlippyState::SHUTDOWN);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(200);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
    } else {
        report(stop_of_running_klipper ? "shutdown" : "error", row.reported);
    }

    CHECK((recovery_card() != nullptr) == row.dialog);
    if (row.dialog && row.reported == kUnreachable)
        CHECK(recovery_label("recovery_message").find(kUnreachable) != std::string::npos);
}

TEST_CASE("Discovery learns which power devices stop Klipper",
          "[klippy_startup_fault][power][discovery]") {
    LVGLTestFixture fixture;
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    struct PowerReset {
        ~PowerReset() {
            PowerDeviceState::instance().deinit_subjects();
        }
    } power_reset;

    helix::testing::ShutdownFirst<GateClient> client;
    client.set_klippy_state(MoonrakerClientMock::KlippyState::ERROR);
    client.set_klippy_error_message(kConfigError);
    client.discover_printer_real();
    helix::ui::UpdateQueue::instance().drain();

    auto& power = PowerDeviceState::instance();
    REQUIRE_FALSE(power.klipper_bound_device_off());

    power.update_device_status("printer_psu", "off");
    helix::ui::UpdateQueue::instance().drain();
    CHECK(power.klipper_bound_device_off());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The wizard's Connection step shows the current printer's Klipper reason",
                 "[klippy_startup_fault][wizard][connection]") {
    state().apply_klippy_status(json{{"state", "error"}, {"state_message", "Old printer fault"}});
    process_lvgl(50);
    REQUIRE(state().network_state().get_klippy_fault_message() == "Old printer fault");

    // Add Printer and a switch tear printer state down and build it again for the next
    // printer, which has reported nothing yet.
    state().deinit_subjects();
    state().init_subjects(true);
    CHECK(state().network_state().get_klippy_fault_message().empty());

    lv_obj_t* status = show_connection_step(*this);
    // Discovery gives up first; the reason lands a round trip later.
    get_wizard_connection_step()->allow_continue_without_klipper();
    process_lvgl(50);
    CHECK(std::string(lv_label_get_text(status)).find("Old printer fault") == std::string::npos);

    state().apply_klippy_status(json{{"state", "error"}, {"state_message", kConfigError}});
    process_lvgl(100);
    CHECK(std::string(lv_label_get_text(status)).find(kConfigError) != std::string::npos);
    get_wizard_connection_step()->cleanup();
}
