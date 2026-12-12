// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_sleep_while_printing.cpp
 * @brief sleep_while_printing=false must inhibit sleep entry for the WHOLE job.
 *
 * Run with: ./build/bin/helix-tests "[sleep-while-printing]"
 *
 * DisplayManager::check_display_sleep() asks job_holds_machine() on the
 * published print_lifecycle rather than comparing print_stats.state. The
 * difference is the pre-print block: a user who turned sleep-while-printing off
 * wants the screen up through homing, heating and meshing — which is exactly
 * when they are standing over the printer watching — and print_stats still
 * reads "standby" for all of it, so no comparison against the raw job state can
 * see it.
 *
 * The lifecycle is driven through PrinterState's real publish path
 * (update_from_status / set_print_start_state); writing print_state_enum
 * directly leaves print_lifecycle stale and every assertion here would pass for
 * the wrong reason.
 */

#include "app_globals.h"
#include "connection_state.h"
#include "core/update_queue.h"
#include "display_awake_hold.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "klippy_state.h"
#include "lvgl_test_fixture.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"
#include "test_helpers/display_manager_test_access.h"
#include "test_helpers/printer_state_test_access.h"

#include "../../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::DisplaySettingsManager;
using json = nlohmann::json;

namespace {

/// A one-second sleep timeout, no dim stage, and sleep-while-printing turned
/// off — the reporter's configuration reduced to the smallest thing that can
/// reach the inhibit branch. Previous settings are restored on teardown because
/// DisplaySettingsManager is a process singleton.
class SleepWhilePrintingFixture : public LVGLTestFixture {
  public:
    helix::PrinterState& printer_state = get_printer_state();

    SleepWhilePrintingFixture() {
        helix::PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);

        auto& ds = DisplaySettingsManager::instance();
        prev_sleep_while_printing_ = ds.get_sleep_while_printing();
        prev_dim_sec_ = ds.get_display_dim_sec();
        prev_sleep_sec_ = ds.get_display_sleep_sec();

        // Dim first: the Sleep>=Dim coupling clamps a sleep shorter than dim on
        // devices that dim or run a screensaver, and equal values never clamp.
        ds.set_display_dim_sec(1);
        ds.set_display_sleep_sec(1);
        ds.set_sleep_while_printing(false);
    }

    ~SleepWhilePrintingFixture() override {
        auto& ds = DisplaySettingsManager::instance();
        ds.set_display_dim_sec(prev_dim_sec_);
        ds.set_display_sleep_sec(prev_sleep_sec_);
        ds.set_sleep_while_printing(prev_sleep_while_printing_);
        helix::ui::UpdateQueue::instance().drain();
        helix::PrinterStateTestAccess::reset(printer_state);
        printer_state.init_subjects(false);
    }

    /// Drive the published print_lifecycle subject the way production does.
    /// A live pre-print phase with print_stats still at "standby" is the
    /// host-side pre-start block; it derives to Preparing.
    void drive_lifecycle(const char* wire_state,
                         helix::PrintStartPhase phase = helix::PrintStartPhase::IDLE) {
        printer_state.update_from_status(json{{"print_stats", {{"state", wire_state}}}});
        printer_state.print_state().set_print_start_state(phase, "", 0);
        // set_print_start_state defers; its callback is what publishes.
        process_lvgl(10);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    PrintState lifecycle() const {
        return printer_state.print_state().get_print_lifecycle();
    }

    /// Park a fresh manager past the sleep timeout with the dim stage disabled,
    /// so the only branch left in check_display_sleep() is sleep entry.
    void idle_past_sleep_timeout(DisplayManager& mgr) {
        mgr.set_dim_timeout(0);
        lv_display_trigger_activity(nullptr);
        process_lvgl(1500);
        REQUIRE(lv_display_get_inactive_time(nullptr) >= 1000);
        REQUIRE_FALSE(mgr.is_display_sleeping());
    }

  private:
    bool prev_sleep_while_printing_ = true;
    int prev_dim_sec_ = 0;
    int prev_sleep_sec_ = 0;
};

} // namespace

TEST_CASE_METHOD(SleepWhilePrintingFixture, "sleep is inhibited during the pre-print block",
                 "[application][display][sleep][sleep-while-printing][job-holds-machine]") {
    drive_lifecycle("standby", helix::PrintStartPhase::HOMING);
    REQUIRE(lifecycle() == PrintState::Preparing);

    DisplayManager mgr;
    idle_past_sleep_timeout(mgr);

    mgr.check_display_sleep();

    // Reverting the guard to `job_state == PRINTING || job_state == PAUSED`
    // fails both of these: print_stats reads "standby" for the whole host-side
    // pre-start block, so the old comparison sees an idle printer and the
    // screen goes dark on top of the user watching it home.
    CHECK_FALSE(mgr.is_display_sleeping());
    // The inhibit also resets LVGL's idle clock, so sleep does not fire the
    // instant the print ends.
    CHECK(lv_display_get_inactive_time(nullptr) < 500);
}

