// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/mock_printer.h"
#include "ams_state.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_consumption_tracker.h"
#include "filament_consumption_tracker_test_access.h"
#include "filament_database.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdlib>
#include <filesystem>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using Catch::Matchers::WithinAbs;
using namespace helix;

TEST_CASE("length_to_weight_g converts length to grams", "[filament][conversion]") {
    struct Row {
        float mm, density, diameter, grams, margin;
    };
    const Row rows[] = {
        {1000.0f, 1.24f, 1.75f, 2.982f, 0.01f},
        {1000.0f, 1.24f, 2.85f, 7.91f, 0.05f},
        {0.0f, 1.24f, 1.75f, 0.0f, 0.0f},
        {100.0f, 0.0f, 1.75f, 0.0f, 0.0f}, // zero density: 0, never NaN or Inf
    };
    for (const auto& row : rows) {
        CAPTURE(row.mm, row.density, row.diameter);
        REQUIRE_THAT(filament::length_to_weight_g(row.mm, row.density, row.diameter),
                     WithinAbs(row.grams, row.margin));
    }
}

namespace {

/// An external spool feeding a standby printer, with the tracker's bypass record kept in a
/// mock database. The tracker is a process singleton, so teardown stops and detaches it.
struct TrackerFx {
    LVGLTestFixture fx;
    AmsState& ams = AmsState::instance();
    PrinterState& printer = get_printer_state();
    MockPrinter db;
    FilamentConsumptionTracker& tracker = FilamentConsumptionTracker::instance();

    TrackerFx() {
        ams.set_moonraker_api(&db.api);
        ams.init_subjects(false);
        printer.init_subjects(false);
    }
    ~TrackerFx() {
        tracker.stop();
        ams.clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        ams.set_moonraker_api(nullptr);
    }

    void seed_spool(const char* material, float remaining) {
        SlotInfo info;
        info.material = material;
        info.remaining_weight_g = remaining;
        info.total_weight_g = 1000.0f;
        helix::AmsStateTestAccess::seed_external_spool(info);
    }
    void set_state(PrintJobState s) {
        lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                           static_cast<int>(s));
        helix::ui::UpdateQueue::instance().drain();
    }
    void use(int mm) {
        lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), mm);
        helix::ui::UpdateQueue::instance().drain();
    }
    float remaining() {
        return ams.get_external_spool_info()->remaining_weight_g;
    }
    float persisted() {
        const auto doc = db.client.mock_db_get("lane_data", "lane1");
        REQUIRE(doc.is_object());
        return doc["remaining_weight_g"].get<float>();
    }
};

} // namespace

// 1000 mm of 1.75mm PLA at 1.24 g/cm^3 is about 2.982 g.
TEST_CASE("tracker follows a print from start to finish", "[filament][tracker]") {
    {
        TrackerFx t;
        t.seed_spool("PLA", 1000.0f);
        t.set_state(PrintJobState::STANDBY);
        t.tracker.start();
        t.use(0);
        REQUIRE_FALSE(t.tracker.is_active());
        t.set_state(PrintJobState::PRINTING);
        REQUIRE(t.tracker.is_active());

        t.use(1000);
        CHECK(t.remaining() == Approx(997.018f).margin(0.05));

        // An outside write (a user edit) replaces the weight. The next tick re-snapshots and
        // the one after counts only its own 100 mm, not 1200 mm (which gives about 496 g).
        SlotInfo edited = *t.ams.get_external_spool_info();
        edited.remaining_weight_g = 500.0f;
        helix::AmsStateTestAccess::seed_external_spool(edited);
        t.use(1100);
        t.use(1200);
        CHECK(t.remaining() == Approx(499.7f).margin(0.1));

        t.set_state(PrintJobState::COMPLETE);
        CHECK(t.persisted() == Approx(499.7f).margin(0.1));
        CHECK_FALSE(t.tracker.is_active());
    }

    // Using more than the spool holds clamps at zero.
    TrackerFx t;
    t.seed_spool("PLA", 5.0f);
    t.tracker.start();
    t.use(0);
    t.set_state(PrintJobState::PRINTING);
    t.use(10000);
    CHECK(t.remaining() == 0.0f);
}

TEST_CASE("tracker stays inactive without a usable external spool", "[filament][tracker]") {
    struct Row {
        const char* material; ///< nullptr for no external spool
    };
    for (const auto& row : {Row{nullptr}, Row{"UnknownNovelMaterial9000"}}) {
        INFO((row.material ? row.material : "(no spool)"));
        TrackerFx t;
        if (row.material)
            t.seed_spool(row.material, 1000.0f);
        else
            t.ams.clear_external_spool_info();
        t.tracker.start();
        t.set_state(PrintJobState::PRINTING);
        CHECK_FALSE(t.tracker.is_active());
    }
}

TEST_CASE("tracker throttles disk persist during print", "[filament][tracker]") {
    TrackerFx t;
    t.seed_spool("PLA", 1000.0f);
    // start() installs the ExternalSpoolSink on its first call in the process, so the
    // override comes after it, or it silently misses and the 60 s interval applies.
    t.tracker.start();
    REQUIRE(FilamentConsumptionTrackerTestAccess::set_persist_interval(t.tracker, 1));
    t.use(0);
    t.set_state(PrintJobState::PRINTING);
    REQUIRE(t.tracker.is_active());

    lv_tick_inc(2);
    t.use(10000);
    CHECK(t.persisted() == Approx(970.18f).margin(0.1));

    // The sink is a process-lifetime singleton: put the production interval back.
    (void)FilamentConsumptionTrackerTestAccess::set_persist_interval(t.tracker, 0);
}
