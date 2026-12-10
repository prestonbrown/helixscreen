// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_ams_mini_status.cpp
 * @brief Tests for the ams_mini_status home dashboard widget (wide spool view)
 */

#include "ui_ams_lane_bar.h"
#include "ui_ams_mini_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_widget_labels.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_mini_test_helpers.h"
#include "ams_state.h"
#include "config.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "spool_remaining_format.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLUITestFixture, "ams registry: scalable to 4x wide",
                 "[ui][ams_mini][registry]") {
    const PanelWidgetDef* def = find_widget_def("ams");
    REQUIRE(def != nullptr);
    // Spans are authored in tracks, and a track is half a cell, so four cells
    // of width is 4 * TRACKS_PER_CELL. Derived rather than written out so the
    // widget's authored reach stays four cells if the track resolution changes.
    REQUIRE(def->max_colspan == 4 * helix::GridLayout::TRACKS_PER_CELL);
}

// The Filament panel embeds the strip with clickable="false" inside a row whose
// own handler opens the AMS panel. A press on the bars bubbles through the
// frame to that row, so only one of the two may open the panel.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: one tap on an embedded strip is one open",
                 "[ui][ams_mini][tap]") {
    ui_ams_mini_status_init();
    helix::AmsState::instance().clear_backends();

    lv_obj_t* host = lv_obj_create(test_screen());
    int host_taps = 0;
    lv_obj_add_event_cb(
        host, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
        LV_EVENT_CLICKED, &host_taps);
    const char* embedded[] = {"clickable", "false", "event_bubble", "true", nullptr};
    auto* strip = static_cast<lv_obj_t*>(lv_xml_create(host, "ams_mini_status", embedded));
    REQUIRE(strip != nullptr);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* bars = UITest::find_by_name(strip, "ams_bars_container");
    REQUIRE(bars != nullptr);
    REQUIRE(lv_obj_has_flag(bars, LV_OBJ_FLAG_CLICKABLE));

    {
        helix::LogCapture capture;
        lv_obj_send_event(bars, LV_EVENT_CLICKED, nullptr);
        CHECK(host_taps == 1);
        CHECK(capture.count_containing("[AmsMiniStatus] Clicked") == 0);
    }

    // A strip standing on its own still opens the panel itself.
    auto* standalone =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_mini_status", nullptr));
    REQUIRE(standalone != nullptr);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* own_bars = UITest::find_by_name(standalone, "ams_bars_container");
    REQUIRE(own_bars != nullptr);
    helix::LogCapture capture;
    lv_obj_send_event(own_bars, LV_EVENT_CLICKED, nullptr);
    CHECK(capture.count_containing("[AmsMiniStatus] Clicked") == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: set_width applies its width argument",
                 "[ui][ams_mini]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    REQUIRE(w != nullptr);
    // Flush the AmsState auto-sync queued at create time before seeding slots
    // (see the mode test below for why).
    helix::ui::UpdateQueue::instance().drain();

    ui_ams_mini_status_set_slot_count(w, 2);
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 70);
    ui_ams_mini_status_set_slot_label(w, 1, "PETG", 40);

    // Note: set_width does NOT resize the widget object itself (the manager
    // owns the grid cell); width_px is a render hint. The observable effect of
    // the call is therefore the rebuild it triggers, and the width is what
    // picks the render mode. Drive it high->low->high so a set_width that
    // ignored its argument (or only ever built one mode) cannot pass.
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* spools = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(spools != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(spools));

    // Dropping below w_normal() hides the spool view rather than deleting it (the
    // container is built once and recycled), so assert on the flag.
    ui_ams_mini_status_set_width(w, 130);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(UITest::find_by_name(w, "ams_spools_container") == spools);
    REQUIRE(lv_obj_is_hidden(spools));

    // Bar mode renders ams_lane_bar widgets, each bound to its slot.
    REQUIRE(UITest::find_by_name(w, "ams_bars_container") != nullptr);
    lv_obj_t* bar0 = ams_mini_test::lane_bar_for_slot(w, 0);
    REQUIRE(bar0 != nullptr);
    REQUIRE(helix::ui::ams_lane_bar_slot_index(bar0) == 0);

    // ...and coming back up shows it again.
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(lv_obj_is_hidden(spools));

    lv_obj_delete(w);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: width_px >= w_normal() selects spool mode",
                 "[ui][ams_mini][mode]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    // Flush any initial AmsState auto-sync queued at create time (a prior test in
    // the shard may have left AmsState with slots). The widget auto-binds to
    // AmsState and sync_from_ams_state() would otherwise clobber slot_count below.
    helix::ui::UpdateQueue::instance().drain();
    ui_ams_mini_status_set_slot_count(w, 2);
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 70);
    ui_ams_mini_status_set_slot_label(w, 1, "PETG", 40);

    ui_ams_mini_status_set_width(w, 130); // narrow -> bar mode, no spools container
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(UITest::find_by_name(w, "ams_spools_container") == nullptr);

    ui_ams_mini_status_set_width(w, 260); // wide -> spool mode
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* spools = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(spools != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(spools));
    lv_obj_delete(w);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: cell has spool + material + pct",
                 "[ui][ams_mini][spool]") {
    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "3d");
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain(); // flush stray auto-sync
    ui_ams_mini_status_set_slot_count(w, 1);
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 73);
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* mat = UITest::find_by_name(w, "spool_material_0");
    lv_obj_t* pct = UITest::find_by_name(w, "spool_pct_0");
    REQUIRE(mat != nullptr);
    REQUIRE(pct != nullptr);
    REQUIRE(std::string(lv_label_get_text(mat)) == "PLA");
    REQUIRE(std::string(lv_label_get_text(pct)) == "73%");
    REQUIRE(UITest::find_by_name(w, "spool_cell_0") != nullptr);
    lv_obj_delete(w);
}

