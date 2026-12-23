// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_emergency_stop.h"
#include "ui_toast_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "app_motion_activity.h"
#include "boot_connect_handoff.h"
#include "boot_crash_guard.h"
#include "config.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "klipper_config_editor.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::system;

// A Klipper restart the app itself sends must read as a restart, never as a
// fault: no "Printer Firmware Disconnected" recovery dialog, no disconnect
// modal. KlipperConfigEditor's safe edits (every Save to Config that writes a
// section and restarts) are the shared path, so the editor arms that window.

TEST_CASE_METHOD(LVGLTestFixture, "a config editor's restarts are announced as expected",
                 "[pa_tuner][expected_restart][pa_mutation]") {
    auto& estop = EmergencyStopOverlay::instance();
    ToastManager::instance().init();
    std::vector<std::string> toasts;
    helix::ui::set_test_toast_hook([&toasts](ToastSeverity, const std::string& message, uint32_t) {
        toasts.push_back(message);
    });
    // The hook captures a local: clear it on every exit, a failed REQUIRE included.
    struct HookReset {
        ~HookReset() {
            helix::ui::set_test_toast_hook(nullptr);
        }
    } hook_reset;

    // Klippy refusing the edited config makes the editor restore the backup and restart again.
    for (bool refused : {false, true}) {
        CAPTURE(refused);
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
        REQUIRE_FALSE(estop.is_expected_restart());

        helix::PrinterState state;
        MoonrakerClientMock client;
        MoonrakerAPIMock api(client, state);
        api.set_config_files({
            {"printer.cfg", "[printer]\nkinematics: corexy\n[extruder]\npressure_advance: 0.04\n"},
        });
        helix::MoonrakerClientTestAccess::force_connection_state(client,
                                                                 helix::ConnectionState::CONNECTED);
        client.set_simulation_speedup(1000.0);
        if (refused)
            client.set_restart_outcome(MoonrakerClientMock::KlippyState::ERROR);

        KlipperConfigEditor editor;
        editor.set_restart_poll_interval(std::chrono::milliseconds(1));
        // The caller's own words announce the restart, not a generic line.
        if (!refused)
            editor.set_restart_announcement("Saving the extruder section... Klipper will restart.");
        bool succeeded = false;
        std::string error;
        editor.safe_multi_edit(
            api, "extruder", {{ConfigEdit::Type::ADD_KEY, "pressure_advance_model", "tanh"}},
            [&]() { succeeded = true; }, [&](const std::string& err) { error = err; },
            /*restart_timeout_ms=*/300);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        // The monitor holds `api` and `editor` by reference: join it before return.
        REQUIRE(
            wait_until([]() { return helix::http::HttpExecutor::fast().inflight() == 0; }, 15000));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(succeeded != refused);
        CHECK(error.empty() != refused);

        if (refused) {
            // One announcement per restart: the edit's and the revert's.
            CHECK(api.suppress_disconnect_modal_calls() == 2);
        } else {
            // Neither the recovery dialog nor the disconnect modal reads it as a fault.
            CHECK(estop.is_recovery_suppressed());
            CHECK(api.suppress_disconnect_modal_calls() >= 1);
            process_lvgl(50);
            helix::ui::UpdateQueue::instance().drain();
            CHECK(std::find(toasts.begin(), toasts.end(),
                            "Saving the extruder section... Klipper will restart.") !=
                  toasts.end());
        }
        process_lvgl(1200);
        helix::ui::UpdateQueue::instance().drain();
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
    }
}

// app_restart_strategy_for_env(). Under a supervisor a re-exec leaves two instances
// running: the supervisor starts a fresh one while the old process restarts itself.

TEST_CASE("restart strategy: a supervisor gets a plain quit, else re-exec in place",
          "[app_globals][restart]") {
    struct Row {
        const char* invocation_id; // systemd
        const char* supervised;    // the watchdog
        AppRestartStrategy strategy;
    };
    const Row rows[] = {
        {"f00dcafe", nullptr, AppRestartStrategy::Systemd},
        {nullptr, "1", AppRestartStrategy::Watchdog},
        // `FOO=` exports an empty value, which still counts as set.
        {"", nullptr, AppRestartStrategy::Systemd},
        {nullptr, "", AppRestartStrategy::Watchdog},
        // HELIX_SUPERVISED can be inherited from an outer wrapper; the unit file wins.
        {"f00dcafe", "1", AppRestartStrategy::Systemd},
        {nullptr, nullptr, AppRestartStrategy::ReExecInPlace},
    };
    for (const Row& r : rows) {
        CAPTURE(r.invocation_id != nullptr, r.supervised != nullptr);
        CHECK(app_restart_strategy_for_env(r.invocation_id, r.supervised) == r.strategy);
    }
}

