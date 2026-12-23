// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TempGraphController::reattach_observers() rebinds observers after a reconnect
// without tearing the chart down (#1245). Attaching fires each observer with the
// subject's pre-disconnect value, and observe<int>() only queues that handler, so
// it runs a UpdateQueue tick later. Suppression scoped to reattach_observers()
// itself does nothing.

#include "../../include/temp_graph_controller.h"
#include "../../include/ui_temp_graph.h"
#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "lvgl/lvgl.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Connection-state subject values. These are the subject's own documented
/// contract (printer_network_state.h: 0=disconnected, 1=connecting, 2=connected,
/// 3=reconnecting, 4=failed), not values re-derived from the observer.
/// TEST_MIRROR_OK: the transition below is driven through the REAL
/// setup_connection_observer() by writing the real PrinterState subject; only the
/// two enum values it compares against are named locally, because production
/// spells them as bare literals with no shared enum to import.
constexpr int kConnDisconnected = 0;
constexpr int kConnConnected = 2;

class TempGraphReattachFixture : public LVGLTestFixture {
  public:
    TempGraphReattachFixture() {
        get_printer_state().init_subjects(false);

        // Zero the bed subject before any controller attaches to it. The
        // subject is process-global and keeps whatever the previous test left
        // in it; a non-zero value passes the handler's validity filter, so the
        // attach fire at construction lands a real point AND arms that series'
        // SAMPLE_INTERVAL_SEC throttle. The follow-up reading these tests push
        // would then be throttled away, and the assertion would blame the
        // suppression flag for a co-tenant's leftover state.
        if (auto* bed = get_printer_state().temperature_state().get_bed_temp_subject()) {
            lv_subject_set_int(bed, 0);
        }
        settle();
    }

    ~TempGraphReattachFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Run the queue until nothing new is scheduled. A single drain() is not
    /// enough here: process_pending() swaps the queue out before running it, so
    /// callbacks queued FROM a callback (the attach fires, then the suppression
    /// clear behind them) land on the following tick.
    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Drive a disconnect → reconnect transition past the controller's
    /// connection observer, then let everything it scheduled run.
    static void reconnect() {
        auto* conn = get_printer_state().network_state().get_printer_connection_state_subject();
        REQUIRE(conn != nullptr);
        lv_subject_set_int(conn, kConnDisconnected);
        settle();
        lv_subject_set_int(conn, kConnConnected);
        settle();
    }
};

/// Build a bed-only controller and park a stale reading in the bed subject
/// WITHOUT letting it reach the chart, so the series' throttle timestamp stays
/// at zero. That is the state a backgrounded graph resumes in: the subject
/// still holds the pre-suspend temperature, and the series has not sampled for
/// far longer than the 3 s throttle window, so the throttle will not save us.
std::unique_ptr<TempGraphController> make_stale_controller(lv_obj_t* parent, int stale_deci) {
    TempGraphControllerConfig cfg;
    cfg.series = {{"heater_bed", lv_color_hex(0x88C0D0), true, "Bed"}};

    auto controller = std::make_unique<TempGraphController>(parent, cfg);
    REQUIRE(controller->is_valid());
    TempGraphReattachFixture::settle();

    // Pin the precondition the throttle reasoning depends on: nothing has been
    // sampled yet, so a later reading cannot be rejected for arriving too soon.
    REQUIRE(controller->graph()->visible_point_count == 0);

    auto* bed = get_printer_state().temperature_state().get_bed_temp_subject();
    REQUIRE(bed != nullptr);

    controller->pause();
    lv_subject_set_int(bed, stale_deci);
    TempGraphReattachFixture::settle();
    controller->resume();
    TempGraphReattachFixture::settle();

    return controller;
}

} // namespace

TEST_CASE_METHOD(TempGraphReattachFixture,
                 "Reattach drops the stale subject value and takes the next real sample",
                 "[controller][temp_graph_controller][1245]") {
    auto controller = make_stale_controller(test_screen(), 2000); // 200.0 C, stale

    const int baseline = controller->graph()->visible_point_count;

    reconnect();

    // An attach fire runs a tick after reattach_observers() returns; unsuppressed
    // it would stamp 200.0 C at `now`.
    REQUIRE(controller->graph()->visible_point_count == baseline);

    // A fresh reading must land: suppression that is never cleared freezes the graph.
    auto* bed = get_printer_state().temperature_state().get_bed_temp_subject();
    lv_subject_set_int(bed, 2100);
    settle();
    REQUIRE(controller->graph()->visible_point_count == baseline + 1);

    controller.reset();
    settle();
}

