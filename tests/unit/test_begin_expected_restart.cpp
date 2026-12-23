// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// begin_expected_klippy_restart() is the initiation half of the klippy-restart contract
// (the READY observer in ui_emergency_stop.cpp completes it): one INFO toast, no history
// row, and both suppression windows armed. Each flow arms the disconnect window on the
// api it sends through, so the global api stays unset.

#include "ui_emergency_stop.h"
#include "ui_panel_bed_mesh.h"
#include "ui_panel_calibration_pid.h"
#include "ui_panel_input_shaper.h"
#include "ui_toast_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/bed_mesh_panel_test_access.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/input_shaper_panel_test_access.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/pid_calibration_panel_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "save_config_restart.h"
#include "z_offset_utils.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

class ExpectedRestartFixture : public LVGLTestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPIMock api{client, state};

    struct Shown {
        ToastSeverity severity;
        std::string message;
    };
    std::vector<Shown> toasts;
    std::vector<std::string> notifications;

    ExpectedRestartFixture() {
        state.init_subjects(false);
        helix::ui::set_test_toast_hook([this](ToastSeverity severity, const std::string& m,
                                              uint32_t) { toasts.push_back({severity, m}); });
        auto note = [this](const std::string& m) { notifications.push_back(m); };
        helix::ui::set_test_notification_info_hook(note);
        helix::ui::set_test_notification_warning_hook(note);
        // The ERROR hook matters as much as the other two here: BedMeshPanel
        // reports through NOTIFY_ERROR while InputShaperPanel calls ToastManager
        // directly. Leaving it uninstalled made a bed-mesh failure invisible to
        // this fixture, which is why the #1359 toast survived a test suite that
        // drove the exact flow that produced it.
        helix::ui::set_test_notification_error_hook(note);
        client.clear_gcode_script_history();
        EmergencyStopOverlayTestAccess::reset_suppression(EmergencyStopOverlay::instance());
    }

    ~ExpectedRestartFixture() override {
        helix::ui::set_test_toast_hook(nullptr);
        helix::ui::set_test_notification_info_hook(nullptr);
        helix::ui::set_test_notification_warning_hook(nullptr);
        helix::ui::set_test_notification_error_hook(nullptr);
        EmergencyStopOverlayTestAccess::reset_suppression(EmergencyStopOverlay::instance());
        settle();
    }

    /// No panel may surface the rpc failure that SAVE_CONFIG's own restart
    /// causes. Klipper never acks the command, so that error arrives on EVERY
    /// save including the ones that worked; a panel that renders it is telling
    /// the user a successful save failed (prestonbrown/helixscreen#1359).
    bool no_failure_reported() const {
        const auto is_failure = [](const std::string& m) {
            return m == "Failed to save configuration";
        };
        return std::none_of(toasts.begin(), toasts.end(),
                            [&](const Shown& t) { return is_failure(t.message); }) &&
               std::none_of(notifications.begin(), notifications.end(), is_failure);
    }

    // Drains until the queue stops producing work: the helper queues its
    // toast, and RPC callbacks hop the queue again before side effects land.
    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE("a restart-causing save arms both windows and shows one INFO toast",
          "[recovery][expectedrestart][bedmesh][1359][save_config_policy]") {
    struct Row {
        const char* name;
        void (*save)(ExpectedRestartFixture&);
        std::vector<std::string> gcode;
    };
    const Row rows[] = {
        {"the helper",
         [](ExpectedRestartFixture& f) {
             helix::ui::begin_expected_klippy_restart("Saving config... Klipper will restart.",
                                                      &f.api);
             f.settle();
         },
         {}},
        {"bed mesh",
         [](ExpectedRestartFixture& f) {
             BedMeshPanel panel;
             panel.set_api(&f.api);
             panel.init_subjects();
             helix::ui::BedMeshPanelTestAccess::save_config(panel);
             f.settle();
         },
         {"SAVE_CONFIG"}},
        {"PID",
         [](ExpectedRestartFixture& f) {
             PIDCalibrationPanel panel;
             panel.init_subjects();
             panel.set_api(&f.api);
             helix::ui::PIDCalibrationPanelTestAccess::send_save_config(panel);
             f.settle();
         },
         {"SAVE_CONFIG"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ExpectedRestartFixture f;
        row.save(f);

        CHECK(f.client.gcode_script_history() == row.gcode);
        CHECK(EmergencyStopOverlay::instance().is_recovery_suppressed());
        CHECK(f.api.suppress_disconnect_modal_calls() == 1);
        CHECK(f.api.last_suppress_disconnect_modal_ms() == 15000);
        CHECK(f.no_failure_reported()); // the dropped rpc must never reach the user (#1359)
        REQUIRE(f.toasts.size() == 1);
        CHECK(f.toasts[0].severity == ToastSeverity::INFO);
        CHECK_FALSE(f.toasts[0].message.empty());
        CHECK(f.notifications.empty()); // direct toast, no history row
    }
}

TEST_CASE_METHOD(ExpectedRestartFixture, "the recovery window outlasts a real config-write restart",
                 "[recovery][expectedrestart]") {
    // A K2 Plus takes ~17s from SAVE_CONFIG to klippy READY. A window that
    // expires first puts a "Printer Shutdown" dialog on screen in the middle of
    // a Save that succeeded, then dismisses it a couple of seconds later when
    // klippy reports ready.
    //
    // lv_tick_inc() rather than process_lvgl(): is_recovery_suppressed() only
    // reads the tick, so no timer needs to come due and 17s of virtual time
    // costs nothing here.
    helix::ui::begin_expected_klippy_restart("Saving config... Klipper will restart.", &api);
    settle();
    REQUIRE(EmergencyStopOverlay::instance().is_recovery_suppressed());

    lv_tick_inc(17000);
    CHECK(EmergencyStopOverlay::instance().is_recovery_suppressed());

    // ...and still lets go, so a host that goes down and stays down is reported.
    lv_tick_inc(4000);
    CHECK_FALSE(EmergencyStopOverlay::instance().is_recovery_suppressed());
}

TEST_CASE_METHOD(ExpectedRestartFixture, "input-shaper SAVE_CONFIG initiates the restart contract",
                 "[expectedrestart][1359]") {
    // The settings layer takes no change while the app's Klippy is not ready.
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    InputShaperPanel panel;
    panel.set_api(&client, &api);
    // The merged panel refuses to SAVE_CONFIG with nothing selected (the
    // chip-selection feature on devel), so seed one calibrated axis or the
    // save returns early and no restart is initiated. A fast mock restart plus
    // a short monitor timeout: the health monitor sees Klippy READY and
    // finishes instead of waiting out the 30s default while holding
    // references into this stack frame.
    helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                             helix::ConnectionState::CONNECTED);
    client.set_simulation_speedup(1000.0);
    ::InputShaperPanelTestAccess::set_save_restart_timeout_ms(panel, 1200);
    InputShaperResult seeded;
    seeded.axis = 'X';
    seeded.shaper_type = "mzv";
    seeded.shaper_freq = 45.0f;
    ::InputShaperPanelTestAccess::seed_axis(panel, 'X', seeded, {{"MZV", 45.0f, {}}}, 0);
    api.set_config_files({
        {"printer.cfg", "[include conf.d/*.cfg]\n[printer]\nkinematics: corexy\n"},
        {"conf.d/options.cfg",
         "[input_shaper]\nshaper_freq_x: 47.4\nshaper_type_x: mzv\nshaper_freq_y: 35.0\n"},
    });
    helix::ui::InputShaperPanelTestAccess::save_configuration(panel);
    // The save chain runs on HttpExecutor::fast(); join it before reading the
    // script history, then drain the queue hops (the toast).
    wait_until([] { return helix::http::HttpExecutor::fast().inflight() == 0; }, 5000);
    settle();

    // The merged save chain (chip-selection flow) uploads the edited config
    // through the file API rather than scripting SAVE_CONFIG, so the script
    // history's equivalent is the uploaded options.cfg.
    const auto uploaded = api.get_uploaded_config("conf.d/options.cfg");
    REQUIRE(uploaded.has_value());
    // The seeded X frequency was 47.4; the seeded selection says 45, so the
    // uploaded file proves the save chain ran and wrote the chip's pick.
    CHECK(uploaded->find("shaper_freq_x: 45") != std::string::npos);
    CHECK(uploaded->find("shaper_freq_x: 47.4") == std::string::npos);

    CHECK(EmergencyStopOverlay::instance().is_recovery_suppressed());
    CHECK(api.suppress_disconnect_modal_calls() == 1);

    // SAVE_CONFIG's rpc is ALWAYS dropped by the restart it triggers, so the
    // mock fails it by design. That must not reach the user: reporting it cost
    // every successful save a red "Failed to save configuration"
    // (prestonbrown/helixscreen#1359). Assert the absence of the failure
    // directly: a find_if hunting for the initiation toast AMONG the failure
    // toasts would tolerate exactly the bug.
    CHECK(no_failure_reported());

    // The initiation toast must be INFO - not the WARNING this flow used before
    // the helper; an expected restart is not a fault, and it pairs with the
    // SUCCESS completion toast.
    //
    // Only the FIRST toast is contract. Whether the completion toast lands
    // inside this test's wait depends on how fast the health monitor sees the
    // mock back, so a trailing SUCCESS is allowed rather than counted; the
    // #1359 regression is held by no_failure_reported() above.
    REQUIRE_FALSE(toasts.empty());
    CHECK(toasts[0].severity == ToastSeverity::INFO);
    CHECK_FALSE(toasts[0].message.empty());
    for (size_t i = 1; i < toasts.size(); ++i) {
        INFO("trailing toast: " << toasts[i].message);
        CHECK(toasts[i].severity == ToastSeverity::SUCCESS);
    }
    CHECK(notifications.empty());
}

// On Kalico, SAVE_CONFIG RESTART=0 writes the file and keeps Klipper up, but
// the running Klipper only has what the staging command already applied. The
// watch reads what is pending first: a bed mesh profile is live, so it saves
// without a restart and settles on the reply; a probe z_offset is not, so it
// takes the restart path exactly as mainline does.

TEST_CASE_METHOD(ExpectedRestartFixture,
                 "Kalico: a bed-mesh save sends RESTART=0 and arms no restart contract",
                 "[expectedrestart][bedmesh][save_config_policy]") {
    helix::ScopedEnv kalico{"HELIX_MOCK_KALICO", "1"};
    helix::writable_hardware(api).apply_printer_info(
        json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    api.execute_gcode("BED_MESH_PROFILE SAVE=kalico", nullptr, nullptr);
    settle();
    client.clear_gcode_script_history();

    BedMeshPanel panel;
    panel.set_api(&api);
    panel.init_subjects();
    helix::ui::BedMeshPanelTestAccess::save_config(panel);
    settle();

    const auto& hist = client.gcode_script_history();
    REQUIRE(hist.size() == 1);
    CHECK(hist[0] == "SAVE_CONFIG RESTART=0");
    CHECK_FALSE(EmergencyStopOverlay::instance().is_recovery_suppressed());
    CHECK(api.suppress_disconnect_modal_calls() == 0);
    CHECK(toasts.empty());
    CHECK(no_failure_reported());
}

// Klipper drops SAVE_CONFIG's reply when it restarts (the mock fails the rpc), so nothing
// is known until it is back: neither a failure (#1359) nor a success. Kalico restarts here
// too, since the probe reads z_offset at startup.
TEST_CASE("z-offset apply-and-save survives the rpc its own restart drops",
          "[expectedrestart][zoffset][1359][save_config_policy]") {
    for (bool kalico : {false, true}) {
        CAPTURE(kalico);
        ExpectedRestartFixture f;
        helix::ScopedEnv env{"HELIX_MOCK_KALICO", kalico ? "1" : nullptr};
        if (kalico) {
            helix::writable_hardware(f.api).apply_printer_info(
                json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
        }
        // SaveConfigWatch observes the process-wide PrinterState, not the fixture's.
        get_printer_state().init_subjects(false);
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);

        bool saved = false;
        std::string error;
        helix::ui::SaveConfigWatch save_watch;
        helix::zoffset::apply_and_save(
            &f.api, save_watch, helix::ZOffsetCalibrationStrategy::PROBE_CALIBRATE,
            [&] { saved = true; }, [&](const std::string& m) { error = m; });
        f.settle();

        CHECK(f.client.gcode_script_history() ==
              std::vector<std::string>{"Z_OFFSET_APPLY_PROBE", "SAVE_CONFIG"});
        CHECK(f.no_failure_reported());
        CHECK(error.empty());
        CHECK_FALSE(saved);
        if (kalico) {
            CHECK(save_watch.restarts_klipper());
        }
        CHECK(EmergencyStopOverlay::instance().is_recovery_suppressed());
        CHECK(f.api.suppress_disconnect_modal_calls() == 1);

        get_printer_state().set_klippy_state_sync(helix::KlippyState::STARTUP);
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        f.settle();
        CHECK(error.empty());
        CHECK(saved);
    }
}

TEST_CASE_METHOD(ExpectedRestartFixture, "Kalico: a rejected no-restart save is a failure",
                 "[expectedrestart][save_config_policy]") {
    // Nothing pending, so the save goes out with RESTART=0. The mock answers
    // as mainline (no HELIX_MOCK_KALICO) and fails the rpc. With no restart
    // coming, that error is the save's real outcome and must not be waited out.
    helix::writable_hardware(api).apply_printer_info(
        json{{"app", "Kalico"}, {"software_version", "v2025.1"}});
    get_printer_state().init_subjects(false);
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);

    bool saved = false;
    std::string error;
    helix::ui::SaveConfigWatch save_watch;
    save_watch.begin(
        &api, "unused", [&] { saved = true; }, [&](const std::string& m) { error = m; });
    settle();

    REQUIRE(client.gcode_script_history().size() == 1);
    CHECK(client.gcode_script_history()[0] == "SAVE_CONFIG RESTART=0");
    CHECK_FALSE(saved);
    CHECK_FALSE(error.empty());
    CHECK_FALSE(save_watch.in_flight());
    CHECK(api.suppress_disconnect_modal_calls() == 0);
}
