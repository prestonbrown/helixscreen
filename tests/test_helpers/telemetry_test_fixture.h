// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "config.h"
#include "core/update_queue.h"
#include "json_fwd.h"
#include "memory_monitor.h"
#include "screensaver_usage.h"
#include "system/alert_outcomes.h"
#include "system/telemetry_manager.h"
#include "system/usage_actions.h"
#include "telemetry_manager_test_access.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

/**
 * @brief Test fixture for TelemetryManager testing
 *
 * Provides a unique temporary directory for each test and initializes
 * TelemetryManager with that directory as the config root. Cleans up
 * after each test to ensure isolation.
 */
class TelemetryTestFixture {
  public:
    /// The UTC day every test starts on: 2026-12-08.
    static constexpr int64_t kFixtureDay = 20795;

    TelemetryTestFixture() {
        // Create unique temp directory per test run
        temp_dir_ = std::filesystem::temp_directory_path() /
                    ("helix_telemetry_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(temp_dir_);

        auto& tm = TelemetryManager::instance();
        tm.shutdown();

        // Drain any deferred UI callbacks queued by prior tests. Some of those
        // callbacks (settings observers, panel-change notifiers) can route into
        // TelemetryManager::record_* and end up enqueuing a phantom event in
        // the next test. Drain happens BEFORE init so callbacks see the
        // !initialized_ guard and bail out before touching the queue.
        helix::ui::UpdateQueue::instance().drain();

        // init() reloads /telemetry_enabled from the process-wide Config, so it
        // is set false first: a value another test persisted would otherwise
        // let an error or setting change between init() and set_enabled(false)
        // below enqueue an event.
        //
        // The Config path is cleared as well. A test that pointed Config at a
        // temp directory and deleted it leaves a path save() cannot open, and
        // that failure records a "file_io" telemetry error into the queue. With
        // an empty path save() does nothing.
        auto* cfg = helix::Config::get_instance();
        cfg->clear_path();
        cfg->set<bool>("/telemetry_enabled", false);

        // Frozen before init() so every window starts on the manual clock and
        // holds only the time a test steps, however slowly the test runs.
        TelemetryManagerTestAccess::freeze_clock(tm);
        TelemetryManagerTestAccess::set_today(tm, kFixtureDay);
        tm.init(temp_dir_.string());
        // No test reaches the real server: every POST fails unless a case answers it.
        TelemetryManagerTestAccess::set_transport(tm,
                                                  [](const std::string&, const std::string&, int) {
                                                      return std::pair<int, std::string>{0, ""};
                                                  });
        tm.set_enabled(false);
        tm.clear_queue();
    }

    ~TelemetryTestFixture() {
        // Drain BEFORE shutdown(), while the subject these callbacks write is
        // still alive. set_enabled() defers its subject write, so every
        // set_enabled() this test made is still queued here, and leaving them
        // would run them inside whichever test drains next (#1166).
        helix::ui::UpdateQueue::instance().drain();

        TelemetryManager::instance().shutdown();
        TelemetryManagerTestAccess::unfreeze_clock(TelemetryManager::instance());
        TelemetryManagerTestAccess::set_today(TelemetryManager::instance(), std::nullopt);
        TelemetryManagerTestAccess::set_wall_time(TelemetryManager::instance(), std::nullopt);

        // Clean up temp directory - best effort
        std::error_code ec;
        std::filesystem::remove_all(temp_dir_, ec);
    }

    [[nodiscard]] std::filesystem::path temp_dir() const {
        return temp_dir_;
    }

    /**
     * @brief Write arbitrary content to a file in the temp directory
     */
    void write_file(const std::string& filename, const std::string& content) {
        std::ofstream ofs(temp_dir_ / filename);
        ofs << content;
        ofs.close();
    }

    /**
     * @brief Read content from a file in the temp directory
     */
    [[nodiscard]] std::string read_file(const std::string& filename) const {
        std::ifstream ifs(temp_dir_ / filename);
        return {std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>()};
    }

  protected:
    std::filesystem::path temp_dir_;
};

/// Drive every record_* path that appends to the queue and return the events,
/// keyed by event name. Each event is built from fixed inputs: the per-panel,
/// overlay, widget and connection maps are non-empty, the tracker clock is
/// stepped by whole seconds so their durations are exact, and the crash file
/// carries every field the crash event forwards.
inline std::map<std::string, nlohmann::json> record_one_of_every_event(TelemetryManager& tm,
                                                                       TelemetryTestFixture& fx) {
    using namespace std::chrono_literals;
    std::map<std::string, nlohmann::json> by_name;
    auto collect = [&]() {
        for (const auto& e : tm.get_queue_snapshot()) {
            by_name[e.value("event", "")] = e;
        }
        tm.clear_queue();
    };

    // The renderer and the top overlay are process-wide; set here so the session
    // and hang events show every field they can carry, and forgotten at the end.
    // The session event is sent before a first 3D preview, so it carries the identity
    // the previous run stored; the hang and performance events carry this run's.
    helix::telemetry_context::GlRenderer prior;
    prior.name = "llvmpipe";
    prior.software = true;
    prior.driver = "LLVM 15.0.6";
    prior.version = "OpenGL ES 3.2 Mesa 22.3.6";
    helix::telemetry_context::seed_persisted_gl_renderer(prior);
    helix::telemetry_context::set_top_overlay("print_file_detail");

    tm.record_session();
    collect();
    helix::telemetry_context::set_gl_renderer("llvmpipe (LLVM 15.0.6, 128 bits)",
                                              "OpenGL ES 3.2 Mesa 22.3.6");
    helix::PrintOutcomeDetail outcome_detail;
    outcome_detail.progress_pct = 42;
    outcome_detail.cancel_origin = "in_app";
    outcome_detail.failure_class = "none";
    outcome_detail.cancelled_first_layer = 1;
    tm.record_print_outcome("cancelled", 600, 5, 300.0f, "PLA", 200, 60, outcome_detail);
    collect();
    TelemetryManager::UpdateFailureDetail update_detail;
    update_detail.transfer_error = "http";
    update_detail.transfer_code = 0;
    update_detail.host = "releases.helixscreen.org";
    update_detail.install_detail = "[ERROR] Cannot write <path>";
    tm.record_update_failure("download_failed", "0.14.0", "pi", 404, 52428800, 2, update_detail);
    collect();
    fx.write_file("update_success.json",
                  R"({"version":"0.14.0","from_version":"0.13.4","platform":"pi",)"
                  R"("timestamp":"2026-02-26T12:00:00Z"})");
    tm.check_previous_update();
    collect();
    tm.record_memory_snapshot("hourly");
    collect();
    helix::MemoryWarningEvent warning;
    warning.level = helix::MemoryPressureLevel::warning;
    warning.reason = "rss_growth";
    warning.reason_code = "growth";
    tm.record_memory_warning(warning);
    collect();
    tm.record_hardware_profile();
    collect();
    tm.record_settings_snapshot();
    collect();

    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 90s);
    tm.notify_panel_changed("controls");
    tm.notify_overlay_opened("fan_control_overlay");
    tm.notify_top_overlay_changed("fan_control_overlay");
    tm.notify_widget_interaction("temperature");
    tm.notify_modal_opened("job_queue_modal");
    tm.notify_modal_closed("job_queue_modal", true);
    tm.notify_tap();
    tm.notify_disabled_tap("back_button");
    tm.notify_touch_miss("medium:auto:8-24");
    helix::camera_telemetry::Summary camera;
    camera.fps_bucket = 2;
    tm.notify_camera_session("ustreamer", camera);
    helix::alerts::record(helix::alerts::Alert::UpdateAvailable, helix::alerts::Outcome::Shown);
    helix::alerts::record(helix::alerts::Alert::UpdateAvailable, helix::alerts::Outcome::Acted);
    tm.notify_overlay_closed("fan_control_overlay", true);
    helix::usage::count(helix::usage::Action::CoachRunStarted);
    TelemetryManagerTestAccess::advance_clock(tm, 10s);
    tm.notify_screen_idle(true);
    TelemetryManagerTestAccess::advance_clock(tm, 5s);
    tm.notify_screen_idle(false);
    tm.record_panel_usage();
    collect();

