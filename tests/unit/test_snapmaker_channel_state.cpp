// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The Snapmaker U1 channel_state classifier and the op-outcome resolver. Pure:
// no backend, no LVGL.

#include "../test_helpers/sample_checks.h"
#include "snapmaker_channel_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::snapmaker;

TEST_CASE("channel state: table rows set the latch flags the backend reads",
          "[snapmaker][channel_state]") {
    const auto load_done = classify_channel_state("load_finish");
    CHECK(load_done.action == AmsAction::IDLE);
    CHECK(load_done.is_terminal);
    CHECK(load_done.sets_loaded);
    CHECK_FALSE(load_done.clears_loaded);

    const auto unload_done = classify_channel_state("unload_finish");
    CHECK(unload_done.is_terminal);
    CHECK(unload_done.clears_loaded);
    CHECK_FALSE(unload_done.sets_loaded);

    // preload_finish rests the channel and clears the latch but ends no op.
    const auto preload_done = classify_channel_state("preload_finish");
    CHECK_FALSE(preload_done.is_terminal);
    CHECK(preload_done.clears_loaded);

    // A finished manual extrude is not a load: it must not set the latch.
    const auto manual_done = classify_channel_state("manual_sta_finish");
    CHECK(manual_done.is_terminal);
    CHECK_FALSE(manual_done.sets_loaded);

    const auto factory = classify_channel_state("test");
    CHECK(factory.ignore);
    CHECK(factory.action == AmsAction::IDLE);
}

TEST_CASE("channel state: every table *_fail state reads as an error",
          "[snapmaker][channel_state]") {
    for (const char* s : {"preload_fail", "load_fail", "unload_fail", "manual_sta_prepare_fail",
                          "manual_sta_extrude_fail", "manual_sta_flush_fail", "manual_sta_fail"}) {
        CAPTURE(s);
        const auto info = classify_channel_state(s);
        REQUIRE(info.action == AmsAction::ERROR);
        CHECK(info.is_fail);
        CHECK(info.phase == -1);
    }
}

TEST_CASE("channel state: a state the table lacks falls back by prefix and suffix",
          "[snapmaker][channel_state]") {
    struct Row {
        const char* state;
        AmsAction action;
        int phase;
        bool terminal;
        bool fail;
    };
    // Literal expectations: load/manual/preload phases are Home 0, Select 1,
    // Feed 2, Heat 3, Extrude 4, Purge 5; unload is Home 0, Select 1, Heat 2,
    // Retract 3.
    const Row rows[] = {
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
        {"", AmsAction::IDLE, -1, false, false},
    };
    helix::test::SampleChecks samples;
    for (const auto& r : rows) {
        const auto info = classify_channel_state(r.state);
        const bool as_expected = (info.action == r.action) && (info.phase == r.phase) &&
                                 (info.is_terminal == r.terminal) && (info.is_fail == r.fail);
        SAMPLE_CHECK(samples, as_expected, r.state);
        // The fallback never claims to set or clear the loaded latch.
        const bool touches_latch = info.sets_loaded || info.clears_loaded || info.ignore;
        SAMPLE_CHECK_FALSE(samples, touches_latch, r.state);
    }
    samples.done(std::size(rows) * 2);
}

TEST_CASE("channel state: a bare suffix is not a family member", "[snapmaker][channel_state]") {
    // "_fail" alone has nothing before the suffix, so it names no failed op.
    CHECK(classify_channel_state("_fail").action == AmsAction::IDLE);
    CHECK_FALSE(classify_channel_state("_fail").is_fail);
    CHECK_FALSE(classify_channel_state("_finish").is_terminal);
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

TEST_CASE("resolve_op_outcome: a terminal step reported while the channel rests is the outcome",
          "[snapmaker][channel_state]") {
    // channel_state kept the resting state; channel_action_state moved to the op's end.
    const auto r = resolve_op_outcome("wait_insert", "load_extruding", "load_finish", "");
    REQUIRE(r.outcome.has_value());
    CHECK(*r.outcome == "load_finish");
    CHECK(r.held.empty());

    const auto fail = resolve_op_outcome("preload_finish", "load_feeding", "load_fail", "");
    REQUIRE(fail.outcome.has_value());
    CHECK(*fail.outcome == "load_fail");
}

TEST_CASE("resolve_op_outcome: an outcome waits for a channel still stepping",
          "[snapmaker][channel_state]") {
    const auto held = resolve_op_outcome("load_flushing", "load_extruding", "load_finish", "");
    CHECK_FALSE(held.outcome.has_value());
    CHECK(held.held == "load_finish");

    // The channel settles on a later frame with no further action change.
    const auto settled = resolve_op_outcome("wait_insert", "load_finish", "load_finish", held.held);
    REQUIRE(settled.outcome.has_value());
    CHECK(*settled.outcome == "load_finish");
    CHECK(settled.held.empty());
}

TEST_CASE("resolve_op_outcome: a new step drops a held outcome", "[snapmaker][channel_state]") {
    const auto r =
        resolve_op_outcome("unload_heating", "load_finish", "unload_prepare", "load_finish");
    CHECK_FALSE(r.outcome.has_value());
    CHECK(r.held.empty());
}

TEST_CASE("resolve_op_outcome: the first or an unchanged action state says nothing",
          "[snapmaker][channel_state]") {
    // First value a channel reports: an op that ended before anyone watched.
    const auto first = resolve_op_outcome("wait_insert", "", "load_finish", "");
    CHECK_FALSE(first.outcome.has_value());
    CHECK(first.held.empty());

    // Unchanged: the previous op's outcome, not this one's.
    const auto repeat = resolve_op_outcome("wait_insert", "load_finish", "load_finish", "");
    CHECK_FALSE(repeat.outcome.has_value());
    CHECK(repeat.held.empty());
}

TEST_CASE("resolve_op_outcome: when the channel reports the end itself the held outcome is dropped",
          "[snapmaker][channel_state]") {
    const auto done = resolve_op_outcome("load_finish", "load_flushing", "load_finish", "");
    CHECK_FALSE(done.outcome.has_value());
    CHECK(done.held.empty());

    const auto failed = resolve_op_outcome("load_fail", "load_feeding", "load_fail", "");
    CHECK_FALSE(failed.outcome.has_value());
    CHECK(failed.held.empty());
}

TEST_CASE("resolve_op_outcome: the factory test state and a blank channel hold the outcome",
          "[snapmaker][channel_state]") {
    const auto test_state = resolve_op_outcome("test", "load_extruding", "load_finish", "");
    CHECK_FALSE(test_state.outcome.has_value());
    CHECK(test_state.held == "load_finish");

    const auto blank = resolve_op_outcome("", "load_extruding", "load_finish", "");
    CHECK_FALSE(blank.outcome.has_value());
    CHECK(blank.held == "load_finish");
}
