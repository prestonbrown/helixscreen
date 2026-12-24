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

  private:
    bool prev_sleep_while_printing_ = true;
    int prev_dim_sec_ = 0;
    int prev_sleep_sec_ = 0;
};

} // namespace

// A job the screen can no longer see stops holding it awake (#2215)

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
#endif
