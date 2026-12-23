// SPDX-License-Identifier: GPL-3.0-or-later

#include "preprint_checklist.h"

#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using P = PrintStartPhase;

namespace {
int K(P p) {
    return static_cast<int>(p);
}
} // namespace

TEST_CASE("the checklist lists done, current and upcoming steps", "[preprint_checklist]") {
    struct Row {
        const char* name;
        PreprintChecklistInput in;
        const char* rows; ///< "PHASE status seconds; " per row; -1 is unknown
        int step;         ///< the current row's position, 0 with none
        int count;
    };
    auto input = [](std::vector<P> done, P current, std::vector<P> expected = {}) {
        PreprintChecklistInput in;
        in.done_in_order = std::move(done);
        in.current = current;
        in.expected_order = std::move(expected);
        return in;
    };
    auto timed = input({P::HOMING, P::HEATING_BED}, P::QGL);
    timed.actual_seconds = {{K(P::HOMING), 12}, {K(P::HEATING_BED), 95}};
    auto early = input({}, P::QGL);
    early.predicted_seconds = {{K(P::QGL), 60}};
    early.current_elapsed_seconds = 45;
    auto late = early;
    late.current_elapsed_seconds = 90;
    auto unordered = input({P::HOMING}, P::HEATING_BED);
    unordered.predicted_seconds = {{K(P::BED_MESH), 30}};
    auto ahead =
        input({P::HOMING}, P::HEATING_BED, {P::HOMING, P::HEATING_BED, P::QGL, P::BED_MESH});
    ahead.predicted_seconds = {{K(P::QGL), 70}};
    // A G28 on an already homed printer never shows: a step the collector never
    // saw is not claimed as done.
    auto unseen = input({P::HEATING_BED}, P::HEATING_NOZZLE,
                        {P::HOMING, P::HEATING_BED, P::HEATING_NOZZLE, P::PURGING});
    unseen.actual_seconds = {{K(P::HEATING_BED), 23}};
    const Row rows[] = {
        {"done keep order and time", timed, "HOMING done 12; HEATING_BED done 95; QGL now -1; ", 3,
         3},
        {"current counts down", early, "QGL now 15; ", 1, 1},
        {"and stops at zero", late, "QGL now 0; ", 1, 1},
        {"no expected order", unordered, "HOMING done 0; HEATING_BED now -1; ", 2, 2},
        {"upcoming skip done and current", ahead,
         "HOMING done 0; HEATING_BED now -1; QGL next 70; BED_MESH next -1; ", 2, 4},
        {"IDLE, INITIALIZING and COMPLETE never appear",
         input({P::IDLE, P::INITIALIZING, P::HOMING}, P::COMPLETE,
               {P::INITIALIZING, P::COMPLETE, P::IDLE}),
         "HOMING done 0; ", 0, 0},
        {"an expected step passed unseen drops", unseen,
         "HEATING_BED done 23; HEATING_NOZZLE now -1; PURGING next -1; ", 2, 3},
        {"an unseen step after every done one stays",
         input({P::HOMING}, P::HEATING_BED, {P::HOMING, P::HEATING_BED, P::QGL, P::HEATING_NOZZLE}),
         "HOMING done 0; HEATING_BED now -1; QGL next -1; HEATING_NOZZLE next -1; ", 2, 4},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto got = build_preprint_checklist(row.in);
        std::string text;
        for (const auto& r : got) {
            text += std::string(print_start_phase_name(r.phase)) +
                    (r.status == PreprintStepStatus::Done      ? " done "
                     : r.status == PreprintStepStatus::Current ? " now "
                                                               : " next ") +
                    std::to_string(r.seconds) + "; ";
        }
        CHECK(text == row.rows);
        const auto pos = preprint_step_position(got);
        CHECK(pos.index == row.step);
        CHECK(pos.count == row.count);
    }
}

TEST_CASE("over eight rows drops oldest done, never current", "[preprint_checklist]") {
    PreprintChecklistInput in;
    in.done_in_order = {P::HOMING,         P::HEATING_BED, P::SOAKING,
                        P::HEATING_NOZZLE, P::QGL,         P::Z_TILT};
    in.current = P::BED_MESH;
    in.expected_order = {P::CLEANING, P::PURGING};
    // 6 done + current + 2 upcoming = 9 rows
    auto rows = build_preprint_checklist(in);
    REQUIRE(rows.size() == kPreprintChecklistMaxRows);
    CHECK(rows[0].phase == P::HEATING_BED);
    CHECK(preprint_step_position(rows).index == 6);

    PreprintChecklistInput cur_last;
    cur_last.done_in_order = in.done_in_order;
    cur_last.current = P::BED_MESH;
    cur_last.expected_order = {P::CLEANING, P::PURGING};
    cur_last.done_in_order.push_back(P::HOMING); // duplicate ignored
    CHECK(build_preprint_checklist(cur_last).size() == kPreprintChecklistMaxRows);
}
