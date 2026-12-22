// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Snapmaker U1 channel_state classifier and the op-outcome resolver. Pure:
// no backend, no LVGL.

#include "snapmaker_channel_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::snapmaker;

TEST_CASE("channel state: the table and its prefix and suffix fallback",
          "[snapmaker][channel_state]") {
    enum class Latch { Keep, Sets, Clears };
    struct Row {
        const char* state;
        AmsAction action;
        int phase;
        bool terminal;
        bool fail;
        Latch latch = Latch::Keep;
    };
    // Literal expectations: load/manual/preload phases are Home 0, Select 1,
    // Feed 2, Heat 3, Extrude 4, Purge 5; unload is Home 0, Select 1, Heat 2,
    // Retract 3.
    const Row rows[] = {
        // Table states.
        {"load_finish", AmsAction::IDLE, -1, true, false, Latch::Sets},
        {"unload_finish", AmsAction::IDLE, -1, true, false, Latch::Clears},
        // Rests the channel and clears the latch but ends no op.
        {"preload_finish", AmsAction::IDLE, -1, false, false, Latch::Clears},
        // A finished manual extrude is not a load.
        {"manual_sta_finish", AmsAction::IDLE, -1, true, false},
        {"preload_fail", AmsAction::ERROR, -1, false, true},
        {"load_fail", AmsAction::ERROR, -1, false, true},
        {"unload_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_prepare_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_extrude_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_flush_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_fail", AmsAction::ERROR, -1, false, true},
        // Fallback by prefix and suffix.
        {"load_future_homing", AmsAction::LOADING, 0, false, false},
        {"load_future_prepare", AmsAction::LOADING, 0, false, false},
        {"load_future_picking", AmsAction::LOADING, 1, false, false},
        {"load_future_feeding", AmsAction::LOADING, 2, false, false},
        {"load_future_heating", AmsAction::LOADING, 3, false, false},
        {"load_future_extruding", AmsAction::LOADING, 4, false, false},
        {"load_future_flushing", AmsAction::LOADING, 5, false, false},
        {"load_future_spinning", AmsAction::LOADING, -1, false, false},
        {"preload_future_feeding", AmsAction::LOADING, 2, false, false},
        {"manual_sta_future_heating", AmsAction::LOADING, 3, false, false},
        {"unload_future_homing", AmsAction::UNLOADING, 0, false, false},
        {"unload_future_picking", AmsAction::UNLOADING, 1, false, false},
        {"unload_future_heating", AmsAction::UNLOADING, 2, false, false},
        {"unload_future_pulling", AmsAction::UNLOADING, 3, false, false},
        {"load_future_fail", AmsAction::ERROR, -1, false, true},
        {"unload_future_fail", AmsAction::ERROR, -1, false, true},
        {"load_future_finish", AmsAction::IDLE, -1, true, false},
        {"unload_future_finish", AmsAction::IDLE, -1, true, false},
        {"something_else", AmsAction::IDLE, -1, false, false},
        // A bare suffix names no op.
        {"_fail", AmsAction::IDLE, -1, false, false},
        {"_finish", AmsAction::IDLE, -1, false, false},
        {"", AmsAction::IDLE, -1, false, false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.state);
        const auto info = classify_channel_state(r.state);
        CHECK(info.action == r.action);
        CHECK(info.phase == r.phase);
        CHECK(info.is_terminal == r.terminal);
        CHECK(info.is_fail == r.fail);
        CHECK(info.sets_loaded == (r.latch == Latch::Sets));
        CHECK(info.clears_loaded == (r.latch == Latch::Clears));
        CHECK_FALSE(info.ignore);
    }

    // The factory self-test is ignored.
    CHECK(classify_channel_state("test").ignore);
    CHECK(classify_channel_state("test").action == AmsAction::IDLE);
}

TEST_CASE("channel_state_in_progress: only load and unload steps count",
          "[snapmaker][channel_state]") {
    CHECK(channel_state_in_progress("load_heating"));
    CHECK(channel_state_in_progress("unload_doing"));
    CHECK(channel_state_in_progress("preload_feeding"));
    CHECK(channel_state_in_progress("manual_sta_flushing"));
    CHECK(channel_state_in_progress("unload_novel_retracting"));
    for (const char* s : {"", "none", "inited", "wait_insert", "load_finish", "load_fail",
                          "preload_finish", "test"}) {
        CAPTURE(s);
        CHECK_FALSE(channel_state_in_progress(s));
    }
}

TEST_CASE("observed_change: first values and repeats are not events",
          "[snapmaker][channel_state]") {
    CHECK_FALSE(observed_change("", "load_finish"));
    CHECK_FALSE(observed_change("load_finish", ""));
    CHECK_FALSE(observed_change("", ""));
    CHECK_FALSE(observed_change("load_finish", "load_finish"));
    CHECK(observed_change("load_feeding", "load_finish"));
}

TEST_CASE("resolve_op_outcome: an op's end is reported once, when the channel rests",
          "[snapmaker][channel_state]") {
    struct Row {
        const char* state;
        const char* last_action;
        const char* action;
        const char* held_in;
        const char* outcome; // "": none
        const char* held;
    };
    const Row rows[] = {
        // channel_state kept the resting state while the action moved to the op's end.
        {"wait_insert", "load_extruding", "load_finish", "", "load_finish", ""},
        {"preload_finish", "load_feeding", "load_fail", "", "load_fail", ""},
        // Still stepping: held until the channel settles, with no further action change.
        {"load_flushing", "load_extruding", "load_finish", "", "", "load_finish"},
        {"wait_insert", "load_finish", "load_finish", "load_finish", "load_finish", ""},
        // A new step drops a held outcome.
        {"unload_heating", "load_finish", "unload_prepare", "load_finish", "", ""},
        // First value, or unchanged: an op that ended before anyone watched.
        {"wait_insert", "", "load_finish", "", "", ""},
        {"wait_insert", "load_finish", "load_finish", "", "", ""},
        // The channel reports the end itself.
        {"load_finish", "load_flushing", "load_finish", "", "", ""},
        {"load_fail", "load_feeding", "load_fail", "", "", ""},
        // The factory test state and a blank channel hold it.
        {"test", "load_extruding", "load_finish", "", "", "load_finish"},
        {"", "load_extruding", "load_finish", "", "", "load_finish"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.state, r.last_action, r.action, r.held_in);
        const auto result = resolve_op_outcome(r.state, r.last_action, r.action, r.held_in);
        CHECK(result.outcome.value_or("") == r.outcome);
        CHECK(result.held == r.held);
    }
}
