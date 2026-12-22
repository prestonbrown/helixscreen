// SPDX-License-Identifier: GPL-3.0-or-later

/// The queue tile's state is one pure function of its inputs. Each row would match only its own
/// state if the rule above it were removed.

#include "../lvgl_ui_test_fixture.h"
#include "job_queue_state.h"
#include "job_queue_tile_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

using QRS = QueueRunState;
using S = JobQueueTileState;

} // namespace

TEST_CASE("tile state: each rule over the ones below it", "[job_queue_tile]") {
    struct Row {
        const char* name;
        bool available, loaded;
        int jobs;
        QRS queue;
        bool busy, auto_transition, start_in_flight;
        S state;
    };
    const Row rows[] = {
        {"Unavailable wins", false, true, 3, QRS::Loading, true, true, false, S::Unavailable},
        {"before the first response", true, false, 3, QRS::Ready, false, false, false,
         S::NotLoaded},
        {"Empty beats Starting", true, true, 0, QRS::Loading, false, false, false, S::Empty},
        {"loading while busy", true, true, 2, QRS::Loading, true, false, false, S::Starting},
        {"starting while busy", true, true, 2, QRS::Starting, true, false, false, S::Starting},
        {"starting while idle", true, true, 2, QRS::Starting, false, false, false, S::Starting},
        {"loading while idle", true, true, 2, QRS::Loading, false, true, false, S::Starting},
        {"the tile's own start", true, true, 2, QRS::Paused, false, false, true, S::Starting},
        {"own start, queue emptied", true, true, 0, QRS::Paused, false, false, true, S::Empty},
        {"auto transition while printing", true, true, 2, QRS::Ready, true, true, false,
         S::AutoNext},
        {"printing, no auto transition", true, true, 1, QRS::Ready, true, false, false,
         S::Printing},
        {"printing, queue paused", true, true, 3, QRS::Paused, true, true, false, S::Printing},
        {"printing, queue empty", true, true, 0, QRS::Ready, true, false, false, S::Empty},
        {"idle, paused", true, true, 1, QRS::Paused, false, false, false, S::WaitingForStart},
        {"idle, ready", true, true, 1, QRS::Ready, false, false, false, S::WaitingForStart},
        {"idle, paused, auto", true, true, 2, QRS::Paused, false, true, false, S::WaitingForStart},
        {"idle, ready, auto", true, true, 2, QRS::Ready, false, true, false, S::WaitingForStart},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        JobQueueTileInputs in{row.available, row.loaded, row.jobs,
                              row.queue,     row.busy,   row.auto_transition};
        in.start_in_flight = row.start_in_flight;
        CHECK(job_queue_tile_state(in) == row.state);
    }
    for (int i = 0; i <= static_cast<int>(S::Starting); ++i) {
        const auto s = static_cast<S>(i);
        CAPTURE(i);
        CHECK(job_queue_tile_action(s) ==
              (s == S::WaitingForStart ? JobQueueTileAction::StartNext : JobQueueTileAction::None));
    }
}

TEST_CASE("parse_queue_run_state maps Moonraker's strings", "[job_queue_tile]") {
    CHECK(parse_queue_run_state("ready") == QRS::Ready);
    CHECK(parse_queue_run_state("loading") == QRS::Loading);
    CHECK(parse_queue_run_state("starting") == QRS::Starting);
    CHECK(parse_queue_run_state("paused") == QRS::Paused);
    CHECK(parse_queue_run_state("") == QRS::Paused);
    CHECK(parse_queue_run_state("bogus") == QRS::Paused);
}

TEST_CASE_METHOD(LVGLTestFixture, "tile text: one row per state", "[job_queue_tile]") {
    struct Row {
        S state;
        const char* name;
        int jobs, seconds, unseen;
        const char* hero;
        const char* count; ///< nullptr: not shown by this state
        const char* detail;
        const char* more;
        const char* action;
        const char* action_short;
    };
    const Row rows[] = {
        {S::Unavailable, "Benchy", 3, 4500, 2, "Job queue not enabled in Moonraker", nullptr, "",
         "", "", ""},
        {S::NotLoaded, "Benchy", 3, 4500, 2, "", nullptr, "", "", "", ""},
        {S::Empty, "", 0, 0, 0, "Queue empty", nullptr, "", nullptr, "", nullptr},
        {S::WaitingForStart, "Benchy", 3, 4500, 2, "Benchy", "3", "1h 15m", "+2 more",
         "Bed clear · Start next", "Start next"},
        {S::WaitingForStart, "Benchy", 3, 4500, 0, "Benchy", "3", "1h 15m", "",
         "Bed clear · Start next", "Start next"},
        {S::WaitingForStart, "Benchy", 6, 4500, 3, "Benchy", "6", "1h 15m", "+3 more",
         "Bed clear · Start next", "Start next"},
        {S::WaitingForStart, "Benchy", 3, 0, 2, "Benchy", "3", "", "+2 more",
         "Bed clear · Start next", "Start next"},
        {S::AutoNext, "Benchy", 3, 4500, 2, "3 queued", "3", "Next: Benchy", "", "", nullptr},
        {S::Printing, "Benchy", 3, 4500, 2, "3 queued", nullptr, "Next: Benchy", nullptr, "",
         nullptr},
        {S::Starting, "Benchy", 3, 4500, 2, "Starting Benchy…", nullptr, "", nullptr, "", nullptr},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.state), row.jobs, row.seconds, row.unseen);
        const auto text =
            compose_job_queue_tile_text(row.state, row.name, row.jobs, row.seconds, row.unseen);
        const auto check = [](const char* expected, const std::string& actual) {
            if (expected)
                CHECK(actual == expected);
        };
        check(row.hero, text.hero);
        check(row.count, text.count);
        check(row.detail, text.detail);
        check(row.more, text.more);
        check(row.action, text.action);
        check(row.action_short, text.action_short);
    }
}