// The boot's first Moonraker connect waits for WiFi AND for the boot thread to
// have exited, plus one poll for its stack to be freed, and starts exactly once.

using helix::BootConnectHandoff;
using Step = BootConnectHandoff::Step;

TEST_CASE("BootConnectHandoff waits for WiFi and the thread's exit, then connects once",
          "[boot_connect_handoff]") {
    const bool wifi_first = GENERATE(true, false);
    CAPTURE(wifi_first);
    BootConnectHandoff h;
    if (wifi_first) {
        h.wifi_up();
    } else {
        h.thread_exited();
    }
    for (int i = 0; i < 5; ++i) {
        REQUIRE(h.poll() == Step::Wait);
    }
    if (wifi_first) {
        h.thread_exited();
    } else {
        h.wifi_up();
    }
    REQUIRE(h.poll() == Step::Wait); // the stack is freed after the thread returns
    REQUIRE(h.poll() == Step::Connect);
    for (int i = 0; i < 5; ++i) {
        REQUIRE(h.poll() == Step::Done);
    }
}

// A run of crash resets stops boot from reconnecting to the printer behind them.

using helix::choose_boot_printer;
using helix::kBootCrashFallbackThreshold;

namespace {
const std::vector<std::string> kPrinters = {"voron", "ender"};
}

TEST_CASE("A run of crashes falls back to the previous printer, or holds the connection",
          "[boot_crash_guard]") {
    constexpr int kAt = kBootCrashFallbackThreshold - 1; // the next crash reaches it
    struct Row {
        const char* name;
        bool crashed;
        int streak;
        bool held;
        const char* previous; // the boot's printer is "ender"
        int streak_out;
        const char* fallback;
        bool auto_connect, tripped;
    };
    const Row row = GENERATE_COPY(
        Row{"restart or power-on", false, kAt, false, "voron", kAt, "", true, false},
        Row{"first crash", true, 0, false, "voron", 1, "", true, false},
        Row{"one below", true, kAt - 1, false, "voron", kAt, "", true, false},
        Row{"threshold", true, kAt, false, "voron", 0, "voron", true, true},
        Row{"past the threshold", true, kAt + 5, false, "voron", 0, "voron", true, true},
        Row{"no previous printer", true, kAt, false, "", 0, "", false, true},
        Row{"previous was removed", true, kAt, false, "prusa", 0, "", false, true},
        Row{"previous is the crasher", true, kAt, false, "ender", 0, "", false, true},
        // The hold is read back from config on the next boot.
        Row{"held, power-cycled", false, 0, true, "", 0, "", false, false},
        Row{"held, crashed below", true, 0, true, "", 1, "", false, false},
        Row{"held, falls back", true, kAt, true, "voron", 0, "voron", true, true});
    INFO(row.name);
    const auto choice =
        choose_boot_printer(row.crashed, row.streak, row.held, "ender", row.previous, kPrinters);
    CHECK(choice.crash_streak == row.streak_out);
    CHECK(choice.fallback_id == row.fallback);
    CHECK(choice.auto_connect == row.auto_connect);
    CHECK(choice.tripped == row.tripped);
}

TEST_CASE("A healthy session ends the crash run and the connection hold", "[boot_crash_guard]") {
    helix::Config* cfg = helix::Config::get_instance();
    const nlohmann::json saved = helix::ConfigTestAccess::data(*cfg);
    helix::ConfigTestAccess::data(*cfg) = nlohmann::json{{"config_version", 3}};

    SECTION("a held connection made outside a pick") {
        cfg->set<bool>(helix::kBootConnectHoldKey, true);
        cfg->set<int>(helix::kBootCrashStreakKey, 2);
        cfg->set<int>(helix::kSwitchRestartStreakKey, 1);

        CHECK(helix::end_boot_crash_run(*cfg));
        CHECK_FALSE(cfg->get<bool>(helix::kBootConnectHoldKey, true));
        CHECK(cfg->get<int>(helix::kBootCrashStreakKey, -1) == 0);
        CHECK(cfg->get<int>(helix::kSwitchRestartStreakKey, -1) == 0);
    }
    SECTION("only the hold is set") {
        cfg->set<bool>(helix::kBootConnectHoldKey, true);
        CHECK(helix::end_boot_crash_run(*cfg));
        CHECK_FALSE(cfg->get<bool>(helix::kBootConnectHoldKey, true));
    }
    SECTION("nothing to clear asks for no save") {
        CHECK_FALSE(helix::end_boot_crash_run(*cfg));
    }

    helix::ConfigTestAccess::data(*cfg) = saved;
}

