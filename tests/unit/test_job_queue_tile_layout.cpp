// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_job_queue_tile_layout.cpp
 * @brief decide_job_queue_tile_layout()'s flags per rung and tile state. Rung choice
 * itself is choose_size_rung's (test_size_rung.cpp).
 *
 * Run with: ./build/bin/helix-tests "[job_queue_tile][layout]"
 */

#include "src/ui/panel_widgets/job_queue_tile_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

RungNeeds synthetic_needs() {
    RungNeeds n;
    n.strip = rung_box(100, 40);
    n.cell = rung_box(100, 100);
    n.wide = rung_box(220, 100);
    n.full = rung_box(220, 220);
    return n;
}

JobQueueTileLayoutInput input_for(int w, int h, JobQueueTileState state, int jobs) {
    JobQueueTileLayoutInput in;
    in.content_w = w;
    in.content_h = h;
    in.state = state;
    in.job_count = jobs;
    in.needs = synthetic_needs();
    in.more_line_h = 20;
    in.list_row_h = 40;
    in.auto_line_h = 30;
    return in;
}

constexpr int kAny = -1; ///< a flag the row says nothing about

struct Row {
    int w, h;
    JobQueueTileState state;
    int jobs;
    int full_h;     ///< height the Full rung needs
    int name_extra; ///< height a Cell name's second line takes
    int icon_only, thumbnail, detail, more, more_count, list_rows, auto_line;
};

} // namespace

TEST_CASE("job queue tile: flags per rung, state and queue length", "[job_queue_tile][layout]") {
    constexpr auto Waiting = JobQueueTileState::WaitingForStart;
    constexpr auto Printing = JobQueueTileState::Printing;
    constexpr auto Starting = JobQueueTileState::Starting;
    constexpr auto AutoNext = JobQueueTileState::AutoNext;
    const int X = kAny;
    const Row rows[] = {
        // One rung each with a waiting job. Full lists the three following jobs, so nothing is
        // left for "+N more".
        {100, 40, Waiting, 4, 220, 0, 1, 0, 0, 0, X, 0, X},
        {100, 120, Waiting, 4, 220, 0, 0, 0, 0, 1, 3, 0, X},
        {220, 100, Waiting, 4, 220, 0, X, 1, 1, 1, 3, 0, X},
        {220, 220, Waiting, 4, 220, 0, X, 1, 1, 0, 0, 3, X},
        // "+N more" counts only the jobs not on the tile; a Cell needs the height for the line.
        {220, 220, Waiting, 9, 220, 0, X, X, X, X, 5, kJobQueueTileListRows, X},
        {220, 220, Waiting, 3, 220, 0, X, X, X, X, 0, 2, X},
        {220, 100, Waiting, 2, 220, 0, X, X, X, X, 1, X, X},
        {220, 100, Waiting, 1, 220, 0, X, X, X, X, 0, X, X},
        {100, 119, Waiting, 4, 220, 0, X, X, X, 0, 0, X, X},
        {220, 100, Printing, 9, 220, 0, X, 0, 1, X, 0, X, 0},
        // The following-jobs list follows the queue and holds only whole rows.
        {220, 220, Waiting, 2, 220, 0, X, X, X, X, X, 1, X},
        {220, 220, Waiting, 1, 220, 0, X, X, X, X, X, 0, X},
        {220, 100, Waiting, 9, 220, 0, X, X, X, X, X, 0, X},
        {220, 220, JobQueueTileState::Empty, 0, 220, 0, X, X, X, X, X, 0, X},
        {220, 220, JobQueueTileState::NotLoaded, 5, 220, 0, X, X, X, X, X, 0, X},
        {220, 220, JobQueueTileState::Unavailable, 5, 220, 0, X, X, X, X, X, 0, X},
        {220, 179, Waiting, 9, 140, 0, X, X, X, X, X, 1, X},
        {220, 180, Waiting, 9, 140, 0, X, X, X, X, 6, 2, X},
        // A thumbnail only from Wide, while a job waits or loads.
        {220, 100, Starting, 4, 220, 0, X, 1, X, X, X, X, X},
        {100, 120, Starting, 4, 220, 0, X, 0, X, X, X, X, X},
        // "Starts automatically" only while the queue advances itself; at Cell it wraps under
        // the hero and needs that height.
        {220, 100, AutoNext, 4, 220, 0, X, 0, X, X, X, X, 1},
        {100, 40, AutoNext, 4, 220, 0, X, X, X, X, X, X, 0},
        {100, 129, AutoNext, 4, 220, 0, X, X, 1, X, X, X, 0},
        {100, 130, AutoNext, 4, 220, 0, X, X, X, X, X, X, 1},
        // A Cell name on two lines takes the room under it.
        {100, 140, Waiting, 4, 220, 0, X, X, X, 1, X, X, X},
        {100, 140, Waiting, 4, 220, 21, X, X, X, 0, X, X, X},
        {100, 140, Waiting, 4, 220, 20, X, X, X, 1, X, X, X},
        {100, 140, AutoNext, 4, 220, 0, X, X, X, X, X, X, 1},
        {100, 140, AutoNext, 4, 220, 11, X, X, X, X, X, X, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.w, row.h, static_cast<int>(row.state), row.jobs, row.name_extra);
        JobQueueTileLayoutInput in = input_for(row.w, row.h, row.state, row.jobs);
        in.needs.full = rung_box(220, row.full_h);
        in.cell_name_extra_h = row.name_extra;
        const JobQueueTileVerdict v = decide_job_queue_tile_layout(in);
        const auto check = [](int expected, int actual) {
            if (expected != kAny)
                CHECK(actual == expected);
        };
        check(row.icon_only, v.button_icon_only);
        check(row.thumbnail, v.show_thumbnail);
        check(row.detail, v.show_detail);
        check(row.more, v.show_more);
        check(row.more_count, v.more_count);
        check(row.list_rows, v.list_rows);
        check(row.auto_line, v.show_auto_line);
    }
}
