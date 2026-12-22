// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_display_idle_decision.cpp
 * @brief Truth table for decide_idle(): the dim / saver / sleep / wake tick.
 *
 * Each row is one tick's inputs and the action it must produce. Row labels name
 * the rule the row pins.
 */

#include "../../test_helpers/sample_checks.h"
#include "display_idle_decision.h"

#include <iterator>

#include "../../catch_amalgamated.hpp"

using helix::IdleAction;
using helix::IdleInputs;
using helix::IdleState;

namespace {

// The boolean inputs of one tick.
constexpr unsigned kDim = 1U << 0;     // can_dim
constexpr unsigned kSaver = 1U << 1;   // has_screensaver
constexpr unsigned kRunning = 1U << 2; // saver_running
constexpr unsigned kInhibit = 1U << 3; // inhibit_entry
constexpr unsigned kWakeReq = 1U << 4; // wake_requested
constexpr unsigned kResumed = 1U << 5; // host_resumed
constexpr unsigned kViewer = 1U << 6;  // remote_viewer
constexpr unsigned kArrived = 1U << 7; // remote_viewer_arrived
constexpr unsigned kStarted = 1U << 8; // print_started
constexpr unsigned kForced = 1U << 9;  // saver_forced

IdleInputs make(IdleState st, uint32_t inactive_ms, int dim_s, int sleep_s, unsigned flags = 0,
                int preview_ms = -1) {
    IdleInputs in;
    in.state = st;
    in.inactive_ms = inactive_ms;
    in.dim_timeout_sec = dim_s;
    in.sleep_timeout_sec = sleep_s;
    in.can_dim = (flags & kDim) != 0;
    in.has_screensaver = (flags & kSaver) != 0;
    in.saver_running = (flags & kRunning) != 0;
    in.inhibit_entry = (flags & kInhibit) != 0;
    in.wake_requested = (flags & kWakeReq) != 0;
    in.host_resumed = (flags & kResumed) != 0;
    in.remote_viewer = (flags & kViewer) != 0;
    in.remote_viewer_arrived = (flags & kArrived) != 0;
    in.print_started = (flags & kStarted) != 0;
    in.saver_forced = (flags & kForced) != 0;
    in.is_preview = preview_ms >= 0;
    in.preview_elapsed_ms = preview_ms > 0 ? static_cast<uint32_t>(preview_ms) : 0;
    return in;
}

struct Row {
    const char* label;
    IdleInputs in;
    IdleAction want;
    bool held = false; // sleep_held: only the remote viewer kept it out of sleep
};

} // namespace

