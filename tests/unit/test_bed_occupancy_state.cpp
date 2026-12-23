// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/bed_occupancy_state_test_access.h"
#include "bed_occupancy.h"
#include "bed_occupancy_state.h"
#include "connection_state.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "print_history_manager.h"
#include "printer_excluded_objects_state.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::BedJobSummary;
using helix::BedOccupancyInput;
using namespace helix;

namespace {

class BedOccupancyStateFixture : public LVGLTestFixture {
  public:
    BedOccupancyStateFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24, 1000.0) {
        printer_state_.init_subjects(false);
        client_.connect("ws://mock/websocket", []() {}, []() {});
        api_ = std::make_unique<MoonrakerAPI>(client_, printer_state_);
        history_ = std::make_unique<PrintHistoryManager>(api_.get(), &client_);
    }

    ~BedOccupancyStateFixture() override {
        state_.reset();
        history_.reset();
        api_.reset();
        client_.disconnect();
        ui::UpdateQueue::instance().drain();
    }

    /// A state over the fixture's history, with the socket up so it loads history itself.
    void make_state() {
        state_ = std::make_unique<BedOccupancyState>(printer_state_, history_.get());
        state_->init_subjects();
        lv_subject_set_int(printer_state_.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(ConnectionState::CONNECTED));
        REQUIRE(wait_until([&] { return !history_->get_jobs().empty(); }));
        ui::UpdateQueue::instance().drain();
    }

    /// A fresh history manager and state, connected, whose first RECENT load either stays
    /// unanswered (@p fail false) or fails (@p fail true).
    void restart_with_unloaded_history(bool fail) {
        state_.reset();
        history_ = std::make_unique<PrintHistoryManager>(api_.get(), &client_);
        if (fail) {
            client_.fail_next("server.history.list");
        } else {
            client_.defer_next("server.history.list");
        }
        const int calls = client_.call_count("server.history.list");
        state_ = std::make_unique<BedOccupancyState>(printer_state_, history_.get());
        // The socket is still up, so the connection observer's first call asks for history.
        state_->init_subjects();
        REQUIRE(wait_until([&] { return client_.call_count("server.history.list") > calls; }));
        ui::UpdateQueue::instance().drain();
        REQUIRE_FALSE(history_->is_loaded(HistoryScope::RECENT));
    }

    int occupied() {
        return lv_subject_get_int(state_->get_occupied_subject());
    }

    const PrintHistoryJob& newest() const {
        return history_->get_jobs().front();
    }

    void frame(const nlohmann::json& status) {
        printer_state_.update_from_status(status);
        ui::UpdateQueue::instance().drain();
    }

    void print_stats(const char* state) {
        frame({{"print_stats", {{"state", state}, {"filename", newest().filename}}}});
    }

    MoonrakerClientMock client_;
    PrinterState printer_state_;
    std::unique_ptr<MoonrakerAPI> api_;
    std::unique_ptr<PrintHistoryManager> history_;
    std::unique_ptr<BedOccupancyState> state_;
};

PrinterExcludedObjectsState::ObjectInfo square(const char* name, float x0, float y0, float size) {
    return PrinterExcludedObjectsState::make_object_info(
        name, glm::vec2{x0 + size / 2, y0 + size / 2},
        {{x0, y0}, {x0 + size, y0}, {x0 + size, y0 + size}, {x0, y0 + size}});
}

} // namespace

TEST_CASE_METHOD(BedOccupancyStateFixture,
                 "a print starting clears the bed and bumps the version even on a clear one",
                 "[bed_occupancy][state]") {
    make_state();
    REQUIRE(occupied() == 1);
    print_stats("printing");
    CHECK(occupied() == 0);
    CHECK(state_->outlines().empty());

    print_stats("standby");
    state_->mark_cleared();
    REQUIRE(occupied() == 0);
    const int before = lv_subject_get_int(state_->get_version_subject());
    print_stats("printing");
    CHECK(occupied() == 0);
    CHECK(lv_subject_get_int(state_->get_version_subject()) > before);
}

