// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "consumption_sink.h"
#include "core/update_queue.h"
#include "filament_consumption_tracker.h"
#include "lane_source_store.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using helix::ExternalSpoolSink;

namespace {

// Uses LVGLTestFixture because AmsState::init_subjects + lv_tick_get require
// LVGL initialization. Mirrors the existing tracker tests.
struct ExternalSpoolSinkFixture : LVGLTestFixture {
    /// The database the bypass record is written to.
    MockPrinter db;

    ExternalSpoolSinkFixture() {
        auto& ams = helix::AmsState::instance();
        ams.init_subjects(false);
        ams.set_moonraker_api(&db.api);

        helix::SlotInfo info;
        info.material = "PLA";
        info.remaining_weight_g = 1000.0f;
        info.total_weight_g = 1000.0f;
        helix::AmsStateTestAccess::seed_external_spool(info);
    }

    ~ExternalSpoolSinkFixture() override {
        helix::AmsState::instance().clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        helix::AmsState::instance().set_moonraker_api(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ExternalSpoolSinkFixture,
                 "ExternalSpoolSink: external write rebaselines instead of applying delta",
                 "[consumption_sink][external]") {
    ExternalSpoolSink sink;
    sink.snapshot(0.0f);
    sink.apply_delta(1000.0f); // ~3 g consumed → ~997 g remaining

    // Simulate an external writer replacing remaining_weight_g.
    auto current = helix::AmsState::instance().get_external_spool_info();
    REQUIRE(current.has_value());
    helix::SlotInfo edited = *current;
    edited.remaining_weight_g = 500.0f;
    helix::AmsStateTestAccess::seed_external_spool(edited);

    // Next tick detects the external write and rebaselines (no decrement).
    sink.apply_delta(1100.0f);
    auto snap_after_rebase = helix::AmsState::instance().get_external_spool_info();
    REQUIRE(snap_after_rebase->remaining_weight_g == 500.0f);

    // Subsequent extrusion decrements from 500g, not from the original baseline.
    sink.apply_delta(1200.0f); // only 100 mm past rebase
    auto after = helix::AmsState::instance().get_external_spool_info();
    REQUIRE(after->remaining_weight_g < 500.0f);
    REQUIRE(after->remaining_weight_g > 499.0f);
}

TEST_CASE_METHOD(ExternalSpoolSinkFixture,
                 "ExternalSpoolSink: flush writes the meter's count, not the resolved view",
                 "[consumption_sink][external][1632]") {
    ExternalSpoolSink sink;
    sink.snapshot(0.0f);
    sink.apply_delta(1000.0f); // ~3 g consumed, filed as Metered
    const float counted = helix::AmsState::instance().get_external_spool_info()->remaining_weight_g;
    REQUIRE(counted < 1000.0f);
    // The record still holds the weight it was read with.
    REQUIRE(helix::AmsState::instance().raw_external_spool_info()->remaining_weight_g == 1000.0f);

    // A resolved weight that disagrees with the meter (another reading filed
    // on the lane). Flushing must write what this sink counted.
    helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
    metered.remaining_weight_g = 500.0f;
    helix::ams::ingest(helix::ams::kBypassLaneId, metered);

    sink.flush();

    const auto written = db.client.mock_db_get("lane_data", "lane1");
    REQUIRE(written.is_object());
    CHECK(written["remaining_weight_g"].get<float>() == Catch::Approx(counted));
    CHECK(helix::AmsState::instance().raw_external_spool_info()->remaining_weight_g ==
          Catch::Approx(counted));
}

// A printer switch disconnects the client, and the external spool's sink lives
// on past it: grams metered since its last throttled persist go to this
// printer's bypass record before the disconnect, or nowhere.
TEST_CASE_METHOD(ExternalSpoolSinkFixture,
                 "teardown persists the external spool's metered weight before the disconnect",
                 "[consumption_sink][external][teardown]") {
    auto& printer = get_printer_state();
    auto& tracker = helix::FilamentConsumptionTracker::instance();
    printer.init_subjects(false);
    tracker.start();
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    helix::ui::UpdateQueue::instance().drain();
    // Inside the persist interval: the meter counts without persisting.
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 1000);
    helix::ui::UpdateQueue::instance().drain();
    const float counted = helix::AmsState::instance().get_external_spool_info()->remaining_weight_g;
    REQUIRE(counted < 1000.0f);
    REQUIRE(helix::AmsState::instance().raw_external_spool_info()->remaining_weight_g == 1000.0f);

    helix::AmsState::instance().before_disconnect();

    const auto written = db.client.mock_db_get("lane_data", "lane1");
    REQUIRE(written.is_object());
    CHECK(written["remaining_weight_g"].get<float>() == Catch::Approx(counted));

    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::STANDBY));
    helix::ui::UpdateQueue::instance().drain();
    tracker.stop();
}
