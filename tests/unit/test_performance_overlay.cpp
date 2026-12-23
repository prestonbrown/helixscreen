// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"
#include "ui_overlay_performance.h"
#include "ui_settings_system.h"

#include "../test_fixtures.h"
#include "../test_helpers/performance_state_test_access.h"
#include "../test_helpers/ui_overlay_performance_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "helix_sparkline.h"
#include "performance_state.h"

#include <array>

#include "../catch_amalgamated.hpp"

using helix::perf::McuStat;
using helix::perf::PerformanceState;
using helix::perf::PerformanceStateTestAccess;
using helix::perf::PerfSample;
using helix::ui::UiOverlayPerformance;
using helix::ui::UiOverlayPerformanceTestAccess;
using helix::ui::UpdateQueue;

namespace {

/**
 * @brief XMLTestFixture subclass that additionally:
 *   - registers helix_sparkline custom widget (needed by perf_metric_row)
 *   - registers overlay_panel, header_bar, components/perf_metric_row,
 *     and performance_overlay XML components
 *   - inits + deinits PerformanceState subjects
 *   - resets UiOverlayPerformance singleton before/after each test
 */
class PerfOverlayFixture : public XMLTestFixture {
  public:
    PerfOverlayFixture() : XMLTestFixture() {
        // helix_sparkline is a native C++ widget, not an XML file.
        // register_xml_components() (called from application.cpp) handles this
        // in production; tests must do it manually.
        if (!s_perf_xml_registered) {
            helix::ui::register_helix_sparkline_widget();

            // overlay_panel depends on header_bar; register in dependency order.
            register_component("header_bar");
            register_component("overlay_panel");
            register_component("components/perf_metric_row");
            register_component("performance_overlay");

            s_perf_xml_registered = true;
        }

        PerformanceState::instance().init_subjects();

        // Guarantee a clean singleton regardless of prior test order.
        UiOverlayPerformanceTestAccess::reset(UiOverlayPerformance::instance());
    }

    ~PerfOverlayFixture() override {
        // Teardown order matters:
        // 1. Delete the overlay widget (removes all LVGL observers on perf subjects).
        // 2. Reset the singleton (clears cached root/card pointers + mcu_names_observer_).
        // 3. Deinit perf subjects (safe — no observers remain).
        //
        // XMLTestFixture::~XMLTestFixture() runs AFTER this destructor and will
        // delete the test screen. By the time it does so, the overlay widget is
        // already gone (step 1), so the screen deletion is clean.
        lv_obj_t* root = UiOverlayPerformance::instance().root();
        if (root && helix::test::widget_in_tree(root)) {
            lv_obj_delete(root);
        }
        UiOverlayPerformanceTestAccess::reset(UiOverlayPerformance::instance());

        PerformanceState::instance().deinit_subjects();
    }

    // Non-copyable
    PerfOverlayFixture(const PerfOverlayFixture&) = delete;
    PerfOverlayFixture& operator=(const PerfOverlayFixture&) = delete;

  private:
    // Performance XML components only need to be registered once per process.
    static bool s_perf_xml_registered;
};

bool PerfOverlayFixture::s_perf_xml_registered = false;

void set_mcus(std::initializer_list<const char*> mcu_names) {
    PerfSample s;
    s.host_cpu_pct = 30.0f;
    float load = 0.10f;
    for (const char* n : mcu_names) {
        McuStat m;
        m.name = n;
        m.load = load;
        load += 0.05f;
        s.mcus.push_back(m);
    }
    PerformanceStateTestAccess::apply_sample(PerformanceState::instance(), s);
}

} // namespace

// #1061: on 32-bit ARM a freshly built LV_SIZE_CONTENT row still carries LV_COORD_MAX until a
// layout pass, and rendering it then overflows int32 fill arithmetic. The overlay rebuilds only
// when the names change and lays the rows out at once.
TEST_CASE_METHOD(PerfOverlayFixture, "PerformanceOverlay rebuilds laid-out MCU rows on a new set",
                 "[performance][xml][1061]") {
    set_mcus({"mcu", "Turtle_1", "EBBCan"});
    UpdateQueue::instance().drain();

    auto* root = UiOverlayPerformance::instance().create(lv_screen_active());
    REQUIRE(root != nullptr);
    lv_obj_set_hidden(root, false);
    UpdateQueue::instance().drain();

    auto* card = lv_obj_find_by_name(root, "mcu_card");
    REQUIRE(card != nullptr);
    REQUIRE(lv_obj_get_child_count(card) == 3);
    // Sizes read with no lv_obj_update_layout() here: the overlay's own pass resolved them.
    for (uint32_t i = 0; i < lv_obj_get_child_count(card); ++i) {
        lv_obj_t* row = lv_obj_get_child(card, static_cast<int32_t>(i));
        CAPTURE(i);
        CHECK(lv_obj_get_height(row) > 0);
        CHECK(lv_obj_get_height(row) < LV_COORD_MAX);
        CHECK(lv_obj_get_width(row) > 0);
        CHECK(lv_obj_get_width(row) < LV_COORD_MAX);
    }

    lv_obj_t* first_row = lv_obj_get_child(card, 0);
    set_mcus({"mcu", "Turtle_1", "EBBCan"});
    UpdateQueue::instance().drain();
    REQUIRE(lv_obj_get_child_count(card) == 3);
    CHECK(lv_obj_get_child(card, 0) == first_row);

    set_mcus({"mcu", "Turtle_1"});
    UpdateQueue::instance().drain();
    CHECK(lv_obj_get_child_count(card) == 2);

    // A root deleted with its screen reads null, and a new one shows the rows again.
    lv_obj_delete(root);
    CHECK(UiOverlayPerformance::instance().root() == nullptr);
    root = UiOverlayPerformance::instance().create(lv_screen_active());
    REQUIRE(root != nullptr);
    UpdateQueue::instance().drain();
    CHECK(lv_obj_get_child_count(lv_obj_find_by_name(root, "mcu_card")) == 2);
}

