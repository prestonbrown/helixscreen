// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_busy_toast_app_initiated.cpp
 * @brief The "Printer is busy" toast does not fire for an operation HelixScreen started (#1206).
 *
 * UNLOAD_FILAMENT takes Klipper's gcode lock, so a discretionary command behind it sees a
 * busy printer. Only the toast decision consults the app's stamps; the predicates that
 * refuse motion do not (#1108). A leaked stamp would suppress the toast for the session.
 */

#include "../../include/app_macro_activity.h"
#include "../../include/busy_episode_owner.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../busy_guard_fixture.h"
#include "printer_calibration_state.h"

#include <chrono>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A macro/filament op — non-discretionary, so execute_gcode stamps it.
constexpr const char* MACRO = "UNLOAD_FILAMENT";
/// A benign discretionary command: never stamped, and the one that must not
/// trigger a spurious toast.
constexpr const char* kDiscretionary = "M106 S128";
/// A light tap: discretionary, and on its own enough to read idle_timeout
/// "Printing" for most of a second.
constexpr const char* kLight = "SET_PIN PIN=relay_light VALUE=1";

class MacroActivityFixture : public helix::BusyGuardFixture {
  public:
    bool macro_inflight() {
        return helix::activity_inflight(state.app_macro_activity());
    }

    /**
     * True once note_done() has fired at all: note_done() stamps the grace
     * timestamp, and an activity that was never stamped has last_done_ == 0,
     * which never reads active. Only meaningful while inflight is zero.
     */
    bool macro_note_done_fired() {
        return state.app_macro_activity().recently_active();
    }

    /// Destructive — call it last in a test.
    int drain_inflight() {
        return helix::drain_activity_inflight(state.app_macro_activity());
    }
};

} // namespace

TEST_CASE_METHOD(MacroActivityFixture, "execute_gcode leaves the macro counter balanced",
                 "[busy_guard][1206][mock]") {
    enum class Path { NULL_CALLBACKS, SUCCESS, RPC_ERROR, HALTED, DISCRETIONARY };
    struct Row {
        const char* name;
        Path path;
        bool stamped; // note_done() fired, inside the grace window
    };
    // Most macro senders pass no callbacks at all, and a settle wrapper has to go in anyway.
    // A stamp on a refused or discretionary send would suppress the very toast it raises.
    const Row row = GENERATE(
        Row{"both callbacks null", Path::NULL_CALLBACKS, true}, Row{"success", Path::SUCCESS, true},
        Row{"RPC error", Path::RPC_ERROR, true}, Row{"klippy halted", Path::HALTED, false},
        Row{"discretionary", Path::DISCRETIONARY, false});
    INFO(row.name);
    if (row.path == Path::RPC_ERROR) {
        mock_client.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "forced RPC failure",
                                           MACRO);
    } else if (row.path == Path::HALTED) {
        state.set_klippy_state_sync(KlippyState::SHUTDOWN);
    }
    // Two unrelated sends already outstanding: a leaked note_sent reads 3, a double
    // note_done reads 1.
    const int outstanding = GENERATE(0, 2);
    CAPTURE(outstanding);
    for (int i = 0; i < outstanding; ++i) {
        state.app_macro_activity().note_sent();
    }

    bool success = false;
    std::function<void()> on_success;
    std::function<void(const MoonrakerError&)> on_error;
    if (row.path != Path::NULL_CALLBACKS) {
        on_success = [&success]() { success = true; };
        on_error = [this](const MoonrakerError& err) { error_cb(err); };
    }
    api->execute_gcode(row.path == Path::DISCRETIONARY ? kDiscretionary : MACRO, on_success,
                       on_error);

    CHECK(success == (row.path == Path::SUCCESS || row.path == Path::DISCRETIONARY));
    CHECK(error_called == (row.path == Path::RPC_ERROR || row.path == Path::HALTED));
    CHECK(mock_client.gcode_script_history().empty() == (row.path == Path::HALTED));
    if (outstanding == 0) {
        CHECK(macro_note_done_fired() == row.stamped);
    }
    CHECK(drain_inflight() == outstanding);
}

