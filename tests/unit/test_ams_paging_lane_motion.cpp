// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The overview's unit view streams a lane the unit moves on its own (SlotInfo::motion).

#include "../test_helpers/ams_paging_fixture.h"
#include "ams_state.h"
#include "ams_types.h"
#include "src/ui/filament/ui_filament_path_internal.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::test::paging;

TEST_CASE_METHOD(PagingFixture, "Unit view: the path streams a lane the unit moves on its own",
                 "[ams][pages][panel][overview][ace_motion]") {
    PagedFleet* fleet = install([](PagedFleet& f) { f.loaded_slot = -1; });
    open_at(0);
    const auto* d = helix::ui::fpath::get_data(named("detail_path_canvas"));
    REQUIRE(d);
    REQUIRE(d->anim.lane_motion_slot == -1);

    // Only the motion changes: no slot, version or action subject moves with it.
    fleet->moving_slot = 1;
    lv_subject_set_int(AmsState::instance().get_path_lane_motion_subject(),
                       1 * 3 + static_cast<int>(LaneMotion::TowardHub));
    settle();
    CHECK(d->anim.lane_motion_slot == 1);
}