// An empty lane with no assigned identity names its purpose ("Empty"), matching
// the ams_slot material label: "--" reads as "assigned, unknown material".
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: unassigned empty slot reads Empty",
                 "[ui][ams_mini][spool]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain();
    ui_ams_mini_status_set_slot_count(w, 1);
    ui_ams_mini_status_set_slot_label(w, 0, "", -1);
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(std::string(lv_label_get_text(UITest::find_by_name(w, "spool_material_0"))) ==
            std::string(lv_tr("Empty")));
    REQUIRE(std::string(lv_label_get_text(UITest::find_by_name(w, "spool_pct_0"))) == "");
    lv_obj_delete(w);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: all slots present incl multi-unit",
                 "[ui][ams_mini][spool]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain();
    ui_ams_mini_status_set_slot_count(w, 12); // > kMaxVisible(8): uncapped vector
    for (int i = 0; i < 12; ++i)
        ui_ams_mini_status_set_slot_label(w, i, "PLA", 50);
    ui_ams_mini_status_set_width(w, 520);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* spools = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(spools != nullptr);
    // Every slot has its cell; the ones that do not fit scroll.
    for (int i = 0; i < 12; ++i)
        CHECK(UITest::find_by_name(w, ("spool_cell_" + std::to_string(i)).c_str()) != nullptr);
    lv_obj_delete(w);
}

// Drives the SPOOL view through the REAL canonical data path: a mock backend is
// installed into AmsState, sync_from_backend() bumps slots_version, the widget's
// observer fires sync_from_ams_state(), and the spool labels must reflect the
// backend's material + remaining percent (not external set_slot_label). This is the
// path that guards bar/spool cache divergence on every AmsState event.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: sync_from_ams_state feeds spool cells",
                 "[ui][ams_mini][spool][sync]") {
    using namespace helix;
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);

    auto mock = std::make_unique<helix::AmsBackendMock>(2);
    auto* mock_ptr = mock.get();
    ams.set_backend(std::move(mock));
    mock_ptr->start();

    // Deterministic known data: slot 0 = PETG with 600 g left, slot 1 = ABS with 250 g.
    helix::SlotInfo s0 = mock_ptr->get_slot_info(0);
    s0.status = helix::SlotStatus::AVAILABLE;
    s0.material = "PETG";
    s0.total_weight_g = 1000.0f;
    s0.remaining_weight_g = 600.0f;
    helix::test::apply_edit(*mock_ptr, 0, s0);

    helix::SlotInfo s1 = mock_ptr->get_slot_info(1);
    s1.status = helix::SlotStatus::AVAILABLE;
    s1.material = "ABS";
    s1.total_weight_g = 1000.0f;
    s1.remaining_weight_g = 250.0f;
    helix::test::apply_edit(*mock_ptr, 1, s1);

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 260);       // spool mode
    helix::ui::UpdateQueue::instance().drain(); // flush create-time auto-sync

    // Canonical path: bump slots_version -> widget observer -> sync_from_ams_state.
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* mat0 = UITest::find_by_name(w, "spool_material_0");
    lv_obj_t* pct0 = UITest::find_by_name(w, "spool_pct_0");
    lv_obj_t* mat1 = UITest::find_by_name(w, "spool_material_1");
    lv_obj_t* pct1 = UITest::find_by_name(w, "spool_pct_1");
    REQUIRE(mat0 != nullptr);
    REQUIRE(pct0 != nullptr);
    REQUIRE(mat1 != nullptr);
    REQUIRE(pct1 != nullptr);
    REQUIRE(std::string(lv_label_get_text(mat0)) == "PETG");
    // Grams left, the lane knowing them.
    REQUIRE(std::string(lv_label_get_text(pct0)) == helix::format_spool_grams(600.0f));
    REQUIRE(std::string(lv_label_get_text(mat1)) == "ABS");
    REQUIRE(std::string(lv_label_get_text(pct1)) == helix::format_spool_grams(250.0f));

    lv_obj_delete(w);
    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}