TEST_CASE_METHOD(TempGraphReattachFixture, "Reattach keeps the graph and its series alive",
                 "[controller][temp_graph_controller][1245]") {
    TempGraphControllerConfig cfg;
    cfg.series = {
        {"extruder", lv_color_hex(0xFF4444), true, "Nozzle"},
        {"heater_bed", lv_color_hex(0x88C0D0), true, "Bed"},
    };
    auto controller = std::make_unique<TempGraphController>(test_screen(), cfg);
    REQUIRE(controller->is_valid());
    settle();

    auto* graph_before = controller->graph();
    const SeriesId bed_id = controller->series_id_for("heater_bed");
    REQUIRE(bed_id != SeriesId::None);

    reconnect();

    // reattach_observers() explicitly does NOT rebuild: the widget, the series
    // IDs, and therefore the chart data all survive.
    REQUIRE(controller->graph() == graph_before);
    REQUIRE(controller->series_id_for("heater_bed") == bed_id);
    REQUIRE(controller->series_id_for("extruder") != SeriesId::None);

    controller.reset();
    settle();
}

TEST_CASE_METHOD(TempGraphReattachFixture,
                 "The first reading of a sample slot pushes every series at once",
                 "[controller][temp_graph_controller]") {
    auto* bed = get_printer_state().temperature_state().get_bed_temp_subject();
    auto* chamber = get_printer_state().temperature_state().get_chamber_temp_subject();
    REQUIRE(bed != nullptr);
    REQUIRE(chamber != nullptr);
    lv_subject_set_int(chamber, 0);
    settle();

    TempGraphControllerConfig cfg;
    cfg.series = {{"heater_bed", lv_color_hex(0x88C0D0), false, "Bed"},
                  {"chamber", lv_color_hex(0xA3BE8C), false, "Chamber"}};
    constexpr int64_t slot = UI_TEMP_GRAPH_SAMPLE_INTERVAL_SEC * 1000;
    int64_t now = 1'000'000 * slot + 100;
    cfg.now_ms = [&now] { return now; };
    auto controller = std::make_unique<TempGraphController>(test_screen(), cfg);
    REQUIRE(controller->is_valid());
    settle();
    const int baseline = controller->graph()->visible_point_count;

    lv_subject_set_int(bed, 600);
    lv_subject_set_int(chamber, 300);
    settle();
    REQUIRE(controller->graph()->visible_point_count == baseline + 2);

    // Next slot: a bed reading alone brings the chamber's latest value with it.
    now += slot;
    lv_subject_set_int(bed, 610);
    settle();
    REQUIRE(controller->graph()->visible_point_count == baseline + 4);

    // The chamber's own reading in the same slot adds nothing.
    lv_subject_set_int(chamber, 310);
    settle();
    REQUIRE(controller->graph()->visible_point_count == baseline + 4);

    // A reading from before a pause is not current: after resume, the bed's push
    // in a new slot leaves the chamber out until the chamber reports again.
    controller->pause();
    lv_subject_set_int(chamber, 400);
    settle();
    controller->resume();
    settle();
    const int after_resume = controller->graph()->visible_point_count;
    now += slot;
    lv_subject_set_int(bed, 620);
    settle();
    REQUIRE(controller->graph()->visible_point_count == after_resume + 1);

    controller.reset();
    settle();
}

TEST_CASE_METHOD(TempGraphReattachFixture, "Detach runs no queued callback",
                 "[temp_graph][drain_reentrancy]") {
    TempGraphControllerConfig cfg;
    cfg.series = {{"heater_bed", lv_color_hex(0x88C0D0), true, "Bed"}};
    auto controller = std::make_unique<TempGraphController>(test_screen(), cfg);
    REQUIRE(controller->is_valid());
    settle();

    bool ran = false;
    helix::ui::UpdateQueue::instance().queue("test::drain_canary", [&ran]() { ran = true; });
    controller->detach();
    CHECK_FALSE(ran);
    settle();
    CHECK(ran);
}