// #1061 regression tests
//
// On 32-bit ARM, rebuilding perf_metric_row widgets (height="content" =
// LV_SIZE_CONTENT) on every perf_mcu_names notification was both wasteful and
// crash-prone: a freshly-created row carries the unresolved LV_COORD_MAX
// sentinel until the next layout pass, and a render that blits it in that
// window overflows int32 fill arithmetic → SIGSEGV. The overlay gates rebuilds on
// an actual change to the names string and forces a synchronous layout pass so
// rows never linger with unresolved coordinates. See (prestonbrown/helixscreen#1061).

// L077 regression: the overlay's observer on perf_mcu_names must carry
// PerformanceState's subject lifetime token.
//
// perf_mcu_names is NOT a never-freed singleton. PerformanceState::deinit_subjects()
// frees it (subjects_.deinit_all()) and init_subjects() recreates it on reconnect,
// printer switch, and between tests. mcu_names_observer_ lives on the overlay
// SINGLETON (not the widget), so it can outlive the subject. If it was created
// without subjects_lifetime(), tearing it down after the subject is freed calls
// lv_observer_delete() on freed memory → UAF/SEGV (lv_observer.c:584) — the same
// class of bug that 056bb40e9 fixed for HelixSparkline on perf_history_tick.
//
// This test frees the perf subjects out from under a live observer, then tears
// the observer down. Without the lifetime token the reset() below SEGVs; with it,
// ObserverGuard::reset() detects the dead subject and releases instead of removing.
TEST_CASE_METHOD(PerfOverlayFixture,
                 "PerformanceOverlay perf_mcu_names observer survives subject teardown",
                 "[performance][uaf][L077]") {
    // Seed the perf subjects so perf_mcu_names is live and non-empty.
    {
        PerfSample s;
        s.host_cpu_pct = 30.0f;
        McuStat a;
        a.name = "mcu";
        a.load = 0.10f;
        s.mcus = {a};
        PerformanceStateTestAccess::apply_sample(PerformanceState::instance(), s);
    }
    UpdateQueue::instance().drain();

    // create() registers mcu_names_observer_ on perf_mcu_names. The observer is a
    // member of the singleton, NOT tied to the widget lifetime.
    auto* root = UiOverlayPerformance::instance().create(lv_screen_active());
    REQUIRE(root != nullptr);
    UpdateQueue::instance().drain();

    // Delete the widget tree while the perf subjects are still alive so the
    // per-MCU XML binding observers unbind cleanly. mcu_names_observer_ survives
    // this (it lives on the singleton, not the widget).
    lv_obj_delete(root);

    // Free the perf subjects — the reconnect / printer-switch path. This calls
    // lv_subject_deinit(&s_mcu_names_); mcu_names_observer_ now references freed
    // memory.
    PerformanceState::instance().deinit_subjects();

    // Tear the observer down. This is the UAF site: ObserverGuard::reset() runs on
    // an observer whose subject was just freed. With subjects_lifetime() passed to
    // observe<const char*>, reset() sees the dead token and skips lv_observer_delete();
    // without it, this line SEGVs.
    UiOverlayPerformanceTestAccess::reset(UiOverlayPerformance::instance());

    // Reaching here without a crash is the regression assertion.
    REQUIRE(UiOverlayPerformance::instance().root() == nullptr);
}

// Overlay lifecycle registration
//
// The System settings Performance row pushed its overlay straight onto the nav
// stack without register_overlay_instance(). NavigationManager resolved no
// lifecycle for it, so every open was filed as "unreg" in panel telemetry and in
// the crash breadcrumb ring — and a genuine missing registration elsewhere became
// indistinguishable from this known-benign one in user logs. One debug bundle
// carried the resulting warning pair from a live printer.
//
// UiOverlayPerformance implements no IPanelLifecycle, so a null lifecycle is the
// correct registration: it marks the overlay as deliberately lifecycle-less.
// Tests run with strict registration, which aborts on an unregistered push — so
// completing this test at all is half the assertion.
TEST_CASE_METHOD(PerfOverlayFixture, "PerformanceOverlay registers with the nav stack when pushed",
                 "[performance][navigation][overlay]") {
    auto& nav = NavigationManager::instance();

    // panel_stack_[0] must hold a root panel — overlay code reads panel_stack_.back()
    // to find what sits beneath it.
    std::array<lv_obj_t*, static_cast<size_t>(kUiPanelCount)> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    nav.set_panels(panels.data());
    nav.set_active(helix::PanelId::Settings);
    UpdateQueue::instance().drain();

    REQUIRE_FALSE(nav.has_open_overlays());

    // The real production path behind the System settings Performance row.
    helix::settings::get_system_settings_overlay().open_performance();

    // push_overlay() queues its whole body through UpdateQueue.
    UpdateQueue::instance().drain();

    REQUIRE(UiOverlayPerformance::instance().root() != nullptr);
    REQUIRE(nav.has_open_overlays());
}