// The loaded (active) lane's badge must use the "success" accent color; non-active
// lanes keep the neutral "ams_badge_bg". Drives the canonical AmsState path: the mock
// starts with slot 0 loaded (current_slot=0), sync_from_backend() propagates that to
// the current_slot subject, and rebuild_spools() colors the active badge.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: active lane badge uses success color",
                 "[ui][ams_mini][spool]") {
    using namespace helix;
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);

    auto mock = std::make_unique<helix::AmsBackendMock>(2);
    auto* mock_ptr = mock.get();
    ams.set_backend(std::move(mock));
    mock_ptr->start();

    // Mock initializes slot 0 LOADED with current_slot=0 -> lane 0 is the active lane.
    helix::SlotInfo s0 = mock_ptr->get_slot_info(0);
    s0.material = "PETG";
    s0.total_weight_g = 1000.0f;
    s0.remaining_weight_g = 600.0f;
    helix::test::apply_edit(*mock_ptr, 0, s0);

    helix::SlotInfo s1 = mock_ptr->get_slot_info(1);
    s1.status = helix::SlotStatus::AVAILABLE;
    s1.material = "ABS";
    s1.total_weight_g = 1000.0f;
    s1.remaining_weight_g = 250.0f;
    helix::test::apply_edit(*mock_ptr, 1, s1);

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 260); // spool mode
    helix::ui::UpdateQueue::instance().drain();

    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(lv_subject_get_int(ams.get_current_slot_subject()) == 0);

    lv_obj_t* b0 = UITest::find_by_name(w, "spool_badge_0");
    lv_obj_t* b1 = UITest::find_by_name(w, "spool_badge_1");
    REQUIRE(b0 != nullptr);
    REQUIRE(b1 != nullptr);

    lv_color_t success = theme_manager_get_color("success");
    lv_color_t neutral = theme_manager_get_color("ams_badge_bg");
    REQUIRE(lv_color_eq(lv_obj_get_style_bg_color(b0, LV_PART_MAIN), success)); // active lane
    REQUIRE(lv_color_eq(lv_obj_get_style_bg_color(b1, LV_PART_MAIN), neutral)); // non-active lane

    lv_obj_delete(w);
    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: a pooled badge follows the numbering",
                 "[ui][ams_mini][spool][zero-numbering]") {
    helix::AmsState::instance().set_backend(nullptr); // only then does the widget number a badge
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain(); // flush stray auto-sync
    ui_ams_mini_status_set_slot_count(w, 2);
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 70);
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* badge = UITest::find_by_name(w, "spool_badge_0");
    REQUIRE(badge != nullptr);
    CHECK(std::string(lv_label_get_text(lv_obj_get_child(badge, 0))) == "1");

    {
        ScopedZeroLaneNumbering zero;
        ui_ams_mini_status_refresh(w);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(UITest::find_by_name(w, "spool_badge_0") == badge);
        CHECK(std::string(lv_label_get_text(lv_obj_get_child(badge, 0))) == "0");
    }
    lv_obj_delete(w);
}

