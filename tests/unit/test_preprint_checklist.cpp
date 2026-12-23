// SPDX-License-Identifier: GPL-3.0-or-later

#include "preprint_checklist.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using P = PrintStartPhase;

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
