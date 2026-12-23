// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_android_host_sleep.cpp
 * @brief Which sleep mechanism Android gets, so the OS can power the panel off (#1245)
 *
 * SDL2 sets FLAG_KEEP_SCREEN_ON, and no backlight or power-off is reachable from an
 * untrusted app, so idle sleep clears the flag and lets Android's timeout run.
 * Display Sleep = "Never" (0) must never clear it. The JNI call cannot run on the
 * host, so the decisions are pure functions. The wiring is in
 * test_display_idle_poweroff.cpp.
 */

#include "display_manager.h"

#include "../../catch_amalgamated.hpp"

using SleepMechanism = helix::SleepMechanism;

TEST_CASE("the sleep mechanism follows the platform, panel control, timeout and kiosk",
          "[application][display][sleep][android][kiosk][1245]") {
    constexpr auto kHost = SleepMechanism::HostSleep;
    constexpr auto kOverlay = SleepMechanism::SoftwareOverlay;
    constexpr auto kBlank = SleepMechanism::HardwareBlank;
    constexpr auto kOff = SleepMechanism::PanelPowerOff;
    struct Row {
        bool android, hardware_blank, power_off;
        int timeout_sec;
        bool kiosk;
        SleepMechanism mechanism;
    };
    const Row rows[] = {
        // android, blank, power-off, timeout, kiosk
        {true, false, false, 1, false, kHost},
        {true, false, false, 3600, false, kHost},
        {true, false, false, 0, false, kOverlay}, // "Never": wall-mounted tablets
        {true, false, false, -1, false, kOverlay},
        // Real panel control beats handing over to a timeout we don't own.
        {true, true, false, 60, false, kBlank},
        {true, false, true, 60, false, kOff},
        // A kiosk keeps Android awake, so host sleep would freeze a lit frame.
        {true, false, false, 60, true, kOverlay},
        {true, false, false, 0, true, kOverlay},
        {true, true, false, 60, true, kBlank},
        {true, false, true, 60, true, kOff},
        // Off Android neither the timeout nor kiosk changes anything.
        {false, false, false, 60, false, kOverlay},
        {false, true, false, 60, false, kBlank},
        {false, false, true, 0, false, kOff},
        {false, true, true, 60, false, kBlank},
        {false, false, false, 3600, true, kOverlay},
        {false, false, true, 60, true, kOff},
    };
    for (const Row& row : rows) {
        CAPTURE(row.android, row.hardware_blank, row.power_off, row.timeout_sec, row.kiosk);
        CHECK(helix::select_sleep_mechanism(row.android, row.hardware_blank, row.power_off,
                                            row.timeout_sec, row.kiosk) == row.mechanism);
    }
}

TEST_CASE("an Android sleep follows Android starting or stopping keeping the panel awake",
          "[application][display][sleep][android][kiosk]") {
    struct Row {
        SleepMechanism asleep_by;
        bool host_never_sleeps;
        SleepMechanism becomes;
    };
    const Row rows[] = {
        // Unplugged under "Stay awake while plugged in": Android can power off now.
        {SleepMechanism::SoftwareOverlay, false, SleepMechanism::HostSleep},
        // Plugged in before that timeout ran: the overlay has to darken it.
        {SleepMechanism::HostSleep, true, SleepMechanism::SoftwareOverlay},
        {SleepMechanism::SoftwareOverlay, true, SleepMechanism::SoftwareOverlay},
        {SleepMechanism::HostSleep, false, SleepMechanism::HostSleep},
        // Real panel control is never moved.
        {SleepMechanism::HardwareBlank, false, SleepMechanism::HardwareBlank},
        {SleepMechanism::PanelPowerOff, true, SleepMechanism::PanelPowerOff},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.asleep_by), row.host_never_sleeps);
        CHECK(helix::android_sleep_after_host_change(row.asleep_by, row.host_never_sleeps) ==
              row.becomes);
    }
}

// Android pauses the app with the panel off and resumes it with the panel on, with no
// touch in between, so a changed resume count is what wakes a host sleep.
TEST_CASE("a suspend/resume cycle while host-sleeping forces a wake",
          "[application][display][sleep][android][1245]") {
    struct Row {
        bool via_host;
        int seq_at_sleep, seq_now;
        bool wake;
    };
    const Row rows[] = {
        {true, 7, 8, true},
        {true, 7, 7, false}, // Android's timeout has not run yet
        {false, 7, 8, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.via_host, row.seq_at_sleep, row.seq_now);
        CHECK(helix::host_sleep_needs_wake(row.via_host, row.seq_at_sleep, row.seq_now) ==
              row.wake);
    }
}