// Cells are pooled: created once per lane and updated in place, so a sync that
// changes only lane DATA keeps the same cell objects (only a lane-count change
// may recreate). Guards both the churn the pooling exists for and the in-place
// label update actually landing.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini spool mode: data changes update cells in place",
                 "[ui][ams_mini][spool]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain();
    ui_ams_mini_status_set_slot_count(w, 2);
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 70);
    ui_ams_mini_status_set_slot_label(w, 1, "PETG", 40);
    ui_ams_mini_status_set_width(w, 260);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* sc = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(sc != nullptr);
    lv_obj_t* cell0_before = UITest::find_by_name(w, "spool_cell_0");
    REQUIRE(cell0_before != nullptr);

    // Re-feed IDENTICAL data + refresh -> same cell objects.
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 70);
    ui_ams_mini_status_set_slot_label(w, 1, "PETG", 40);
    ui_ams_mini_status_refresh(w);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(UITest::find_by_name(w, "spool_cell_0") == cell0_before); // same object => no rebuild

    // Change data -> still the same cell, with the new label applied to it.
    ui_ams_mini_status_set_slot_label(w, 0, "ABS", 20);
    ui_ams_mini_status_refresh(w);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(UITest::find_by_name(w, "spool_cell_0") == cell0_before); // pooled, not recreated
    lv_obj_t* mat0 = UITest::find_by_name(w, "spool_material_0");
    REQUIRE(mat0 != nullptr);
    REQUIRE(std::string(lv_label_get_text(mat0)) == "ABS");
    lv_obj_delete(w);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: 2x->1x restores bar view", "[ui][ams_mini][mode]") {
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    helix::ui::UpdateQueue::instance().drain();
    ui_ams_mini_status_set_slot_count(w, 2);
    ui_ams_mini_status_set_slot_label(w, 0, "PLA", 70);
    ui_ams_mini_status_set_slot_label(w, 1, "PETG", 40);

    ui_ams_mini_status_set_width(w, 260); // -> SPOOL (hides bars_container)
    helix::ui::UpdateQueue::instance().drain();
    ui_ams_mini_status_set_width(w, 130); // -> back to BAR
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* spools = UITest::find_by_name(w, "ams_spools_container");
    REQUIRE(spools != nullptr);
    REQUIRE(lv_obj_is_hidden(spools)); // spools hidden in bar mode
    lv_obj_t* bars = UITest::find_by_name(w, "ams_bars_container");
    REQUIRE(bars != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(bars)); // bars visible again
    lv_obj_delete(w);
}

// Both observers the widget attaches watch AmsState-owned subjects, and
// AmsState::deinit_subjects() frees every observer node on them at once. A
// guard that never learned its subject died stays truthy with a dangling
// lv_observer_t*, so on_delete()'s reset() removes an observer that no longer
// exists. The widget is deleted AFTER the owner's teardown here because that is
// the order a test binary produces: one test tears the singleton down, a later
// one destroys a widget built before it.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: observers survive AmsState's subject teardown",
                 "[ui][ams_mini][teardown][observer]") {
    struct SubjectOwnerRestore {
        ~SubjectOwnerRestore() {
            helix::AmsState::instance().init_subjects(true);
        }
    } restore_ams_subjects;

    helix::AmsState::instance().init_subjects(true);
    REQUIRE(helix::AmsState::instance().get_current_slot_subject() != nullptr);

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    REQUIRE(w != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    helix::AmsState::instance().deinit_subjects();

    lv_obj_delete(w);
    helix::ui::UpdateQueue::instance().drain();

    SUCCEED("widget teardown completed without walking freed observer nodes");
}

namespace {
/// A mock whose slots split into units of the given sizes.
class UnitSplitMock : public AmsBackendMock {
  public:
    explicit UnitSplitMock(int slot_count) : AmsBackendMock(slot_count) {}
    std::vector<int> unit_sizes;
    int current = -1; ///< the lane loaded into the toolhead; -1 none

    [[nodiscard]] bool is_filament_loaded() const override {
        return current >= 0;
    }
    [[nodiscard]] int get_current_slot() const override {
        return current;
    }
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.current_slot = current;
        info.filament_loaded = current >= 0;
        std::vector<SlotInfo> all;
        for (const auto& unit : info.units)
            all.insert(all.end(), unit.slots.begin(), unit.slots.end());
        info.units.clear();
        int first = 0;
        for (size_t u = 0; u < unit_sizes.size(); ++u) {
            AmsUnit unit;
            unit.unit_index = static_cast<int>(u);
            unit.name = "Unit_" + std::to_string(u);
            unit.slot_count = unit_sizes[u];
            unit.first_slot_global_index = first;
            for (int s = 0; s < unit_sizes[u] && first + s < static_cast<int>(all.size()); ++s)
                unit.slots.push_back(all[first + s]);
            info.units.push_back(unit);
            first += unit_sizes[u];
        }
        return info;
    }
};
} // namespace

