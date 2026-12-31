// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A printer whose Klipper is already broken when the screen starts: a config
// error at boot leaves Klippy in `error` before HelixScreen ever connects.
// Discovery's gate stops at that state, so nothing subscribed carries Klippy's
// reason, and the recovery dialog has no edge to fire on. These pin the whole
// path from the gate to the dialog, including the setup wizard in between.

#include "ui_emergency_stop.h"
#include "ui_update_queue.h"
#include "ui_wizard.h"
#include "ui_wizard_connection.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/fake_connection_test.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "app_globals.h"
#include "klippy_state.h"
#include "moonraker_client_mock.h"
#include "power_device_state.h"
#include "printer_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Klipper's own reason, verbatim from a Snapmaker U1 that refused to start.
constexpr const char* kConfigError =
    "Option 'preload_length' in section 'filament_feed left' must have maximum of 1500.0";

/// Runs the REAL discovery sequence; MoonrakerClientMock overrides
/// discover_printer() and would skip the gate.
class GateClient : public MoonrakerClientMock {
  public:
    using MoonrakerClientMock::MoonrakerClientMock;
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
        auto& estop = EmergencyStopOverlay::instance();
        EmergencyStopOverlayTestAccess::reset_recovery_reason(estop);
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
        EmergencyStopOverlayTestAccess::reset_pending_recovery_reason(estop);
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

