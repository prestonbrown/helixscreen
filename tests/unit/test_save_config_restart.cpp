// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// SAVE_CONFIG never acks. Klipper's cmd_SAVE_CONFIG writes printer.cfg and then
// calls request_restart('restart') as its last act, so Moonraker fails the
// pending printer.gcode.script with 503 "Klippy Disconnected" every single time.
// Panels that believed that error reported "Failed to save configuration" on
// every SUCCESSFUL save, on every printer (prestonbrown/helixscreen#1359).
//
// What is pinned here: the latch that tells a restart apart from a hang, and the
// bounded timeout extension built on it.

#include "save_config_restart.h"

#include "../catch_amalgamated.hpp"

using helix::ui::SaveRestartLatch;
using helix::ui::should_extend_save_timeout;

// SAVE_CONFIG restarts Klipper, which is back ~15s later: after the 15s expected-restart
// window has closed, so the 30s guard can only go by what was latched.

TEST_CASE("SaveRestartLatch: a restart seen and finished stays latched",
          "[save_config][save_latch][1359]") {
    SaveRestartLatch latch;
    REQUIRE_FALSE(latch.restart_latched());
    REQUIRE_FALSE(latch.restart_completed());

    latch.on_klippy_ready(false); // the restart begins
    CHECK(latch.restart_latched());
    CHECK_FALSE(latch.restart_completed());

    latch.on_klippy_ready(true); // Klipper is back: the save succeeded
    CHECK(latch.restart_latched());
    CHECK(latch.restart_completed());
}

TEST_CASE("SaveRestartLatch: READY without a restart is not success",
          "[save_config][save_latch][1359]") {
    SaveRestartLatch latch;
    latch.on_klippy_ready(true);
    latch.on_klippy_ready(true);
    latch.note_restart_expected(false);
    CHECK_FALSE(latch.restart_latched());
    CHECK_FALSE(latch.restart_completed());

    // The suppression window latches too, and a later false does not clear it.
    latch.note_restart_expected(true);
    latch.note_restart_expected(false);
    CHECK(latch.restart_latched());
}

TEST_CASE("SaveRestartLatch: a second save does not inherit the first save's latch",
          "[save_config][save_latch][1359]") {
    SaveRestartLatch latch;
    latch.on_klippy_ready(false);
    latch.on_klippy_ready(true);
    REQUIRE(latch.restart_completed());

    latch.reset();
    latch.on_klippy_ready(true); // Klipper never dips: this save hangs
    CHECK_FALSE(latch.restart_completed());
    CHECK_FALSE(latch.restart_latched());
}

TEST_CASE("should_extend_save_timeout: only an expected restart, within its budget",
          "[save_config][save_timeout][1359]") {
    // Creality's CFS chains a second config write and restart ~50s after the first.
    CHECK(should_extend_save_timeout(/*expected_restart=*/true, /*extensions_used=*/0,
                                     /*max_extensions=*/4));
    CHECK(should_extend_save_timeout(true, 3, 4));
    // A hung save is still reported.
    CHECK_FALSE(should_extend_save_timeout(false, 0, 4));
    CHECK_FALSE(should_extend_save_timeout(false, 3, 4));
    // The budget runs out, so the panel cannot spin forever.
    CHECK_FALSE(should_extend_save_timeout(true, 4, 4));
    CHECK_FALSE(should_extend_save_timeout(true, 5, 4));
    CHECK_FALSE(should_extend_save_timeout(true, 0, 0));
}
