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

TEST_CASE("U1 codes name a defect under exception 532", "[detection][source][bed_check]") {
    struct Row {
        int exception, code;
        DetectionKind kind;
    };
    const Row rows[] = {
        {532, 1, DetectionKind::DirtyBed}, {532, 2, DetectionKind::Spaghetti},
        {532, 3, DetectionKind::Residue},  {532, 4, DetectionKind::DirtyNozzle},
        {532, 0, DetectionKind::Unknown},  {532, -1, DetectionKind::Unknown},
        {-1, 1, DetectionKind::DirtyBed},  {523, 1, DetectionKind::Unknown},
    };
    for (const Row& row : rows) {
        CAPTURE(row.exception, row.code);
        CHECK(helix::detection::kind_from_u1_exception(row.exception, row.code) == row.kind);
    }
    CHECK(helix::detection::kind_from_u1_code(2) == DetectionKind::Spaghetti);
}

TEST_CASE_METHOD(XMLTestFixture, "U1StockSource emits Spaghetti on paused+code2",
                 "[detection][u1]") {
    helix::detection::U1StockSource src(&state());
    src.set_capable(true);
    helix::detection::DetectionEvent got;
    int fired = 0;
    src.set_callback([&](const helix::detection::DetectionEvent& e) {
        got = e;
        ++fired;
    });
    src.start();

    // The print-state-enum observer is deferred via the UpdateQueue (observe<int>),
    // so drain after each frame to run on_print_state() once the frame is fully parsed.
    auto drain = [] { helix::ui::UpdateQueue::instance().drain_until_empty(); };

    // printing, empty exception -> no event
    state().update_from_status(
        json{{"print_stats", {{"state", "printing"}, {"exception", json::object()}}}});
    drain();
    REQUIRE(fired == 0);

    // noodle latched + paused in one snapshot -> one event
    state().update_from_status(json{{"print_stats",
                                     {{"state", "paused"},
                                      {"exception",
                                       {{"id", 532},
                                        {"index", 0},
                                        {"code", 2},
                                        {"message", "detected noodle"},
                                        {"level", 2}}}}}});
    drain();
    REQUIRE(fired == 1);
    REQUIRE(got.kind == helix::detection::DetectionKind::Spaghetti);
    REQUIRE(got.attributable);
    REQUIRE(got.already_paused);
    REQUIRE(got.source_id == "u1_stock");
    REQUIRE(got.message == "detected noodle");
}

TEST_CASE_METHOD(XMLTestFixture, "U1StockSource fires once per defect pause",
                 "[detection][u1][bed_check]") {
    const char* kPrinting = R"({"state": "printing", "exception": {}})";
    struct Row {
        const char* name;
        std::vector<const char*> frames; // print_stats, after a printing frame
        int events;
    };
    const Row rows[] = {
        {"a manual pause", {R"({"state": "paused", "exception": {}})"}, 0},
        {"a redundant paused frame",
         {R"({"state": "paused", "exception": {"code": 2, "message": "detected noodle"}})",
          R"({"state": "paused"})"},
         1},
        {"the code lands after the pause",
         {R"({"state": "paused"})",
          R"({"exception": {"id": 532, "index": 0, "code": 2, "message": "detected noodle"}})"},
         1},
        // 523 is the feeder's runout, so its code 1 is no dirty bed.
        {"another module's code 1",
         {R"({"state": "paused", "exception": {"id": 523, "index": 0, "code": 1}})"},
         0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto feed = [this](const char* print_stats) {
            state().update_from_status(json{{"print_stats", json::parse(print_stats)}});
            helix::ui::UpdateQueue::instance().drain_until_empty();
        };
        feed(kPrinting);
        helix::detection::U1StockSource src(&state());
        src.set_capable(true);
        int fired = 0;
        src.set_callback([&](const DetectionEvent&) { ++fired; });
        src.start();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        for (const char* frame : row.frames) {
            feed(frame);
        }
        CHECK(fired == row.events);
        CHECK_FALSE((row.events == 0 && src.explains_current_pause()));
    }
}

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