    GateClient client;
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

TEST_CASE("Klipper config errors are told apart from other faults",
          "[klippy_startup_fault][config_error]") {
    CHECK(is_klippy_config_error(kConfigError));
    CHECK(is_klippy_config_error("Option 'max_temp' in section 'extruder' must be specified"));
    CHECK(is_klippy_config_error("Section 'fan_generic foo' is not a valid config section"));
    CHECK(is_klippy_config_error("Unable to open config file /home/pi/printer_data/printer.cfg"));
    CHECK(is_klippy_config_error("Unknown pin chip name 'toolboard'"));

    CHECK_FALSE(is_klippy_config_error(""));
    CHECK_FALSE(is_klippy_config_error("MCU 'mcu' shutdown: Timer too close"));
    CHECK_FALSE(is_klippy_config_error("Shutdown due to M112 command"));
    CHECK_FALSE(is_klippy_config_error("mcu 'mcu': Unable to connect"));
}

TEST_CASE_METHOD(StartupFaultFixture,
                 "a Klippy in error at connect shows as that while printer.info hangs",
                 "[klippy_startup_fault][recovery][discovery][slow]") {
    // An older fault's reason must not pass for this one's.
    state().apply_klippy_status(json{{"state_message", "MCU 'mcu' shutdown: Timer too close"}});
    state().network_state().reset_klippy_state_freshness();
    GateClient client;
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

TEST_CASE_METHOD(StartupFaultFixture, "Nothing shows before Klippy reports a state",
                 "[klippy_startup_fault][recovery]") {
    // The placeholder is SHUTDOWN, and a dialog for it flashes on every launch.
    REQUIRE_FALSE(state().network_state().klippy_state_reported());
    process_lvgl(200);
    CHECK(recovery_card() == nullptr);
    CHECK(EmergencyStopOverlayTestAccess::recovery_reason(EmergencyStopOverlay::instance()) ==
          RecoveryReason::NONE);

    // Nor does it prove Klipper has halted: a restart still asks.
    lv_xml_get_event_cb(nullptr, "advanced_firmware_restart_clicked")(nullptr);
    process_lvgl(50);
    REQUIRE_FALSE(helix::test::top_modal_text().empty());
    helix::test::answer_top_modal("btn_secondary");
    process_lvgl(50);
}

TEST_CASE_METHOD(StartupFaultFixture, "A printer in error at connect shows Klipper's reason",
                 "[klippy_startup_fault][recovery]") {
    report("error", "MCU 'mcu' shutdown: Timer too close");

    REQUIRE(recovery_card() != nullptr);
    CHECK(recovery_label("recovery_message").find("Timer too close") != std::string::npos);
    CHECK(recovery_label("recovery_title") == lv_tr("Printer Error"));
}

TEST_CASE_METHOD(StartupFaultFixture, "A printer already shut down at connect shows the dialog",
                 "[klippy_startup_fault][recovery]") {
    // Same value as the placeholder, so the subject has no change to announce.
    report("shutdown", "Shutdown due to M112 command");

    REQUIRE(recovery_card() != nullptr);
    CHECK(recovery_label("recovery_message").find("M112") != std::string::npos);
}

TEST_CASE_METHOD(StartupFaultFixture, "A fault during the setup wizard shows once it completes",
                 "[klippy_startup_fault][recovery][wizard]") {
    set_wizard_active(true);
    process_lvgl(50);

    report("error", kConfigError);
    process_lvgl(200);
    REQUIRE(recovery_card() == nullptr);

    set_wizard_active(false);
    process_lvgl(100);

    REQUIRE(recovery_card() != nullptr);
    CHECK(recovery_label("recovery_message").find("preload_length") != std::string::npos);
}

TEST_CASE_METHOD(StartupFaultFixture, "Closing the wizard over a healthy printer shows nothing",
                 "[klippy_startup_fault][recovery][wizard]") {
    set_wizard_active(true);
    process_lvgl(50);
    report("ready", "Printer is ready");

    set_wizard_active(false);
    process_lvgl(200);
    CHECK(recovery_card() == nullptr);
}

TEST_CASE_METHOD(StartupFaultFixture,
                 "A config error says the config needs fixing and keeps both restarts",
                 "[klippy_startup_fault][recovery][config_error]") {
    report("error", kConfigError);
    REQUIRE(recovery_card() != nullptr);

    CHECK(recovery_label("recovery_title") == lv_tr("Klipper Config Error"));
    const std::string message = recovery_label("recovery_message");
    CHECK(message.find(lv_tr("Klipper could not load its configuration. Fix the setting below "
                             "in the printer's config files, then restart Klipper.")) == 0);
    CHECK(message.find(kConfigError) != std::string::npos);

    // Firmware Restart is what reloads the fixed file, so the row stays.
    lv_obj_t* actions = lv_obj_find_by_name(recovery_card(), "recovery_restart_actions");
    REQUIRE(actions != nullptr);
    CHECK_FALSE(lv_obj_has_flag(actions, LV_OBJ_FLAG_HIDDEN));
}

TEST_CASE_METHOD(StartupFaultFixture, "A mainboard powered off at connect shows no dialog",
                 "[klippy_startup_fault][power]") {
    constexpr const char* kUnreachable = "mcu 'mcu': Unable to connect";
    struct PowerReset {
        ~PowerReset() {
            PowerDeviceState::instance().deinit_subjects();
        }
    } power_reset;

    SECTION("the printer's power device is off") {
        PowerDeviceState::instance().set_devices({PowerDevice{"printer", "gpio", "off", false}});
        report("error", kUnreachable);
        CHECK(recovery_card() == nullptr);
    }
    SECTION("the power device is on, so the MCU really is unreachable") {
        PowerDeviceState::instance().set_devices({PowerDevice{"printer", "gpio", "on", false}});
        report("error", kUnreachable);
        REQUIRE(recovery_card() != nullptr);
        CHECK(recovery_label("recovery_message").find(kUnreachable) != std::string::npos);
    }
    SECTION("a config error still shows while the power is off") {
        PowerDeviceState::instance().set_devices({PowerDevice{"printer", "gpio", "off", false}});
        report("error", kConfigError);
        CHECK(recovery_card() != nullptr);
    }
}

TEST_CASE_METHOD(StartupFaultFixture, "A power-off that stops Klipper shows no dialog",
                 "[klippy_startup_fault][power][recovery]") {
    struct PowerReset {
        ~PowerReset() {
            PowerDeviceState::instance().deinit_subjects();
        }
    } power_reset;
    auto& power = PowerDeviceState::instance();
    power.set_devices(
        {PowerDevice{"printer", "gpio", "off", false}, PowerDevice{"light", "gpio", "on", false}});
    report("ready", "");
    REQUIRE(recovery_card() == nullptr);

    // A power-off arms a suppression window, and notify_klippy_disconnected carries
    // no message, so the decision is made when the window expires.
    const auto settle = [&] {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(200);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
    };
    const auto klipper_stops = [&] {
        EmergencyStopOverlay::instance().suppress_recovery_dialog(50);
        state().set_klippy_state(KlippyState::SHUTDOWN);
        settle();
    };

    SECTION("the device bound to Klipper is off") {
        power.set_klipper_bound_devices({"printer"});
        klipper_stops();
        CHECK(recovery_card() == nullptr);
    }
    SECTION("a bound device that is on leaves the stop unexplained") {
        power.set_klipper_bound_devices({"light"});
        klipper_stops();
        CHECK(recovery_card() != nullptr);
    }
    SECTION("an unrelated device being off explains nothing") {
        power.set_klipper_bound_devices({});
        klipper_stops();
        CHECK(recovery_card() != nullptr);
    }
    SECTION("a bound device in error says nothing about Klipper") {
        power.set_klipper_bound_devices({"printer"});
        power.update_device_status("printer", "error");
        klipper_stops();
        CHECK(recovery_card() != nullptr);
    }
    SECTION("a fault Klipper reported shows even with the device off") {
        power.set_klipper_bound_devices({"printer"});
        report("shutdown", "MCU 'mcu' shutdown: Timer too close");
        CHECK(recovery_card() != nullptr);
    }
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

    GateClient client;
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

TEST_CASE("Klipper's MCU connect failures are told apart from other faults",
          "[klippy_startup_fault][power]") {
    CHECK(is_klippy_mcu_connect_error("mcu 'mcu': Unable to connect"));
    CHECK(is_klippy_mcu_connect_error("mcu 'toolboard': Unable to connect\nOnce the underlying "
                                      "issue is corrected, use the \"FIRMWARE_RESTART\" command"));
    CHECK(is_klippy_mcu_connect_error("mcu 'mcu': Timeout on connect"));

    CHECK_FALSE(is_klippy_mcu_connect_error(""));
    CHECK_FALSE(is_klippy_mcu_connect_error("MCU 'mcu' shutdown: Timer too close"));
    CHECK_FALSE(is_klippy_mcu_connect_error(kConfigError));
}

TEST_CASE_METHOD(StartupFaultFixture, "Klipper coming up after a startup fault dismisses it",
                 "[klippy_startup_fault][recovery]") {
    report("error", kConfigError);
    REQUIRE(recovery_card() != nullptr);

    report("ready", "Printer is ready");
    process_lvgl(100);
    CHECK(recovery_card() == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "The wizard's Connection step shows Klipper's reason",
                 "[klippy_startup_fault][wizard][connection]") {
    lv_obj_t* status = show_connection_step(*this);

    // Discovery gives up first; the reason lands a round trip later.
    get_wizard_connection_step()->allow_continue_without_klipper();
    process_lvgl(50);
    CHECK(std::string(lv_label_get_text(status)).find("preload_length") == std::string::npos);

    state().apply_klippy_status(json{{"state", "error"}, {"state_message", kConfigError}});
    process_lvgl(100);

    CHECK(std::string(lv_label_get_text(status)).find(kConfigError) != std::string::npos);
    get_wizard_connection_step()->cleanup();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A printer switch does not carry the old printer's Klipper error into the wizard",
                 "[klippy_startup_fault][wizard][connection]") {
    state().apply_klippy_status(json{{"state", "error"}, {"state_message", kConfigError}});
    process_lvgl(50);
    REQUIRE(state().network_state().get_klippy_fault_message() == kConfigError);

    // Add Printer and a switch tear printer state down and build it again for
    // the next printer, which has reported nothing yet.
    state().deinit_subjects();
    state().init_subjects(true);
    CHECK(state().network_state().get_klippy_fault_message().empty());

    lv_obj_t* status = show_connection_step(*this);
    get_wizard_connection_step()->allow_continue_without_klipper();
    process_lvgl(50);
    CHECK(std::string(lv_label_get_text(status)).find("preload_length") == std::string::npos);
    get_wizard_connection_step()->cleanup();
}