TEST_CASE_METHOD(MacroActivityFixture,
                 "busy toast is suppressed while an app macro runs and just after it settles",
                 "[busy_guard][1206][mock]") {
    // UNLOAD_FILAMENT acks as soon as the script is accepted while idle_timeout.state lags,
    // so the next discretionary command still sees a blocking op.
    const bool settled = GENERATE(false, true);
    CAPTURE(settled);
    if (settled) {
        api->execute_gcode(MACRO, nullptr, nullptr);
        REQUIRE(macro_note_done_fired());
        REQUIRE_FALSE(macro_inflight());
    } else {
        state.app_macro_activity().note_sent();
    }
    begin_blocking_episode();
    // The blocking-op predicates are not narrowed: motion keeps refusing (#1108).
    REQUIRE(state.is_external_blocking_operation_active());
    const size_t sent_before = mock_client.gcode_script_history().size();

    api->execute_gcode(kDiscretionary, nullptr, nullptr);

    // The latch is still claimable, so an external op later in the episode can announce
    // itself; the command went out all the same.
    CHECK(state.calibration_state().claim_busy_queue_toast());
    CHECK(mock_client.gcode_script_history().size() == sent_before + 1);
}

TEST_CASE_METHOD(MacroActivityFixture,
                 "a dropped RPC response stops suppressing the busy toast past the ceiling",
                 "[busy_guard][1206][mock]") {
    // Klipper runs the gcode but neither callback ever fires, as when the client is torn
    // down or the request cancelled.
    mock_client.force_next_gcode_dropped_response(MACRO);
    bool success_called = false;
    api->execute_gcode(
        MACRO, [&success_called]() { success_called = true; },
        [this](const MoonrakerError& err) { error_cb(err); });
    REQUIRE_FALSE(mock_client.gcode_script_history().empty());
    REQUIRE_FALSE(success_called);
    REQUIRE_FALSE(error_called);

    const auto now = AppMacroActivity::clock::now();
    REQUIRE(state.app_macro_activity().recently_active(now));
    CHECK_FALSE(state.app_macro_activity().recently_active(now + AppMacroActivity::kMaxInflightAge +
                                                           std::chrono::minutes(1)));
    CHECK(drain_inflight() == 1);
}

TEST_CASE_METHOD(MacroActivityFixture,
                 "busy toast returns once a wedged stamp ages past the ceiling",
                 "[busy_guard][1206][mock]") {
    // The toast decision reads the clock itself, so plant a stamp already that old.
    state.app_macro_activity().note_sent(AppMacroActivity::clock::now() -
                                         AppMacroActivity::kMaxInflightAge -
                                         std::chrono::minutes(1));
    REQUIRE_FALSE(state.app_macro_activity().recently_active());
    begin_blocking_episode();
    REQUIRE(state.is_external_blocking_operation_active());

    api->execute_gcode(kDiscretionary, nullptr, nullptr);

    // The toast fired and consumed the once-per-episode latch.
    CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());
}

// Busy episodes the user's own discretionary commands began
//
// Each SET_PIN reads idle_timeout "Printing" for ~0.8 s, so light taps 0.2 s
// apart hold one episode up past IdleTimeoutBusy::kSettle on an idle printer.
// The taps then reach the busy branch, and only the toast may treat that
// episode as the user's: the predicates that gate motion stay as they are.

namespace {

/// When the current busy episode began, as the main thread observed it.
BusyEpisodeOwner::clock::time_point episode_start(PrinterState& state) {
    return state.calibration_state().idle_timeout_busy().printing_since();
}

} // namespace

TEST_CASE_METHOD(MacroActivityFixture,
                 "busy toast is suppressed for an episode the user's own light taps began",
                 "[busy_guard][1206][mock]") {
    // The taps' own SET_PINs have held idle_timeout "Printing" past kSettle;
    // the first went out just before the flag was seen going high.
    begin_blocking_episode();
    REQUIRE(state.is_external_blocking_operation_active());
    state.app_command_episode().note_untracked_send(episode_start(state) -
                                                    std::chrono::milliseconds(200));

    const size_t sent_before = mock_client.gcode_script_history().size();
    for (int tap = 0; tap < 10; ++tap) {
        api->execute_gcode(kLight, nullptr, nullptr);
    }

    // Every tap still went out, and none of them toasted: the latch is unclaimed.
    CHECK(mock_client.gcode_script_history().size() == sent_before + 10);
    CHECK(state.calibration_state().claim_busy_queue_toast());
}

TEST_CASE_METHOD(MacroActivityFixture, "an episode the user's light taps began still refuses a jog",
                 "[busy_guard][1206][1108][mock]") {
    begin_blocking_episode();
    state.app_command_episode().note_untracked_send(episode_start(state) -
                                                    std::chrono::milliseconds(200));
    api->execute_gcode(kLight, nullptr, nullptr);
    REQUIRE(state.is_busy_episode_app_initiated());

    // Toast attribution never reaches the predicate motion is gated on.
    CHECK(state.is_external_blocking_operation_active());
    api->execute_gcode("G1 X10 F3000", nullptr,
                       [this](const MoonrakerError& err) { error_cb(err); });
    CHECK(error_called);
}