TEST_CASE("decide_idle truth table", "[display][idle_decision]") {
    const auto A = IdleState::Awake;
    const auto D = IdleState::Dimmed;
    const auto S = IdleState::Sleeping;
    const auto None = IdleAction::None;
    const auto Dim = IdleAction::Dim;
    const auto Sleep = IdleAction::Sleep;
    const auto Wake = IdleAction::Wake;
    const auto Saver = IdleAction::StartSaver;

    const Row rows[] = {
        // Awake: timeouts
        {"fresh activity", make(A, 0, 60, 120, kDim), None},
        {"below dim", make(A, 59999, 60, 120, kDim), None},
        {"at dim", make(A, 60000, 60, 120, kDim), Dim},
        {"one ms below sleep", make(A, 119999, 60, 120, kDim), Dim},
        {"at sleep", make(A, 120000, 60, 120, kDim), Sleep},
        {"dim 0, sleep 0", make(A, 999999, 0, 0, kDim), None},
        {"dim 0, below sleep", make(A, 50000, 0, 120, kDim), None},
        {"dim 0, at sleep", make(A, 120000, 0, 120, kDim), Sleep},
        {"sleep 0, very late", make(A, 4000000, 60, 0, kDim), Dim},
        {"sleep before dim, at sleep", make(A, 30000, 60, 30, kDim), Sleep},
        {"sleep before dim, below it", make(A, 29999, 60, 30, kDim), None},
        // Awake: what there is to dim with
        {"neither dim nor saver", make(A, 60000, 60, 0), None},
        {"saver only", make(A, 60000, 60, 0, kSaver), Saver},
        {"saver beats backlight", make(A, 60000, 60, 0, kSaver | kDim), Saver},
        {"saver running falls to Dim", make(A, 60000, 60, 0, kSaver | kDim | kRunning), Dim},
        {"saver only, at sleep", make(A, 120000, 60, 120, kSaver), Sleep},
        // Awake: inhibit, and wake flags that mean nothing
        {"inhibited past dim", make(A, 90000, 60, 0, kDim | kInhibit), None},
        {"inhibited past sleep", make(A, 999999, 60, 120, kDim | kInhibit), None},
        {"awake ignores a wake request", make(A, 0, 60, 120, kWakeReq), None},
        {"awake ignores a host resume", make(A, 0, 60, 120, kResumed), None},
        // Dimmed
        {"dimmed at sleep", make(D, 120000, 60, 120), Sleep},
        {"dimmed, sleep 0", make(D, 4000000, 60, 0), None},
        {"dimmed, activity at 499ms", make(D, 499, 60, 120), Wake},
        {"dimmed, 500ms is no activity", make(D, 500, 60, 120), None},
        {"dimmed, wake requested", make(D, 90000, 60, 120, kWakeReq), Wake},
        {"dimmed, inhibited at sleep", make(D, 120000, 60, 120, kInhibit), None},
        {"dimmed, inhibited, activity wakes", make(D, 100, 60, 120, kInhibit), Wake},
        {"dimmed, host resume does not wake", make(D, 90000, 60, 120, kResumed), None},
        {"dimmed, print started", make(D, 90000, 60, 120, kStarted), Wake},
        // Dimmed by a settings preview
        {"preview ignores activity at 749ms", make(D, 100, 60, 120, 0, 749), None},
        {"preview dismisses at 750ms", make(D, 100, 60, 120, 0, 750), Wake},
        {"wake request inside the grace", make(D, 100, 60, 120, kWakeReq, 10), Wake},
        {"print start inside the grace", make(D, 100, 60, 120, kStarted, 0), Wake},
        // Sleeping
        {"sleeping, idle", make(S, 999999, 60, 120), None},
        {"sleeping, activity", make(S, 100, 60, 120), Wake},
        {"sleeping, 500ms is no activity", make(S, 500, 60, 120), None},
        {"sleeping, wake requested", make(S, 999999, 60, 120, kWakeReq), Wake},
        {"sleeping, host resumed", make(S, 999999, 60, 120, kResumed), Wake},
        {"sleeping, print started", make(S, 999999, 60, 120, kStarted), Wake},
        {"sleeping, inhibited, wake requested", make(S, 999999, 60, 120, kInhibit | kWakeReq),
         Wake},
        {"sleeping, inhibited, activity", make(S, 10, 60, 120, kInhibit), Wake},
        {"sleeping, inhibited, idle", make(S, 999999, 60, 120, kInhibit), None},
        {"sleeping ignores the preview grace", make(S, 100, 60, 120, 0, 0), Wake},
        // HELIX_SCREENSAVER_NOW
        {"forced saver waits out startup activity", make(A, 100, 0, 0, kForced), None},
        {"forced saver, no timeouts", make(A, 500, 0, 0, kForced), Saver},
        // The controller restarts the idle clock on every tick that inhibits sleep entry.
        {"forced saver while inhibited", make(A, 0, 60, 120, kForced | kInhibit), None},
        {"forced saver, sleep already due", make(A, 999999, 60, 120, kForced), Saver},
        // A remote viewer caps idle at dim
        {"viewed, before any timeout", make(A, 30000, 60, 120, kViewer | kDim), None},
        {"viewed, dim stage runs", make(A, 60000, 60, 120, kViewer | kDim), Dim},
        {"viewed, saver stage runs", make(A, 60000, 60, 120, kViewer | kSaver), Saver},
        {"viewed, past sleep dims", make(A, 200000, 60, 120, kViewer | kDim), Dim, true},
        {"viewed, past sleep starts the saver", make(A, 200000, 60, 120, kViewer | kSaver), Saver,
         true},
        {"viewed, dim 0 dims at the sleep timeout", make(A, 120000, 0, 120, kViewer | kDim), Dim,
         true},
        {"viewed, dim 0 starts the saver then", make(A, 120000, 0, 120, kViewer | kSaver), Saver,
         true},
        {"viewed, sleep before dim dims", make(A, 60000, 120, 60, kViewer | kDim), Dim, true},
        {"unviewed, the same tick sleeps", make(A, 60000, 120, 60, kDim), Sleep},
        {"viewed, nothing to dim with", make(A, 200000, 60, 120, kViewer), None, true},
        {"viewed, dimmed past sleep", make(D, 200000, 60, 120, kViewer | kDim), None, true},
        {"viewed, dimmed, sleep not due", make(D, 61000, 60, 120, kViewer), None},
        {"viewed, inhibited holds nothing back",
         make(D, 200000, 60, 120, kViewer | kDim | kInhibit), None},
        {"the viewer leaving lets it sleep", make(D, 600000, 60, 120, kDim), Sleep},
        {"viewed, activity wakes", make(D, 10, 60, 120, kViewer), Wake},
        {"viewed, a viewer that stays does not wake", make(S, 999999, 60, 120, kViewer), None},
        {"a viewer arriving wakes", make(S, 999999, 60, 120, kViewer | kArrived), Wake},
        {"arriving wakes while inhibited", make(S, 999999, 60, 120, kViewer | kArrived | kInhibit),
         Wake},
        {"arriving does nothing to a dimmed display",
         make(D, 90000, 60, 120, kViewer | kArrived | kDim), None},
        {"arriving does nothing to an awake display",
         make(A, 1000, 60, 120, kViewer | kArrived | kDim), None},
    };

    for (const auto& r : rows) {
        INFO(r.label);
        const auto decision = helix::decide_idle(r.in);
        CHECK(decision.action == r.want);
        CHECK(decision.sleep_held == r.held);
    }
}

