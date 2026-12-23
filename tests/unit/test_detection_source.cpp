// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../test_fixtures.h"
#include "core/update_queue.h"
#include "detection_source.h"
#include "printer_state.h"
#include "u1_stock_detection_source.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::detection::DetectionEvent;
using helix::detection::DetectionKind;
using json = nlohmann::json;

TEST_CASE_METHOD(XMLTestFixture, "U1StockSource reports a dirty bed and explains the pause",
                 "[detection][u1][bed_check]") {
    helix::detection::U1StockSource src(&state());
    src.set_capable(true);
    helix::detection::DetectionEvent got;
    int fired = 0;
    src.set_callback([&](const helix::detection::DetectionEvent& e) {
        got = e;
        ++fired;
    });
    src.start();
    auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    state().update_from_status(
        json{{"print_stats", {{"state", "printing"}, {"exception", json::object()}}}});
    drain();
    CHECK_FALSE(src.explains_current_pause());

    // The U1 bed check's own report: id 532, code 1, then the pause.
    state().update_from_status(json{{"print_stats",
                                     {{"state", "paused"},
                                      {"exception",
                                       {{"id", 532},
                                        {"index", 0},
                                        {"code", 1},
                                        {"message", "detected dirty bed"},
                                        {"level", 2}}}}}});
    drain();
    REQUIRE(fired == 1);
    CHECK(got.kind == DetectionKind::DirtyBed);
    CHECK(got.already_paused);
    CHECK(got.message == "detected dirty bed");
    CHECK(src.explains_current_pause());

    // A source the probe never confirmed explains nothing.
    src.set_capable(false);
    CHECK_FALSE(src.explains_current_pause());
}