TEST_CASE_METHOD(BedOccupancyStateFixture,
                 "outlines outlive the exclude-object geometry once a print ends",
                 "[bed_occupancy][state]") {
    make_state();
    print_stats("printing");
    printer_state_.excluded_objects_state().set_defined_objects_with_geometry(
        {square("a", 100, 100, 50), square("b", 200, 50, 20)});
    ui::UpdateQueue::instance().drain();
    REQUIRE(state_->outlines().size() == 2);

    print_stats("complete");
    REQUIRE(occupied() == 1);
    printer_state_.excluded_objects_state().clear_objects();
    ui::UpdateQueue::instance().drain();
    REQUIRE(printer_state_.excluded_objects_state().get_defined_objects().empty());

    const auto outlines = state_->outlines();
    REQUIRE(outlines.size() == 2);
    REQUIRE(outlines[0].points.size() == 4);
    CHECK(outlines[0].points[2].x == Catch::Approx(150.0f));
    CHECK(outlines[0].points[2].y == Catch::Approx(150.0f));

    // A restart of the app brings the snapshot back from the config.
    state_.reset();
    make_state();
    CHECK(state_->outlines().size() == 2);
}

TEST_CASE_METHOD(BedOccupancyStateFixture,
                 "a restart keeps the part on the bed until history has loaded",
                 "[bed_occupancy][state]") {
    make_state();
    REQUIRE(occupied() == 1);
    const double height = newest().object_height;
    const std::string job_id = newest().job_id;

    restart_with_unloaded_history(/*fail=*/false);
    CHECK(occupied() == 1);
    CHECK(state_->current().job_id == job_id);
    REQUIRE(state_->current().part_height_mm.has_value());
    CHECK(*state_->current().part_height_mm == Catch::Approx(height));
    client_.fire_deferred("server.history.list");
}

TEST_CASE_METHOD(BedOccupancyStateFixture,
                 "a failed history load keeps the part on the bed and is retried",
                 "[bed_occupancy][state]") {
    make_state();
    REQUIRE(occupied() == 1);
    const double height = newest().object_height;

    restart_with_unloaded_history(/*fail=*/true);
    CHECK(occupied() == 1);
    REQUIRE(state_->current().part_height_mm.has_value());
    CHECK(*state_->current().part_height_mm == Catch::Approx(height));

    const int calls = client_.call_count("server.history.list");
    REQUIRE(BedOccupancyStateTestAccess::fire_history_retry(*state_));
    REQUIRE(wait_until([&] { return history_->is_loaded(HistoryScope::RECENT); }));
    CHECK(client_.call_count("server.history.list") > calls);
    ui::UpdateQueue::instance().drain();
    CHECK(occupied() == 1);
    CHECK_FALSE(BedOccupancyStateTestAccess::history_retry_armed(*state_));
}

using ::PrintJobStatus;
using helix::BedOutlineSnapshot;

TEST_CASE("outline snapshot survives a round trip", "[bed_occupancy]") {
    BedOutlineSnapshot snap;
    snap.filename = "dir/part.gcode";
    snap.objects.push_back({{{10.0f, 20.0f}, {30.5f, 20.0f}, {30.5f, 40.25f}}});
    snap.objects.push_back(
        {{{100.0f, 100.0f}, {150.0f, 100.0f}, {150.0f, 150.0f}, {100.0f, 150.0f}}});

    const auto back =
        helix::bed_outline_snapshot_from_json(helix::bed_outline_snapshot_to_json(snap));
    REQUIRE(back.has_value());
    CHECK(back->filename == "dir/part.gcode");
    REQUIRE(back->objects.size() == 2);
    REQUIRE(back->objects[0].points.size() == 3);
    CHECK(back->objects[0].points[1].x == Catch::Approx(30.5f));
    CHECK(back->objects[0].points[2].y == Catch::Approx(40.3f));
    REQUIRE(back->objects[1].points.size() == 4);
    CHECK(back->objects[1].points[3].x == Catch::Approx(100.0f));
    CHECK(back->objects[1].points[3].y == Catch::Approx(150.0f));
}

