// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tracker_routing.cpp
 * @brief Phase 5 tests: per-extruder consumption routing.
 *
 * Exercises FilamentConsumptionTracker's dispatch of per-extruder
 * filament_used_mm deltas to the AmsSlotSink whose backend declares a
 * slot_for_extruder() mapping for that extruder index.
 *
 * Scope boundaries:
 *   - Mock's identity mapping (extruder N -> slot N) stands in for the
 *     production overrides on Snapmaker/Toolchanger (Phase 6, out of scope).
 *   - Test drives extruder subjects via the printer state's dynamic subject
 *     pool; the tracker's own SubjectLifetime is independent of the test's.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "consumption_sink.h"
#include "core/update_queue.h"
#include "filament_consumption_tracker.h"
#include "filament_consumption_tracker_test_access.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using helix::AmsSlotSink;
using helix::FilamentConsumptionTracker;
using helix::FilamentConsumptionTrackerTestAccess;
using helix::PrintJobState;
using helix::SinkKind;

namespace {

struct TrackerRoutingFixture : LVGLTestFixture {
    helix::AmsBackendMock* mock = nullptr;

    // selected_slot < 0: identity tool->slot mapping (extruder N == slot N). Otherwise no
    // mapping, like HappyHare/CFS/ACE/IFS: one extruder, and that slot is the current one.
    explicit TrackerRoutingFixture(int selected_slot = -1) {
        auto& ams = helix::AmsState::instance();
        auto& printer = get_printer_state();

        // Full teardown: the tracker is a singleton whose sink registry
        // carries over between tests. Stop it, clear AMS sinks, reset subjects.
        FilamentConsumptionTracker::instance().stop();
        ams.clear_backends();
        ams.deinit_subjects();
        ams.init_subjects(false);
        printer.init_subjects(false);
        ams.clear_external_spool_info();

        auto m = std::make_unique<helix::AmsBackendMock>(4);
        mock = m.get();
        if (selected_slot < 0) {
            mock->set_identity_extruder_mapping_for_testing(true);
        } else {
            mock->start(); // select_slot() needs a started mock
        }
        ams.add_backend(std::move(m));

        // Seed every slot with a known, trackable configuration so per-slot
        // sinks become active on snapshot().
        for (int s = 0; s < 4; ++s) {
            helix::SlotInfo info = mock->get_slot_info(s);
            info.material = "PLA";
            info.remaining_weight_g = 1000.0f;
            info.total_weight_g = 1000.0f;
            info.spoolman_id = 0;
            helix::test::apply_edit(*mock, s, info);
        }
        if (selected_slot >= 0) {
            REQUIRE(mock->select_slot(selected_slot).success());
            REQUIRE(mock->get_current_slot() == selected_slot);
        }

        // Zero the aggregate + per-extruder subjects. PrinterPrintState
        // pre-populates kMaxExtruderScan subjects that persist across tests;
        // stale values from a prior test would fire the observers immediately
        // on registration with the OLD value (LVGL subjects notify on add),
        // consuming filament from the wrong slot before print-start snapshot.
        lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
        SubjectLifetime reset_lt;
        for (int i = 0; i < 16; ++i) {
            auto* subj = printer.print_state().get_extruder_filament_used_subject(i, reset_lt);
            if (subj) {
                lv_subject_set_int(subj, 0);
            }
        }
        helix::ui::UpdateQueue::instance().drain();

        // Start tracker; drive into PRINTING so sinks snapshot.
        FilamentConsumptionTracker::instance().start();
        FilamentConsumptionTrackerTestAccess::force_print_state(PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain();
    }

    ~TrackerRoutingFixture() override {
        FilamentConsumptionTrackerTestAccess::force_print_state(PrintJobState::COMPLETE);
        FilamentConsumptionTracker::instance().stop();
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.clear_external_spool_info();
    }
};

struct SingleExtruderRoutingFixture : TrackerRoutingFixture {
    SingleExtruderRoutingFixture() : TrackerRoutingFixture(2) {}
};

} // namespace

TEST_CASE_METHOD(TrackerRoutingFixture, "Per-extruder delta routes only to the mapped slot",
                 "[tracker][routing]") {
    auto& state = get_printer_state();
    SubjectLifetime lifetime;
    auto* e1 = state.print_state().get_extruder_filament_used_subject(1, lifetime);
    REQUIRE(e1 != nullptr);

    // Push 1000 mm on extruder1 -> slot 1 should decrement; others unchanged.
    lv_subject_set_int(e1, 1000);
    helix::ui::UpdateQueue::instance().drain();

    // 1000 mm of 1.75 mm PLA @ 1.24 g/cm^3 ~= 2.98 g consumed.
    CHECK(mock->get_slot_info(0).remaining_weight_g == 1000.0f);
    CHECK(mock->get_slot_info(1).remaining_weight_g < 1000.0f);
    CHECK(mock->get_slot_info(1).remaining_weight_g > 996.0f);
    CHECK(mock->get_slot_info(2).remaining_weight_g == 1000.0f);
    CHECK(mock->get_slot_info(3).remaining_weight_g == 1000.0f);

    // Extruder 8 is past the 4-slot mock: no slot_for_extruder, so nothing is charged.
    auto* e8 = state.print_state().get_extruder_filament_used_subject(8, lifetime);
    REQUIRE(e8 != nullptr);
    const float after1 = mock->get_slot_info(1).remaining_weight_g;
    lv_subject_set_int(e8, 1000);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(mock->get_slot_info(0).remaining_weight_g == 1000.0f);
    CHECK(mock->get_slot_info(1).remaining_weight_g == after1);
    CHECK(mock->get_slot_info(2).remaining_weight_g == 1000.0f);
    CHECK(mock->get_slot_info(3).remaining_weight_g == 1000.0f);
}

TEST_CASE_METHOD(TrackerRoutingFixture,
                 "Aggregate delta skips mapped backend (per-extruder path owns it)",
                 "[tracker][routing]") {
    // When a backend declares any slot_for_extruder() mapping, the aggregate
    // `print_stats.filament_used` stream must NOT decrement that backend's
    // sinks — otherwise we double-count with the per-extruder path.
    auto& state = get_printer_state();

    const float before0 = mock->get_slot_info(0).remaining_weight_g;
    const float before1 = mock->get_slot_info(1).remaining_weight_g;

    // Drive the aggregate subject (no per-extruder subject change).
    lv_subject_set_int(state.print_state().get_print_filament_used_subject(), 1000);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(mock->get_slot_info(0).remaining_weight_g == before0);
    CHECK(mock->get_slot_info(1).remaining_weight_g == before1);
}

// Single-extruder multi-slot backend: aggregate path with current_slot routing

TEST_CASE_METHOD(SingleExtruderRoutingFixture,
                 "Aggregate routing: single-extruder multi-slot decrements only current_slot",
                 "[tracker][routing]") {
    auto& printer = get_printer_state();
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 1000);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(mock->get_slot_info(0).remaining_weight_g == 1000.0f);
    CHECK(mock->get_slot_info(1).remaining_weight_g == 1000.0f);
    CHECK(mock->get_slot_info(2).remaining_weight_g < 1000.0f);
    CHECK(mock->get_slot_info(2).remaining_weight_g > 996.0f);
    CHECK(mock->get_slot_info(3).remaining_weight_g == 1000.0f);
}

// Gating through the tracker: the sink rules (test_consumption_sink_ams.cpp)
// as the tracker's own loop applies them to routed per-extruder deltas.