// Bars are pooled across rebuilds while unit rows come and go. A row condemned
// with bars still inside would free them under the pool's pointers.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: a condemned unit row keeps its pooled bars",
                 "[ui][ams_mini]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<UnitSplitMock>(8);
    auto* raw = mock.get();
    raw->unit_sizes = {3, 3, 2};
    ams.set_backend(std::move(mock));
    ams.sync_from_backend();

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 130);
    helix::ui::UpdateQueue::instance().drain();

    auto bar_for_slot = [&](int slot) -> lv_obj_t* {
        lv_obj_t* bars = UITest::find_by_name(w, "ams_bars_container");
        std::vector<lv_obj_t*> stack{bars};
        while (!stack.empty()) {
            lv_obj_t* o = stack.back();
            stack.pop_back();
            if (helix::ui::ams_lane_bar_slot_index(o) == slot)
                return o;
            for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i)
                stack.push_back(lv_obj_get_child(o, static_cast<int32_t>(i)));
        }
        return nullptr;
    };
    REQUIRE(bar_for_slot(7) != nullptr);

    // Three units -> two: the third unit's row is condemned. Its bars must
    // survive the deferred delete.
    raw->unit_sizes = {3, 3};
    ams.sync_from_backend();
    ams.bump_slots_version(); // a unit split alone moves no slot field
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    lv_obj_t* bar7 = bar_for_slot(7);
    REQUIRE(bar7 != nullptr);
    CHECK(lv_obj_is_hidden(bar7));

    // ...and come back when the unit does.
    raw->unit_sizes = {3, 3, 2};
    ams.sync_from_backend();
    ams.bump_slots_version(); // a unit split alone moves no slot field
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    bar7 = bar_for_slot(7);
    REQUIRE(bar7 != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(bar7));

    lv_obj_delete(w);
    ams.clear_backends();
    ams.deinit_subjects();
}

// The bar view boxes each unit and checks the box of the unit feeding the
// toolhead; the check moves with the active lane.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: the active unit's box follows the active lane",
                 "[ui][ams_mini]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<UnitSplitMock>(8);
    auto* raw = mock.get();
    raw->unit_sizes = {4, 4};
    raw->current = 1;
    ams.set_backend(std::move(mock));
    ams.sync_from_backend();

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 130);
    helix::ui::UpdateQueue::instance().drain();

    auto box_of = [&](int slot) {
        lv_obj_t* bar = ams_mini_test::lane_bar_for_slot(w, slot);
        REQUIRE(bar != nullptr);
        return lv_obj_get_parent(lv_obj_get_parent(bar)); // lanes -> unit box
    };
    REQUIRE(box_of(0) != box_of(4));
    CHECK(lv_obj_has_state(box_of(0), LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(box_of(4), LV_STATE_CHECKED));

    raw->current = 6;
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(50);
    CHECK_FALSE(lv_obj_has_state(box_of(0), LV_STATE_CHECKED));
    CHECK(lv_obj_has_state(box_of(4), LV_STATE_CHECKED));

    lv_obj_delete(w);
    ams.clear_backends();
    ams.deinit_subjects();
}