TEST_CASE_METHOD(MacroActivityFixture,
                 "busy toast fires for an external episode the user's commands did not begin",
                 "[busy_guard][1206][mock]") {
    enum class Earlier { TAP_INTO_EPISODE, TAP_LONG_BEFORE, SILENT_SEND };
    struct Row {
        const char* name;
        Earlier earlier;
    };
    const Row row = GENERATE(
        // Mainsail starts a bed mesh; the user taps the light still inside kSettle.
        Row{"tapped into before it settled", Earlier::TAP_INTO_EPISODE},
        Row{"last command long before", Earlier::TAP_LONG_BEFORE},
        // LedAutoState reacting to a state change is not the user.
        Row{"silent housekeeping send", Earlier::SILENT_SEND});
    INFO(row.name);
    if (row.earlier == Earlier::TAP_LONG_BEFORE) {
        state.app_command_episode().note_untracked_send(
            BusyEpisodeOwner::clock::now() - IdleTimeoutBusy::kSettle -
            BusyEpisodeOwner::kGraceWindow - std::chrono::seconds(1));
    } else if (row.earlier == Earlier::SILENT_SEND) {
        api->execute_gcode(kLight, nullptr, nullptr, /*timeout_ms=*/0, /*silent=*/true);
    }
    begin_blocking_episode();
    if (row.earlier == Earlier::TAP_INTO_EPISODE) {
        state.app_command_episode().note_untracked_send(episode_start(state) +
                                                        std::chrono::milliseconds(500));
    }

    api->execute_gcode(kLight, nullptr, nullptr);

    CHECK_FALSE(state.is_busy_episode_app_initiated());
    CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());
}

TEST_CASE("BusyEpisodeOwner keeps a sustained tap burst the app's own", "[busy_guard][1206]") {
    // Taps every 200 ms for 6 s, the first just before idle_timeout went high.
    // Each is asked about before it is stamped, as execute_gcode does.
    BusyEpisodeOwner owner;
    const auto t0 = BusyEpisodeOwner::clock::now();
    const auto episode = t0 + std::chrono::milliseconds(100);
    owner.note_untracked_send(t0);
    for (int tap = 1; tap <= 30; ++tap) {
        const auto now = t0 + tap * std::chrono::milliseconds(200);
        INFO("tap " << tap);
        CHECK(owner.owns(episode, now));
        owner.note_untracked_send(now);
    }
    // Once the burst stops, the episode stops passing as the app's.
    const auto last = t0 + 30 * std::chrono::milliseconds(200);
    CHECK_FALSE(owner.owns(episode, last + BusyEpisodeOwner::kMaxSelfBusy));
}

TEST_CASE_METHOD(MacroActivityFixture,
                 "a jog that slipped into an external episode before it settled does not unlock "
                 "later jogs",
                 "[busy_guard][1108][mock]") {
    // An external bed mesh observed 3 s ago; one jog went out at +0.5 s while
    // the guard was still settling, and sits queued behind the mesh unacked.
    begin_blocking_episode();
    auto& busy = state.calibration_state().idle_timeout_busy();
    const auto start = IdleTimeoutBusy::clock::now() - std::chrono::seconds(3);
    busy.set_printing(false, start);
    busy.set_printing(true, start);
    state.app_motion_activity().note_sent(start + std::chrono::milliseconds(500));

    REQUIRE(state.is_external_blocking_operation_active());
    api->execute_gcode("G1 X10 F3000", nullptr,
                       [this](const MoonrakerError& err) { error_cb(err); });
    CHECK(error_called);
}

// Nothing acks a toast-path stamp: the queued send is fire-and-forget and a
// normal send's ack is not routed back here. A stamp counted as in flight
// would read stuck after kGraceWindow and disown the user's own episode.
TEST_CASE_METHOD(MacroActivityFixture,
                 "a light tap on an idle printer keeps its episode past the grace window",
                 "[busy_guard][1206][mock]") {
    api->execute_gcode(kLight, nullptr, nullptr);
    const auto sent = BusyEpisodeOwner::clock::now();

    const auto episode = sent + std::chrono::milliseconds(500);
    CHECK(state.app_command_episode().owns(episode, sent + BusyEpisodeOwner::kGraceWindow +
                                                        std::chrono::milliseconds(600)));
}