TEST_CASE("outline snapshot caps objects and stores a long polygon as its bbox",
          "[bed_occupancy]") {
    BedOutlineSnapshot snap;
    snap.filename = "many.gcode";
    for (int o = 0; o < 70; ++o) {
        helix::BedObjectOutline outline;
        for (int p = 0; p < 40; ++p) {
            outline.points.emplace_back(static_cast<float>(o + p), static_cast<float>(2 * p));
        }
        snap.objects.push_back(outline);
    }
    snap.objects[1].points.resize(helix::kMaxSnapshotPointsPerObject);
    REQUIRE(snap.objects.size() > helix::kMaxSnapshotObjects);
    REQUIRE(snap.objects[0].points.size() > helix::kMaxSnapshotPointsPerObject);

    const auto back =
        helix::bed_outline_snapshot_from_json(helix::bed_outline_snapshot_to_json(snap));
    REQUIRE(back.has_value());
    CHECK(back->objects.size() == helix::kMaxSnapshotObjects);

    // Over the point cap: the whole object's bbox, corner by corner.
    const auto& box = back->objects[0].points;
    REQUIRE(box.size() == 4);
    CHECK(box[0].x == Catch::Approx(0.0f));
    CHECK(box[0].y == Catch::Approx(0.0f));
    CHECK(box[2].x == Catch::Approx(39.0f));
    CHECK(box[2].y == Catch::Approx(78.0f));

    // At the cap: the polygon itself.
    REQUIRE(back->objects[1].points.size() == helix::kMaxSnapshotPointsPerObject);
    CHECK(back->objects[1].points[31].x == Catch::Approx(32.0f));

    // The first objects are the ones kept.
    const auto& last = back->objects[helix::kMaxSnapshotObjects - 1].points;
    REQUIRE(last.size() == 4);
    CHECK(last[0].x == Catch::Approx(31.0f));
}

TEST_CASE("a malformed outline snapshot parses to nothing", "[bed_occupancy]") {
    for (const char* text : {"garbage", "", "{}", R"({"filename":"a","objects":{"x":1}})",
                             R"({"filename":"a","objects":[[["x",1]]]})"}) {
        CAPTURE(text);
        CHECK_FALSE(helix::bed_outline_snapshot_from_json(text).has_value());
    }
    CHECK(helix::bed_outline_snapshot_from_json(R"({"filename":"a","objects":[]})").has_value());
}

namespace {

constexpr double kStart = 1700000000.5;

BedOccupancyInput finished(PrintJobStatus status, double height = 38.0, std::string cleared = "",
                           double cleared_start = kStart) {
    BedOccupancyInput in;
    BedJobSummary job;
    job.job_id = "a";
    job.start_time = kStart;
    job.filename = "part.gcode";
    job.status = status;
    job.object_height_mm = height;
    in.newest = job;
    in.cleared = {std::move(cleared), cleared_start};
    return in;
}

} // namespace

TEST_CASE("which newest job leaves a part on the bed", "[bed_occupancy]") {
    struct Row {
        const char* name;
        PrintJobStatus status;
        double height;
        const char* cleared;
        double cleared_start;
        bool print_active;
        bool occupied;
    };
    using S = PrintJobStatus;
    const Row rows[] = {
        // Moonraker reuses ids after its history is reset: another start time is another job.
        {"same id, other start time", S::COMPLETED, 38, "a", kStart + 3600, false, true},
        {"cleared", S::COMPLETED, 38, "a", kStart, false, false},
        {"cancelled", S::CANCELLED, 38, "", kStart, false, true},
        {"failed", S::ERROR, 38, "", kStart, false, true},
        {"unknown", S::UNKNOWN, 38, "", kStart, false, false},
        {"running", S::IN_PROGRESS, 38, "", kStart, false, false},
        {"another print active", S::COMPLETED, 38, "", kStart, true, false},
        {"no object height", S::COMPLETED, 0, "", kStart, false, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto in = finished(row.status, row.height, row.cleared, row.cleared_start);
        in.print_active = row.print_active;
        const auto occ = helix::decide_bed_occupancy(in);
        CHECK(occ.occupied == row.occupied);
        CHECK(occ.part_height_mm.has_value() == (row.occupied && row.height > 0));
    }
    CHECK_FALSE(helix::decide_bed_occupancy(BedOccupancyInput{}).occupied); // no history
}