// A unit too wide for its tile shows only the lanes that fit; the active lane
// is always among them.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: a cut unit shows its active lane",
                 "[ui][ams_mini]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<UnitSplitMock>(12);
    auto* raw = mock.get();
    raw->unit_sizes = {12};
    raw->current = 10;
    ams.set_backend(std::move(mock));
    ams.sync_from_backend();

    // A micro tile's cell: 64px across.
    lv_obj_t* cell = lv_obj_create(test_screen());
    lv_obj_set_size(cell, 64, 60);
    lv_obj_set_style_pad_all(cell, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(cell, 0, LV_PART_MAIN);
    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(cell, 60);
    ui_ams_mini_status_set_width(w, 64);
    lv_obj_update_layout(test_screen());
    ui_ams_mini_status_refresh(w);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(test_screen());

    lv_obj_t* active = ams_mini_test::lane_bar_for_slot(w, 10);
    REQUIRE(active != nullptr);
    CHECK(ams_mini_test::shown_within(active, w));
    lv_obj_t* first = ams_mini_test::lane_bar_for_slot(w, 0);
    CHECK((first == nullptr || !ams_mini_test::shown_within(first, w)));
    lv_obj_t* overflow = UITest::find_by_name(w, "ams_overflow_label");
    REQUIRE(overflow != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(overflow));
    const size_t shown = ams_mini_test::shown_lane_bars(w, 12).size();
    REQUIRE(shown > 0);
    CHECK(std::string(lv_label_get_text(overflow)) == "+" + std::to_string(12 - shown));

    lv_obj_delete(cell);
    ams.clear_backends();
    ams.deinit_subjects();
}

// The widget syncs when it is created, so the frame that first shows it draws
// its lanes instead of the next frame repainting them in.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_mini: a widget created with AMS data has its lanes at once",
                 "[ui][ams_mini][sync]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<helix::AmsBackendMock>(2);
    auto* mock_ptr = mock.get();
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    ui_ams_mini_status_set_width(w, 260); // spool mode sizes from width_px, not layout

    CHECK(UITest::find_by_name(w, "spool_material_0") != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(w));

    lv_obj_delete(w);
    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}

namespace {
int s_mini_invalidations = 0;
void count_mini_invalidation(lv_event_t* /*e*/) {
    ++s_mini_invalidations;
}
} // namespace

// Every AmsState event re-syncs the widget; one that reads the same lanes must
// not rebuild and repaint it.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: a sync that reads nothing new repaints nothing",
                 "[ui][ams_mini][sync]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<helix::AmsBackendMock>(2);
    auto* mock_ptr = mock.get();
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();

    ui_ams_mini_status_init();
    lv_obj_t* w = ui_ams_mini_status_create(test_screen(), 100);
    lv_obj_set_width(w, 200); // bar mode, sized by layout
    lv_obj_update_layout(test_screen());
    helix::ui::UpdateQueue::instance().drain();
    lv_refr_now(nullptr);

    lv_display_t* disp = lv_obj_get_display(w);
    s_mini_invalidations = 0;
    lv_display_add_event_cb(disp, count_mini_invalidation, LV_EVENT_INVALIDATE_AREA, nullptr);
    ams.sync_from_backend(); // bumps slots_version with the same lanes
    helix::ui::UpdateQueue::instance().drain();
    lv_display_remove_event_cb_with_user_data(disp, count_mini_invalidation, nullptr);

    CHECK(s_mini_invalidations == 0);

    lv_obj_delete(w);
    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}