TEST_CASE("decide_idle: a watched screen never sleeps", "[display][idle_decision]") {
    const int timeouts[] = {0, 1, 30, 60, 120, 600};
    const uint32_t inactive[] = {0, 499, 1000, 30000, 60000, 120000, 600000, 3600000};
    int sleep_due_rows = 0;
    helix::test::SampleChecks samples;
    for (IdleState st : {IdleState::Awake, IdleState::Dimmed}) {
        for (int dim_s : timeouts) {
            for (int sleep_s : timeouts) {
                for (uint32_t ms : inactive) {
                    for (unsigned caps = 0; caps < 4; ++caps) {
                        IdleInputs in = make(st, ms, dim_s, sleep_s, caps); // kDim, kSaver
                        in.saver_running = st == IdleState::Dimmed && in.has_screensaver;
                        if (helix::decide_idle(in).action == IdleAction::Sleep) {
                            ++sleep_due_rows;
                        }
                        in.remote_viewer = true;
                        const auto d = helix::decide_idle(in);
                        INFO("state " << static_cast<int>(st) << " dim " << dim_s << " sleep "
                                      << sleep_s << " inactive " << ms << " caps " << caps);
                        SAMPLE_CHECK(samples, d.action != IdleAction::Sleep, caps);
                    }
                }
            }
        }
    }
    samples.done(2 * std::size(timeouts) * std::size(timeouts) * std::size(inactive) * 4);
    // The sweep has to include ticks that sleep unviewed, or it proves nothing.
    REQUIRE(sleep_due_rows > 100);
}