    tm.notify_connection_state_changed(2);
    TelemetryManagerTestAccess::advance_clock(tm, 30s);
    tm.notify_connection_state_changed(0);
    TelemetryManagerTestAccess::advance_clock(tm, 5s);
    tm.notify_connection_state_changed(2);
    tm.notify_klippy_state_changed(3);
    tm.record_connection_stability();
    collect();

    {
        helix::SaverUsage usage;
        tm.set_screensaver_usage(&usage);
        const auto start = TelemetryManagerTestAccess::now(tm);
        usage.begin("maze", start);
        usage.end(helix::SaverRunEnd::TOO_HEAVY, 3, start + 40s);
        usage.begin("pipes", start + 40s);
        usage.end(helix::SaverRunEnd::TOUCH, 0, start + 100s);
        usage.begin("pipes", start + 120s);
        usage.end(helix::SaverRunEnd::OTHER, 1, start + 150s);
        tm.record_screensaver_usage();
        tm.set_screensaver_usage(nullptr);
        collect();
    }

    tm.record_frame_time(8000); // a snapshot is only built once a frame was sampled
    tm.record_performance_snapshot();
    collect();
    tm.notify_setting_changed("theme", "dark", "light");
    tm.flush_settings_changes();
    collect();
    // The skip counters are process-wide; draining them first leaves this
    // window holding only the skip noted here.
    (void)helix::async_lifetime::take_snapshot();
    helix::async_lifetime::note_skipped("Envelope::cb");
    tm.record_async_lifetime_snapshot();
    collect();
    tm.record_print_start_context("local", true, 5000000, 3600, "PrusaSlicer", 1, false);
    collect();
    tm.record_filament_op("afc", helix::telemetry::FilamentOp::ToolChange,
                          helix::telemetry::FilamentOpOutcome::Failed,
                          helix::telemetry::FilamentOpError::Hub, 45, true);
    collect();
    tm.record_calibration_outcome("input_shaper", helix::telemetry::CalibrationOutcome::Failed,
                                  helix::telemetry::FailureClass::Accelerometer, 400);
    collect();
    TelemetryManagerTestAccess::set_wall_time(tm, 1000);
    tm.notify_wizard_step("wifi", 4);
    TelemetryManagerTestAccess::set_wall_time(tm, 1240);
    TelemetryManagerTestAccess::advance_clock(tm, 240s);
    tm.notify_wizard_finished();
    TelemetryManagerTestAccess::set_wall_time(tm, std::nullopt);
    collect();
    // error_encountered's richest shape: a hang adds the screen, the renderer
    // and what its main thread was waiting on.
    helix::HangMemoryContext hang_memory;
    hang_memory.mem_available_mb = 19;
    hang_memory.pressure = helix::MemoryPressureLevel::critical;
    hang_memory.major_faults = 81234;
    tm.record_main_loop_hang(92000, hang_memory, {"S", "futex_do_wait"});
    collect();
    fx.write_file(
        "crash.txt",
        "signal:11\n"
        "name:SIGSEGV\n"
        "version:0.14.0\n"
        "timestamp:1767225600\n"
        "uptime:3600\n"
        "fault_addr:0x0\n"
        "fault_code:1\n"
        "fault_code_name:SEGV_MAPERR\n"
        "reg_pc:0x401000\n"
        "reg_sp:0x7ffc0000\n"
        "reg_lr:0x401200\n"
        "reg_bp:0x7ffc0040\n"
        "reg_x19:0x7ffc0100\n"
        "load_base:0x400000\n"
        "bt:0x401000\n"
        "bt:0x401200\n"
        "map:00400000-00500000 r-xp 00000000 00:00 0 /opt/helixscreen/bin/helix-screen\n");
    tm.check_previous_crash();
    collect();

    helix::telemetry_context::set_gl_renderer(nullptr);
    helix::telemetry_context::seed_persisted_gl_renderer({});
    helix::telemetry_context::set_top_overlay("");
    return by_name;
}