// Both create paths build the one ams_mini_status_frame: the same named parts,
// the same pressed feedback, and their own sizing (the C++ factory is content-tall
// around fixed-height bars, the XML widget fills its parent).
TEST_CASE_METHOD(LVGLUITestFixture, "ams_mini: both create paths share the frame",
                 "[ui][ams_mini]") {
    ui_ams_mini_status_init();
    lv_obj_t* host = lv_obj_create(test_screen());
    lv_obj_set_size(host, 200, 80);
    lv_obj_t* from_cpp = ui_ams_mini_status_create(host, 40);
    lv_obj_t* from_xml = static_cast<lv_obj_t*>(lv_xml_create(host, "ams_mini_status", nullptr));
    REQUIRE(from_cpp != nullptr);
    REQUIRE(from_xml != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    for (lv_obj_t* w : {from_cpp, from_xml}) {
        CHECK(ui_ams_mini_status_is_valid(w));
        CHECK(lv_obj_is_clickable(w));
        CHECK(UITest::find_by_name(w, "ams_bars_container") != nullptr);
        lv_obj_t* overflow = UITest::find_by_name(w, "ams_overflow_label");
        REQUIRE(overflow != nullptr);
        CHECK(lv_obj_check_type(overflow, &lv_label_class));
        CHECK(lv_obj_get_style_opa(w, LV_PART_MAIN) == LV_OPA_COVER);
        lv_obj_add_state(w, LV_STATE_PRESSED);
        CHECK(lv_obj_get_style_opa(w, LV_PART_MAIN) == LV_OPA_70);
        lv_obj_remove_state(w, LV_STATE_PRESSED);
    }
    CHECK(lv_obj_get_style_height(from_cpp, LV_PART_MAIN) == LV_SIZE_CONTENT);
    CHECK(lv_obj_get_style_height(UITest::find_by_name(from_cpp, "ams_bars_container"),
                                  LV_PART_MAIN) == 40);
    CHECK(lv_obj_get_style_height(from_xml, LV_PART_MAIN) == lv_pct(100));

    lv_obj_delete(host);
}

// ============================================================================
// The home Filament tile: its caption gives way to the spool view
// ============================================================================

namespace {
/// What the home Filament tile draws at one box.
struct AmsTileView {
    bool caption = false;
    bool spools = false;
    bool bars = false;
};

/// The Filament tile, built as the home grid builds it, over a mock rig of
/// @p lanes lanes.
class AmsTileRig {
  public:
    AmsTileRig(lv_obj_t* screen, int lanes) {
        auto& ams = helix::AmsState::instance();
        ams.init_subjects(true);
        auto mock = std::make_unique<helix::AmsBackendMock>(lanes);
        mock_ = mock.get();
        ams.set_backend(std::move(mock));
        mock_->start();
        ams.sync_from_backend();
        helix::init_widget_registrations();
        const auto* def = helix::find_widget_def("ams");
        REQUIRE(def != nullptr);
        harness_ = std::make_unique<helix::RegistryWidgetHarness>(screen, *def);
        REQUIRE(harness_->created());
        helix::ui::UpdateQueue::instance().drain();
    }
    ~AmsTileRig() {
        harness_.reset();
        helix::ui::UpdateQueue::instance().drain();
        mock_->stop();
        helix::AmsState::instance().clear_backends();
    }
    AmsTileRig(const AmsTileRig&) = delete;
    AmsTileRig& operator=(const AmsTileRig&) = delete;

    /// Give the tile a @p w x @p h cell, as the home grid does, and settle.
    AmsTileView at(int w, int h) {
        lv_obj_t* strip = harness_->child("ams_mini_status_widget");
        REQUIRE(strip != nullptr);
        harness_->resize(2, 1, w, h);
        ui_ams_mini_status_set_width(strip, w);
        // The verdict follows the strip's report through deferred observers,
        // and each new verdict lays the strip out again.
        for (int pass = 0; pass < 4; ++pass) {
            helix::ui::UpdateQueue::instance().drain();
            lv_obj_update_layout(harness_->root());
        }
        AmsTileView v;
        lv_obj_t* caption = harness_->child("home_tile_caption");
        REQUIRE(caption != nullptr);
        v.caption = !lv_obj_is_hidden(caption);
        lv_obj_t* spools = UITest::find_by_name(strip, "ams_spools_container");
        v.spools = spools && ams_mini_test::shown_within(spools, harness_->root());
        lv_obj_t* bars = UITest::find_by_name(strip, "ams_bars_container");
        v.bars = bars && ams_mini_test::shown_within(bars, harness_->root());
        return v;
    }

  private:
    helix::AmsBackendMock* mock_ = nullptr;
    std::unique_ptr<helix::RegistryWidgetHarness> harness_;
};
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams tile: the caption gives way where it would cost the spool view",
                 "[ui][ams_mini][ams_tile_caption]") {
    helix::test::ScopedWidgetLabelsShown labels;
    AmsTileRig rig(test_screen(), 8);
    const int wide = std::max(helix::widget_size::w_normal(), 250);

    // Short and wide: the caption's line would leave no row of spools.
    const AmsTileView short_wide = rig.at(wide, 110);
    CHECK(short_wide.spools);
    CHECK_FALSE(short_wide.bars);
    CHECK_FALSE(short_wide.caption);

    // Room for both: the spools draw over the caption.
    const AmsTileView tall_wide = rig.at(wide, 240);
    CHECK(tall_wide.spools);
    CHECK(tall_wide.caption);

    // Too narrow for spools at any height: the bars keep their caption.
    const AmsTileView narrow = rig.at(helix::widget_size::w_normal() - 20, 110);
    CHECK(narrow.bars);
    CHECK(narrow.caption);
}