TEST_CASE_METHOD(SleepWhilePrintingFixture, "sleep is inhibited while paused",
                 "[application][display][sleep][sleep-while-printing][job-holds-machine]") {
    drive_lifecycle("paused");
    REQUIRE(lifecycle() == PrintState::Paused);

    DisplayManager mgr;
    idle_past_sleep_timeout(mgr);

    mgr.check_display_sleep();
    CHECK_FALSE(mgr.is_display_sleeping());
}

TEST_CASE_METHOD(SleepWhilePrintingFixture, "an idle printer still sleeps on timeout",
                 "[application][display][sleep][sleep-while-printing][job-holds-machine]") {
    // Negative control. Without it, a check_display_sleep() that never sleeps
    // for any reason would satisfy the two tests above.
    drive_lifecycle("standby");
    REQUIRE(lifecycle() == PrintState::Idle);

    DisplayManager mgr;
    idle_past_sleep_timeout(mgr);

    mgr.check_display_sleep();
    CHECK(mgr.is_display_sleeping());

    // Drop the software sleep overlay. It is parented to lv_layer_top(), which
    // outlives the manager — and ~DisplayManager() short-circuits because this
    // instance was never init()'d, so nothing else removes it.
    DisplayManagerTestAccess::restore_display_output(mgr);
}

TEST_CASE_METHOD(SleepWhilePrintingFixture,
                 "sleep_while_printing=true lets an active print sleep normally",
                 "[application][display][sleep][sleep-while-printing][job-holds-machine]") {
    // The setting is what gates the whole branch; job_holds_machine() must not
    // start inhibiting sleep for users who never asked for it.
    DisplaySettingsManager::instance().set_sleep_while_printing(true);

    drive_lifecycle("printing");
    REQUIRE(lifecycle() == PrintState::Printing);

    DisplayManager mgr;
    // The first tick learns of the job, which counts as a start.
    mgr.check_display_sleep();
    idle_past_sleep_timeout(mgr);

    mgr.check_display_sleep();
    CHECK(mgr.is_display_sleeping());

    DisplayManagerTestAccess::restore_display_output(mgr);
}

TEST_CASE_METHOD(SleepWhilePrintingFixture, "a display awake hold keeps an idle printer awake",
                 "[application][display][sleep][display-awake-hold]") {
    // Sleep-while-printing allows sleep and nothing is printing, so the hold
    // is the only thing that can keep the screen up.
    DisplaySettingsManager::instance().set_sleep_while_printing(true);
    drive_lifecycle("standby");
    REQUIRE(lifecycle() == PrintState::Idle);

    DisplayManager mgr;
    {
        helix::DisplayAwakeToken token;
        token.acquire();
        idle_past_sleep_timeout(mgr);
        mgr.check_display_sleep();
        CHECK_FALSE(mgr.is_display_sleeping());
        CHECK(lv_display_get_inactive_time(nullptr) < 500);
    }
    REQUIRE_FALSE(helix::display_awake_hold().is_held());

    idle_past_sleep_timeout(mgr);
    mgr.check_display_sleep();
    CHECK(mgr.is_display_sleeping());
    DisplayManagerTestAccess::restore_display_output(mgr);
}

// ============================================================================
// A print starting wakes the display
// ============================================================================

namespace {

/// Idles @p mgr into sleep (no dim stage) or into the screensaver (no sleep stage).
void go_idle(SleepWhilePrintingFixture& f, DisplayManager& mgr, bool saver) {
    DisplaySettingsManager::instance().set_display_sleep_sec(saver ? 0 : 1);
    mgr.set_dim_timeout(saver ? 1 : 0);
    lv_display_trigger_activity(nullptr);
    f.process_lvgl(1500);
    mgr.check_display_sleep();
}

bool is_idle(const DisplayManager& mgr) {
    return mgr.is_display_sleeping() || mgr.is_display_dimmed();
}

struct StartRow {
    const char* label;
    bool saver;
    bool sleep_while_printing;
    const char* wire_state;
    helix::PrintStartPhase phase;
};

} // namespace