TEST_CASE("wake_should_auto_lock truth table", "[display][idle_decision]") {
    struct LockRow {
        const char* label;
        bool sleeping, dimmed, preview, enabled, pin, want;
    };
    const LockRow rows[] = {
        {"wake from sleep locks", true, false, false, true, true, true},
        {"wake from dim locks", false, true, false, true, true, true},
        {"wake from sleep and dim locks", true, true, false, true, true, true},
        {"a preview dismiss never locks", false, true, true, true, true, false},
        {"a preview flag blocks even from sleep", true, true, true, true, true, false},
        {"auto-lock disabled", true, false, false, false, true, false},
        {"no PIN set", true, false, false, true, false, false},
        {"already awake", false, false, false, true, true, false},
    };
    for (const auto& r : rows) {
        INFO(r.label);
        CHECK(helix::wake_should_auto_lock(r.sleeping, r.dimmed, r.preview, r.enabled, r.pin) ==
              r.want);
    }
}

TEST_CASE("pointer_loss_ends_power_off truth table", "[display][idle_decision][2069]") {
    using helix::SleepMechanism;
    struct LossRow {
        const char* label;
        bool sleeping;
        SleepMechanism mechanism;
        bool want;
    };
    const LossRow rows[] = {
        {"lost while the panel is powered off", true, SleepMechanism::PanelPowerOff, true},
        {"lost under the overlay: the panel stays powered", true, SleepMechanism::SoftwareOverlay,
         false},
        {"lost under a hardware blank", true, SleepMechanism::HardwareBlank, false},
        {"lost under host sleep", true, SleepMechanism::HostSleep, false},
        {"lost while awake after a power-off sleep", false, SleepMechanism::PanelPowerOff, false},
    };
    for (const auto& r : rows) {
        INFO(r.label);
        CHECK(helix::pointer_loss_ends_power_off(r.sleeping, r.mechanism) == r.want);
    }
}

TEST_CASE("DisconnectedHoldLapse: holds lapse after a continuous outage of the lapse time",
          "[display][idle_decision][disconnected-hold-lapse]") {
    using helix::kDisconnectedHoldLapseMs;
    // Start near the top of the 32-bit clock so the outage spans a wrap.
    const uint32_t t0 = UINT32_MAX - 1000U;
    helix::DisconnectedHoldLapse lapse;

    SECTION("connected, the holds apply however long it has been") {
        CHECK(lapse.holds_apply(true, t0));
        CHECK(lapse.holds_apply(true, t0 + 3U * kDisconnectedHoldLapseMs));
    }
    SECTION("9:59 into an outage they apply, at 10:00 they lapse") {
        CHECK(lapse.holds_apply(false, t0));
        CHECK(lapse.holds_apply(false, t0 + kDisconnectedHoldLapseMs - 1000U));
        CHECK_FALSE(lapse.holds_apply(false, t0 + kDisconnectedHoldLapseMs));
        CHECK_FALSE(lapse.holds_apply(false, t0 + 2U * kDisconnectedHoldLapseMs));
    }
    SECTION("an outage longer than the clock's wrap stays lapsed until a reconnect") {
        CHECK(lapse.holds_apply(false, t0));
        CHECK_FALSE(lapse.holds_apply(false, t0 + kDisconnectedHoldLapseMs));
        // 2^32 ms after the outage began the clock reads t0 again.
        CHECK_FALSE(lapse.holds_apply(false, t0));
        CHECK_FALSE(lapse.holds_apply(false, t0 + 1000U));
        CHECK(lapse.holds_apply(true, t0 + 2000U));
    }
    SECTION("a reconnect restores them and a later outage starts its own clock") {
        CHECK(lapse.holds_apply(false, t0));
        CHECK_FALSE(lapse.holds_apply(false, t0 + kDisconnectedHoldLapseMs));
        CHECK(lapse.holds_apply(true, t0 + kDisconnectedHoldLapseMs + 1U));
        const uint32_t t1 = t0 + 2U * kDisconnectedHoldLapseMs;
        CHECK(lapse.holds_apply(false, t1));
        CHECK(lapse.holds_apply(false, t1 + kDisconnectedHoldLapseMs - 1U));
        CHECK_FALSE(lapse.holds_apply(false, t1 + kDisconnectedHoldLapseMs));
    }
}
