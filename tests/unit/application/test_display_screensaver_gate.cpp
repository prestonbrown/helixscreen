// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "core/update_queue.h"
#include "display_manager.h"
#include "lvgl_test_fixture.h"
#include "screensaver.h"
#include "test_helpers/printer_state_test_access.h"
#include "test_helpers/screensaver_manager_test_access.h"

#include "../../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

/// Gives the shared manager a scripted clock for the test and the real one back after it.
struct ScriptedGateClock {
    uint64_t wall_ns = 5000ULL * 1000000000ULL;
    ScreensaverManager& savers = ScreensaverManager::instance();

    ScriptedGateClock() {
        savers.stop();
        helix::ScreensaverManagerTestAccess::set_cpu_clock(
            savers, [this] { return helix::ui::CpuSample{0, wall_ns}; });
        helix::ScreensaverManagerTestAccess::reset_baseline(savers);
    }
    ~ScriptedGateClock() {
        helix::ScreensaverManagerTestAccess::set_cpu_clock(savers,
                                                           helix::ui::read_process_cpu_clock);
        helix::ScreensaverManagerTestAccess::reset_baseline(savers);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "the display manager's idle-check tick samples the screensaver gate",
                 "[application][display][screensaver_gate]") {
    ScriptedGateClock clock;
    DisplayManager mgr;

    for (int i = 0; i < 4; i++) {
        lv_display_trigger_activity(nullptr);
        mgr.check_display_sleep();
        clock.wall_ns += 300000000ULL;
    }

    CHECK(helix::ScreensaverManagerTestAccess::baseline_samples(clock.savers) == 4);
}

#endif // HELIX_ENABLE_SCREENSAVER