using helix::AppMotionActivity;
using std::chrono::duration_cast;
using std::chrono::milliseconds;

namespace {
enum class Op { Sent, Done, StillActive, Busy, Owns };
struct MotionStep {
    Op op;
    int at; // ms from the start
    int episode = 0;
    bool expect = false;
};
MotionStep sent(int at) {
    return {Op::Sent, at};
}
MotionStep done(int at) {
    return {Op::Done, at};
}
MotionStep busy(int at, bool expect) {
    return {Op::Busy, at, 0, expect};
}
MotionStep owns(int episode, int at, bool expect) {
    return {Op::Owns, at, episode, expect};
}
constexpr int kLapse =
    static_cast<int>(duration_cast<milliseconds>(AppMotionActivity::kMaxSelfBusy).count());
} // namespace

TEST_CASE("AppMotionActivity: which busy episodes are the app's own",
          "[motion][busy_guard][1108][homing]") {
    struct Row {
        const char* name;
        std::vector<MotionStep> steps;
    };
    const Row rows[] = {
        {"idle by default", {busy(0, false)}},
        {"grace after the ack",
         {sent(0), done(0), busy(500, true), busy(1999, true), busy(2001, false)}},
        {"overlapping sends stay active until the last ack",
         {sent(0), sent(0), done(0), busy(3600000, true), done(3600000), busy(7200000, false)}},
        {"an unbalanced ack clamps at zero",
         {done(0), busy(3000, false), sent(0), busy(3600000, true)}},
        {"a long move keeps its episode past the grace",
         {sent(0), done(20), busy(5000, false), owns(30, 5000, true)}},
        {"an episode that began without a send",
         {owns(0, 1000, false), sent(0), done(0), owns(10000, 11000, false)}},
        {"ownership is capped", {sent(0), done(0), owns(0, 29000, true), owns(0, 31000, false)}},
        {"a later send never adopts someone else's episode",
         {sent(0), done(0), owns(10000, 11000, false), sent(12000), done(12000),
          owns(10000, 15000, false)}},
        {"follow-up sends keep an episode the app started",
         {sent(0), done(0), owns(30, 4000, true), sent(4000), done(4000), owns(30, 8000, true)}},
        // #1108: a bed mesh started elsewhere at 0; the jog queues behind it, unacked.
        {"a jog into an external episode before it settles",
         {sent(500), owns(0, 1000, false), owns(0, 3000, false)}},
        {"a jog that stops acking disowns the episode for good",
         {sent(0), done(10), owns(30, 2000, true), sent(2500), owns(30, 3000, true),
          owns(30, 5000, false), done(6000), owns(30, 6100, false)}},
        {"a jog that acked late was behind someone else's command",
         {sent(0), done(3000), owns(100, 3100, false)}},
        {"keeping an episode alive adopts no new one",
         {{Op::StillActive, 0}, owns(500, 1500, false)}},
        {"an owned episode lapses kMaxSelfBusy after the last ack, not the send",
         {sent(0), done(1500), owns(30, 1500 + kLapse - 100, true),
          owns(30, 1500 + kLapse + 100, false)}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AppMotionActivity a;
        const auto t0 = AppMotionActivity::clock::now();
        for (const MotionStep& step : row.steps) {
            CAPTURE(step.at, step.episode);
            const auto at = t0 + milliseconds(step.at);
            switch (step.op) {
            case Op::Sent:
                a.note_sent(at);
                break;
            case Op::Done:
                a.note_done(at);
                break;
            case Op::StillActive:
                a.note_still_active(at);
                break;
            case Op::Busy:
                CHECK(a.recently_active(at) == step.expect);
                break;
            case Op::Owns:
                CHECK(a.owns_busy_episode(t0 + milliseconds(step.episode), at) == step.expect);
                break;
            }
        }
    }
}
