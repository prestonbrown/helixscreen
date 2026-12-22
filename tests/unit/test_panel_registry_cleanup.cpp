// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_calibration_pid.h"
#include "ui_panel_macros.h"

#include "../lvgl_test_fixture.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "misc/lv_timer_private.h" // timer_cb — assert the cancel neutered it

#include <memory>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "Panel registry: destroy_all runs in reverse order",
                 "[shutdown][registry][panel-lifecycle]") {
    auto& registry = StaticPanelRegistry::instance();
    registry.destroy_all(); // Start clean

    std::vector<std::string> destruction_order;

    registry.register_destroy("PanelA",
                              [&destruction_order]() { destruction_order.push_back("A"); });
    registry.register_destroy("PanelB",
                              [&destruction_order]() { destruction_order.push_back("B"); });
    registry.register_destroy("PanelC",
                              [&destruction_order]() { destruction_order.push_back("C"); });

    registry.destroy_all();

    // Panels destroyed in reverse registration order (LIFO)
    REQUIRE(destruction_order.size() == 3);
    REQUIRE(destruction_order[0] == "C");
    REQUIRE(destruction_order[1] == "B");
    REQUIRE(destruction_order[2] == "A");
}

// deinit_one() rather than deinit_all(): in a test binary the registry also holds entries from
// earlier fixtures, some capturing destroyed objects (see XMLTestFixture in test_fixtures.cpp).

TEST_CASE_METHOD(LVGLTestFixture, "Panel registry: subject deinit resurrects no destroyed panel",
                 "[shutdown][registry][panel-lifecycle]") {
    auto& panels = StaticPanelRegistry::instance();
    struct Row {
        const char* name;
        void (*boot)(); // lazily creates the panel and registers its subjects
    };
    const Row rows[] = {
        {"MacrosPanel", [] { get_global_macros_panel().init_subjects(); }},
        {"PIDCalibrationPanel", [] { get_global_pid_cal_panel().init_subjects(); }},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        panels.destroy_all(); // earlier tests may have left registrations
        row.boot();
        REQUIRE(panels.count() >= 1);
        // Shutdown destroys panels first, then runs the subject deinit callbacks.
        panels.destroy_all();
        REQUIRE(panels.count() == 0);
        REQUIRE(StaticSubjectRegistry::instance().deinit_one(row.name));
        // A callback reaching through the auto-creating getter builds a replacement panel,
        // which registers a destroy callback of its own.
        REQUIRE(panels.count() == 0);
    }
}

// A panel destroyed mid-calibration never runs stop_progress_tracking(), and
// StaticPanelRegistry::destroy_all() runs BEFORE lv_deinit() — so a live ETA tick
// would dispatch into a freed `this`. Same shape as the wizard's auto-probe timer
// (#1173); the destructor has to cancel it itself.
TEST_CASE_METHOD(LVGLTestFixture,
                 "Panel registry: PIDCalibrationPanel destructor cancels the ETA timer",
                 "[shutdown][registry][panel-lifecycle][timer][regression]") {
    auto panel = std::make_unique<PIDCalibrationPanel>();
    panel->arm_eta_timer_for_test();

    lv_timer_t* timer = panel->eta_timer_for_test();
    REQUIRE(timer != nullptr);
    REQUIRE(timer->timer_cb != nullptr);

    panel.reset();

    // Neutered, not deleted: lv_timer_cancel_safe() nulls the callback and lets
    // lv_timer_handler reap the timer on its next pass. Reading it here is safe
    // because the timer is LVGL-owned memory, not the panel's.
    REQUIRE(timer->timer_cb == nullptr);

    // A still-armed tick would dispatch into the freed panel here.
    process_lvgl(50);
}