// A backlight-only dim needs an injected backlight; decide_idle's truth table covers it.
TEST_CASE_METHOD(SleepWhilePrintingFixture, "a print starting wakes an idle display once",
                 "[application][display][sleep][print-start-wake]") {
    using helix::PrintStartPhase;
    const StartRow row = GENERATE(values<StartRow>({
        {"asleep, printing, setting on", false, true, "printing", PrintStartPhase::IDLE},
        {"asleep, printing, setting off", false, false, "printing", PrintStartPhase::IDLE},
        {"asleep, pre-print block, setting on", false, true, "standby", PrintStartPhase::HOMING},
        {"screensaver, printing, setting on", true, true, "printing", PrintStartPhase::IDLE},
        {"screensaver, printing, setting off", true, false, "printing", PrintStartPhase::IDLE},
    }));
    INFO(row.label);
    DisplaySettingsManager::instance().set_sleep_while_printing(row.sleep_while_printing);
    drive_lifecycle("standby");
    DisplayManager mgr;
    go_idle(*this, mgr, row.saver);
    REQUIRE(is_idle(mgr));

    drive_lifecycle(row.wire_state, row.phase);
    REQUIRE(job_holds_machine(lifecycle()));
    mgr.check_display_sleep();
    CHECK_FALSE(is_idle(mgr));
    CHECK(lv_display_get_inactive_time(nullptr) < 500);

    // Afterwards the usual rules apply: the setting on lets the print idle the screen again,
    // off holds it up. A later frame of the same print does not wake it a second time.
    go_idle(*this, mgr, row.saver);
    CHECK(is_idle(mgr) == row.sleep_while_printing);
    printer_state.update_from_status(
        json{{"print_stats", {{"state", row.wire_state}, {"print_duration", 42.0}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    mgr.check_display_sleep();
    CHECK(is_idle(mgr) == row.sleep_while_printing);

    mgr.wake_display();
}

TEST_CASE_METHOD(
    SleepWhilePrintingFixture,
    "a display awake hold taken behind the screensaver or sleep brings the screen back",
    "[application][display][sleep][display-awake-hold][pa_tuner]") {
    // A tuner's tower ends behind the screensaver and its judge screen opens,
    // waiting on the user: the hold it takes then must uncover the screen, not
    // only keep an awake one up.
    const bool saver = GENERATE(false, true);
    CAPTURE(saver);
    DisplaySettingsManager::instance().set_sleep_while_printing(true);
    drive_lifecycle("standby");
    DisplayManager mgr;
    go_idle(*this, mgr, saver);
    REQUIRE(is_idle(mgr));

    {
        helix::DisplayAwakeToken token;
        token.acquire();
        mgr.check_display_sleep();
        CHECK_FALSE(is_idle(mgr));

        // Held, the screen stays up however long nobody touches it.
        go_idle(*this, mgr, saver);
        CHECK_FALSE(is_idle(mgr));
    }

    go_idle(*this, mgr, saver);
    CHECK(is_idle(mgr));
    mgr.wake_display();
}

TEST_CASE_METHOD(SleepWhilePrintingFixture,
                 "a print the screen already knew of does not wake it again",
                 "[application][display][sleep][print-start-wake]") {
    // Pause and resume, or a dropped connection re-sending the same job.
    const bool reconnect = GENERATE(false, true);
    CAPTURE(reconnect);
    DisplaySettingsManager::instance().set_sleep_while_printing(true);
    drive_lifecycle("printing");
    DisplayManager mgr;
    mgr.check_display_sleep();
    go_idle(*this, mgr, false);
    REQUIRE(mgr.is_display_sleeping());

    if (reconnect) {
        printer_state.set_printer_connection_state(
            static_cast<int>(helix::ConnectionState::RECONNECTING), "");
        helix::ui::UpdateQueue::instance().drain_until_empty();
        mgr.check_display_sleep();
        printer_state.set_printer_connection_state(
            static_cast<int>(helix::ConnectionState::CONNECTED), "");
    } else {
        drive_lifecycle("paused");
        mgr.check_display_sleep();
    }
    drive_lifecycle("printing");
    mgr.check_display_sleep();
    CHECK(mgr.is_display_sleeping());

    mgr.wake_display();
}

TEST_CASE("DisplayAwakeToken holds at most once and releases what it took",
          "[application][display][display-awake-hold]") {
    REQUIRE_FALSE(helix::display_awake_hold().is_held());
    helix::DisplayAwakeToken a;
    helix::DisplayAwakeToken b;
    a.acquire();
    a.acquire();
    b.acquire();
    a.reset();
    // b's acquire still stands after a's double acquire is undone once.
    CHECK(helix::display_awake_hold().is_held());
    b.reset();
    CHECK_FALSE(helix::display_awake_hold().is_held());
    // A reset with nothing held must not release someone else's hold.
    b.acquire();
    a.reset();
    CHECK(helix::display_awake_hold().is_held());
    b.reset();
    // The raw hold ignores a release with nothing acquired.
    helix::display_awake_hold().release();
    a.acquire();
    CHECK(helix::display_awake_hold().is_held());
    a.reset();
    CHECK_FALSE(helix::display_awake_hold().is_held());
}

// ============================================================================
// A job the screen can no longer see stops holding it awake (#2215)
// ============================================================================

TEST_CASE_METHOD(
    SleepWhilePrintingFixture,
    "an awake hold lapses after a 10 minute outage and returns when the job is visible",
    "[application][display][sleep][disconnected-hold-lapse]") {
    // Either hold: a print with sleep-while-printing off, or a view's awake hold.
    const bool awake_hold = GENERATE(false, true);
    // Either outage: the websocket drops, or Moonraker stays up with Klipper in error.
    const bool klippy_error = GENERATE(false, true);
    CAPTURE(awake_hold, klippy_error);
    helix::DisplayAwakeToken token;
    if (awake_hold) {
        DisplaySettingsManager::instance().set_sleep_while_printing(true);
        drive_lifecycle("standby");
        token.acquire();
    } else {
        drive_lifecycle("printing");
    }
    auto set_connection = [&](helix::ConnectionState state) {
        printer_state.set_printer_connection_state(static_cast<int>(state), "");
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    auto job_visible = [&] {
        set_connection(helix::ConnectionState::CONNECTED);
        printer_state.set_klippy_state_sync(helix::KlippyState::READY);
    };
    auto outage = [&] {
        if (klippy_error) {
            printer_state.set_klippy_state_sync(helix::KlippyState::ERROR);
        } else {
            set_connection(helix::ConnectionState::RECONNECTING);
        }
    };
    job_visible();

    DisplayManager mgr;
    mgr.set_dim_timeout(0);
    mgr.check_display_sleep();

    // Visible, the hold keeps the screen up past the lapse time.
    lv_tick_inc(helix::kDisconnectedHoldLapseMs + 5000);
    mgr.check_display_sleep();
    REQUIRE_FALSE(mgr.is_display_sleeping());

    outage();
    mgr.check_display_sleep(); // the outage clock starts here

    lv_tick_inc(helix::kDisconnectedHoldLapseMs - 1000);
    mgr.check_display_sleep();
    CHECK_FALSE(mgr.is_display_sleeping());
    CHECK(lv_display_get_inactive_time(nullptr) < 500);

    // 10:00: the hold lapses and the one-second sleep timer, running since the last held
    // tick, puts the screen to sleep.
    lv_tick_inc(1000);
    mgr.check_display_sleep();
    CHECK(mgr.is_display_sleeping());
    // The memory snapshot reads what the tick saw.
    namespace tc = helix::telemetry_context;
    CHECK(tc::awake_holds_lapsed.load());
    CHECK(tc::awake_hold_held.load() == awake_hold);
    CHECK(tc::job_holding_machine.load() == !awake_hold);

    // Visible again with the job or view still holding: the screen wakes and stays up.
    job_visible();
    mgr.check_display_sleep();
    CHECK_FALSE(mgr.is_display_sleeping());
    CHECK_FALSE(tc::awake_holds_lapsed.load());
    lv_tick_inc(5000);
    mgr.check_display_sleep();
    CHECK_FALSE(mgr.is_display_sleeping());

    token.reset();
    mgr.wake_display();
}

#if HELIX_ENABLE_SCREENSAVER
TEST_CASE_METHOD(SleepWhilePrintingFixture, "the idle tick reports a running screensaver",
                 "[application][display][sleep][2215]") {
    namespace tc = helix::telemetry_context;
    DisplaySettingsManager::instance().set_sleep_while_printing(true);
    drive_lifecycle("standby");
    DisplayManager mgr;
    mgr.check_display_sleep();
    CHECK_FALSE(tc::screensaver_active.load());

    go_idle(*this, mgr, /*saver=*/true);
    REQUIRE(mgr.is_display_dimmed());
    CHECK(tc::screensaver_active.load());

    mgr.wake_display();
    mgr.check_display_sleep();
    CHECK_FALSE(tc::screensaver_active.load());
}
#endif
