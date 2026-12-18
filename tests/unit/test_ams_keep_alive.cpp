// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_keep_alive.cpp
 * @brief The AMS panel stays built between opens, and drops only what it must.
 *
 * Building the panel is most of an open's cost on slow hardware, so a close keeps
 * the widget tree and frees only the path canvas buffer. A theme change, a slot
 * count change and a printer switch each still reach the cached tree. A board
 * below the good RAM tier gives the tree back on close instead.
 */

#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_filament_path_canvas.h"
#include "ui_nav_manager.h"
#include "ui_panel_ams.h"
#include "ui_panel_ams_overview.h"
#include "ui_side_band.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/draw_buf_alloc_spy.h"
#include "../test_helpers/memory_monitor_test_access.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/side_band_test_host.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "layout_manager.h"
#include "memory_monitor.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_spool_canvas_internal.h"
#include "theme_manager.h"

#include <algorithm>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

MemoryInfo good_tier_host() {
    MemoryInfo info;
    info.total_kb = 4 * 1024 * 1024;
    info.available_kb = 3 * 1024 * 1024;
    return info;
}

/// A 128 MB board with memory to spare: below the tier that keeps closed trees.
MemoryInfo small_board_host() {
    MemoryInfo info;
    info.total_kb = 128 * 1024;
    info.available_kb = 80 * 1024;
    return info;
}

/// NavigationManager seeded the way the app has it, animations off, an AFC mock
/// backend, and the AMS panel opened and closed the way a user does.
class AmsKeepAliveFixture : public LVGLUITestFixture {
  public:
    AmsKeepAliveFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        helix::ui::destroy_static_panels();

        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = lv_obj_create(test_screen());
        panels[static_cast<int>(PanelId::Controls)] = lv_obj_create(test_screen());
        NavigationManager::instance().set_panels(panels);

        AmsPanelTestAccess::set_memory_info_source(good_tier_host);
        backend_ = use_backend(4);
    }

    ~AmsKeepAliveFixture() override {
        helix::ui::destroy_static_panels();
        drain();
        AmsState::instance().set_backend(nullptr);
        AmsPanelTestAccess::set_memory_info_source(get_system_memory_info);
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    /// @p multi_unit splits the lanes into two Happy Hare units, the second of two lanes.
    AmsBackendMock* use_backend(int slots, bool multi_unit = false) {
        auto mock = std::make_unique<AmsBackendMock>(multi_unit ? slots + 2 : slots);
        mock->set_operation_delay(0);
        if (multi_unit) {
            mock->set_unit_layout({slots, 2});
        } else {
            mock->set_unit_model("Other", PathTopology::HUB);
        }
        REQUIRE(mock->start().success());
        auto* raw = mock.get();
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
        return raw;
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    void open() {
        navigate_to_ams_panel();
        drain();
        process_lvgl(50);
    }

    void close() {
        NavigationManager::instance().go_back();
        drain();
        process_lvgl(50);
    }

    lv_obj_t* panel_obj() const {
        AmsPanel* p = get_existing_ams_panel();
        return p ? p->get_panel() : nullptr;
    }

    lv_obj_t* path_canvas() const {
        lv_obj_t* root = panel_obj();
        return root ? lv_obj_find_by_name(root, "path_canvas") : nullptr;
    }

    lv_obj_t* first_slot() const {
        lv_obj_t* root = panel_obj();
        lv_obj_t* grid = root ? lv_obj_find_by_name(root, "slot_grid") : nullptr;
        return grid ? lv_obj_get_child(grid, 0) : nullptr;
    }

    AmsBackendMock* backend_ = nullptr;
    bool animations_were_enabled_ = true;
};

void flag_on_delete(lv_obj_t* obj, bool* flag) {
    lv_obj_add_event_cb(
        obj, [](lv_event_t* e) { *static_cast<bool*>(lv_event_get_user_data(e)) = true; },
        LV_EVENT_DELETE, flag);
}

} // namespace

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a second open reuses the built panel",
                 "[ams][keep_alive]") {
    open();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);
    lv_obj_t* slot = first_slot();
    REQUIRE(slot != nullptr);
    // Static: the slot's delete hook can fire in the fixture teardown, after the test frame is
    // gone.
    static bool slot_deleted;
    slot_deleted = false;
    flag_on_delete(slot, &slot_deleted);

    close();
    REQUIRE(helix::test::widget_in_tree(root));

    open();
    CHECK(panel_obj() == root);
    CHECK(helix::nav::is_showing(root));
    CHECK_FALSE(slot_deleted);
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: closing frees the path buffer and reopening allocates it once",
                 "[ams][keep_alive][canvas_buffer]") {
    BufAllocSpy spy;
    open();
    auto* data = ui::fpath::get_data(path_canvas());
    REQUIRE(data != nullptr);
    REQUIRE(data->layers.overlay_buf != nullptr);
    const size_t path_bytes = data->layers.overlay_buf->data_size;
    // The overlay push also snapshots the screen into a buffer of its own.
    auto path_allocations = [&] {
        return std::count(spy.sizes.begin(), spy.sizes.end(), path_bytes);
    };
    const auto before = path_allocations();

    close();
    CHECK(data->layers.overlay_buf == nullptr);

    open();
    REQUIRE(data->layers.overlay_buf != nullptr);
    CHECK(path_allocations() == before + 1);
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a theme change while closed shows new colours",
                 "[ams][keep_alive]") {
    open();
    auto* stale = ui::fpath::get_data(path_canvas());
    REQUIRE(stale != nullptr);
    close();

    // Colours the canvas loaded under a theme that is about to be replaced.
    stale->theme.color_idle = lv_color_hex(0x123456);
    theme_manager_notify_change();

    open();
    auto* data = ui::fpath::get_data(path_canvas());
    REQUIRE(data != nullptr);
    const bool dark = theme_manager_is_dark_mode();
    CHECK(lv_color_to_u32(data->theme.color_idle) ==
          lv_color_to_u32(
              theme_manager_get_color(dark ? "filament_idle_dark" : "filament_idle_light")));
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: a slot count change while closed rebuilds the slots once, on open",
                 "[ams][keep_alive]") {
    open();
    lv_obj_t* slot = first_slot();
    REQUIRE(slot != nullptr);
    // Static: the slot's delete hook can fire in the fixture teardown, after the test frame is
    // gone.
    static bool slot_deleted;
    slot_deleted = false;
    flag_on_delete(slot, &slot_deleted);
    close();

    use_backend(6);
    process_lvgl(100);
    CHECK_FALSE(slot_deleted);

    open();
    CHECK(slot_deleted);
    lv_obj_t* grid = lv_obj_find_by_name(panel_obj(), "slot_grid");
    REQUIRE(grid != nullptr);
    CHECK(lv_obj_get_child_count(grid) == 6);
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a printer switch still drops the cached panel",
                 "[ams][keep_alive]") {
    open();
    close();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);

    // The registry teardown is what a printer switch runs. It hands the widget
    // tree to its caller to free; what matters here is that the panel lets go.
    helix::ui::destroy_static_panels();
    CHECK(get_existing_ams_panel() == nullptr);
    CHECK(lv_obj_is_hidden(root));

    open();
    CHECK(panel_obj() != root);
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: a hot reload drops the closed panel and leaves an open one",
                 "[ams][keep_alive]") {
    open();
    AmsPanel* panel = get_existing_ams_panel();
    REQUIRE(panel != nullptr);
    lv_obj_t* root = panel_obj();

    // On screen: the reload leaves it alone.
    CHECK_FALSE(panel->rebuild());
    CHECK(panel_obj() == root);

    // Closed: the cached tree goes, and the next open builds from the new XML.
    close();
    CHECK(panel->rebuild());
    CHECK(panel_obj() == nullptr);
    process_lvgl(50);

    open();
    CHECK(panel_obj() != nullptr);
    CHECK(helix::nav::is_showing(panel_obj()));
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a navbar switch away deactivates and closes it",
                 "[ams][keep_alive]") {
    open();
    AmsPanel* panel = get_existing_ams_panel();
    REQUIRE(panel != nullptr);
    REQUIRE(panel->holds_poll_ref_);
    REQUIRE(AmsPanelTestAccess::is_open(*panel));
    lv_obj_t* canvas = path_canvas();
    ui_filament_path_canvas_set_error_segment(canvas, 3);
    REQUIRE(ui_filament_path_canvas_is_animating(canvas));

    NavigationManagerTestAccess::switch_to_panel(NavigationManager::instance(), PanelId::Controls);
    drain();
    process_lvgl(50);

    CHECK_FALSE(panel->holds_poll_ref_);
    CHECK_FALSE(AmsPanelTestAccess::is_open(*panel));
    CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a closed panel does not act on AMS state",
                 "[ams][keep_alive]") {
    open();
    AmsPanel* panel = get_existing_ams_panel();
    REQUIRE(panel != nullptr);
    auto* path = ui::fpath::get_data(path_canvas());
    REQUIRE(path != nullptr);
    close();

    // Its operation handlers and stall watchdog go with the sidebar.
    CHECK_FALSE(AmsPanelTestAccess::has_sidebar(*panel));

    SECTION("an AMS fault raises no AMS dialog over another screen") {
        backend_->simulate_error(AmsResult::FILAMENT_JAM);
        AmsState::instance().sync_from_backend();
        process_lvgl(100);
        CHECK_FALSE(panel->is_error_modal_visible());
    }

    SECTION("a tool change waits for the next open") {
        const int before = path->active_slot;
        const int target = before == 2 ? 1 : 2;
        REQUIRE(backend_->select_slot(target).success());
        AmsState::instance().sync_from_backend();
        process_lvgl(100);
        CHECK(path->active_slot == before);

        open();
        CHECK(path->active_slot == target);
        CHECK(AmsPanelTestAccess::has_sidebar(*panel));
    }
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsOverviewPanel: a closed overview does not refresh its cards",
                 "[ams][keep_alive]") {
    backend_ = use_backend(4, true);
    open();
    auto* overview = helix::lazy_global_if_exists<AmsOverviewPanel>();
    REQUIRE(overview != nullptr);
    close();
    const int refreshes = AmsPanelTestAccess::units_refreshes(*overview);

    lv_subject_t* version = AmsState::instance().get_slots_version_subject();
    lv_subject_set_int(version, lv_subject_get_int(version) + 1);
    process_lvgl(100);
    CHECK(AmsPanelTestAccess::units_refreshes(*overview) == refreshes);

    open();
    CHECK(AmsPanelTestAccess::units_refreshes(*overview) > refreshes);
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AMS: opening the other unit-count panel drops the hidden one",
                 "[ams][keep_alive]") {
    open();
    close();
    REQUIRE(panel_obj() != nullptr);

    backend_ = use_backend(4, true);
    open();
    CHECK(panel_obj() == nullptr);
    auto* overview = helix::lazy_global_if_exists<AmsOverviewPanel>();
    REQUIRE(overview != nullptr);
    CHECK(helix::nav::is_showing(overview->get_panel()));
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a small board drops the panel on close",
                 "[ams][keep_alive]") {
    AmsPanelTestAccess::set_memory_info_source(small_board_host);
    open();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);

    REQUIRE(helix::ui::spool_render_cache_bytes() > 0);

    close();
    CHECK(panel_obj() == nullptr);
    CHECK(helix::ui::spool_render_cache_bytes() == 0);

    // The next open builds it again.
    open();
    REQUIRE(panel_obj() != nullptr);
    CHECK(helix::nav::is_showing(panel_obj()));
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: a small board keeps the panel while an operation holds the system",
                 "[ams][keep_alive]") {
    AmsPanelTestAccess::set_memory_info_source(small_board_host);
    open();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);
    lv_subject_t* action = AmsState::instance().get_ams_action_subject();
    REQUIRE(action != nullptr);
    lv_subject_set_int(action, static_cast<int>(AmsAction::LOADING));

    close();
    CHECK(panel_obj() == root);
    lv_subject_set_int(action, static_cast<int>(AmsAction::IDLE));
}

TEST_CASE("ams_close_drops_trees: only an idle small board with no modal", "[ams][keep_alive]") {
    using helix::ui::ams_close_drops_trees;
    CHECK(ams_close_drops_trees(/*keep_trees*/ false, AmsAction::IDLE, /*modal_open*/ false));
    CHECK(ams_close_drops_trees(false, AmsAction::ERROR, false));
    CHECK_FALSE(ams_close_drops_trees(/*keep_trees*/ true, AmsAction::IDLE, false));
    CHECK_FALSE(ams_close_drops_trees(false, AmsAction::UNLOADING, false));
    CHECK_FALSE(ams_close_drops_trees(false, AmsAction::PAUSED, false));
    CHECK_FALSE(ams_close_drops_trees(false, AmsAction::IDLE, /*modal_open*/ true));
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsOverviewPanel: a small board drops the overview on close",
                 "[ams][keep_alive]") {
    AmsPanelTestAccess::set_memory_info_source(small_board_host);
    backend_ = use_backend(4, /*multi_unit*/ true);
    open();
    auto* overview = helix::lazy_global_if_exists<AmsOverviewPanel>();
    REQUIRE(overview != nullptr);
    REQUIRE(overview->get_panel() != nullptr);

    close();
    CHECK(overview->get_panel() == nullptr);
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AMS: critical memory pressure drops the hidden panel",
                 "[ams][keep_alive]") {
    open();
    close();
    REQUIRE(panel_obj() != nullptr);

    auto& monitor = MemoryMonitor::instance();
    MemoryMonitorTestAccess::fire_warning(monitor, MemoryPressureLevel::warning, "test",
                                          MemoryStats{}, MemoryInfo{}, 0);
    drain();
    CHECK(panel_obj() != nullptr);

    MemoryMonitorTestAccess::fire_warning(monitor, MemoryPressureLevel::critical, "test",
                                          MemoryStats{}, MemoryInfo{}, 0);
    drain();
    CHECK(panel_obj() == nullptr);
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AMS: critical memory pressure leaves an open panel",
                 "[ams][keep_alive]") {
    open();
    MemoryMonitorTestAccess::fire_warning(MemoryMonitor::instance(), MemoryPressureLevel::critical,
                                          "test", MemoryStats{}, MemoryInfo{}, 0);
    drain();
    CHECK(panel_obj() != nullptr);
    CHECK(helix::nav::is_showing(panel_obj()));
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AMS: critical memory pressure leaves the side band's tree",
                 "[ams][keep_alive][uw_side_band]") {
    // An overlay open registers the pressure responder.
    open();
    close();
    lv_subject_t* gate = lv_xml_get_subject(nullptr, "has_filament_system_or_multi_tool");
    REQUIRE(gate != nullptr);
    const int gate_before = lv_subject_get_int(gate);
    lv_subject_set_int(gate, 1);
    {
        helix::test::ScopedUltrawide ultrawide(1);
        helix::ui::SideBand band{helix::ui::SideBandContent::Ams,
                                 helix::ui::make_ams_side_band_guest(), "test_filament_side_band",
                                 "ams_in_side_band"};
        band.init_subjects();
        lv_obj_t* host = helix::test::make_side_band_host(test_screen());
        band.bind(host);
        band.on_host_activate();
        drain();
        lv_obj_t* tree = panel_obj();
        REQUIRE(tree != nullptr);
        REQUIRE(band.hosted() == tree);
        // The band owns it: no overlay registration a hot reload would rebuild.
        CHECK(NavigationManagerTestAccess::lifecycle_of(NavigationManager::instance(), tree) ==
              nullptr);

        MemoryMonitorTestAccess::fire_warning(MemoryMonitor::instance(),
                                              MemoryPressureLevel::critical, "test", MemoryStats{},
                                              MemoryInfo{}, 0);
        drain();
        CHECK(panel_obj() == tree);
        CHECK(lv_obj_get_parent(tree) == lv_obj_find_by_name(host, "side_band"));

        band.on_host_deactivate(DeactivateReason::NavigateAway);
        band.deinit_subjects();
    }
    lv_subject_set_int(gate, gate_before);
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: reopening keeps one operation stepper",
                 "[ams][keep_alive]") {
    auto steppers = [&] {
        lv_obj_t* box = lv_obj_find_by_name(panel_obj(), "progress_stepper_container");
        REQUIRE(box != nullptr);
        return lv_obj_get_child_count(box);
    };
    auto start_load = [&] {
        auto* sidebar = AmsPanelTestAccess::sidebar(*get_existing_ams_panel());
        REQUIRE(sidebar != nullptr);
        sidebar->start_operation(StepOperationType::LOAD_FRESH, 0);
        process_lvgl(30);
    };
    open();
    start_load();
    REQUIRE(steppers() == 1);
    for (int i = 0; i < 2; ++i) {
        close();
        open();
        start_load();
        CHECK(steppers() == 1);
    }
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AmsPanel: a stale close callback re-arms the next close",
                 "[ams][keep_alive]") {
    open();
    AmsPanel* panel = get_existing_ams_panel();
    REQUIRE(panel != nullptr);

    // A close callback from a slide-out that a reopen overtook: it is consumed
    // when it runs, and runs while the panel is showing again.
    helix::nav::clear_on_close(panel_obj());
    AmsPanel::run_close();
    REQUIRE(AmsPanelTestAccess::is_open(*panel));

    close();
    CHECK_FALSE(AmsPanelTestAccess::is_open(*panel));
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: on a small board a re-armed close still drops the panel",
                 "[ams][keep_alive]") {
    AmsPanelTestAccess::set_memory_info_source(small_board_host);
    open();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);

    // A stale close callback runs while the panel shows: the tree stays, and the
    // close it re-arms is the one that releases it.
    helix::nav::clear_on_close(root);
    AmsPanel::run_close();
    REQUIRE(panel_obj() == root);

    close();
    CHECK(panel_obj() == nullptr);
}

TEST_CASE_METHOD(AmsKeepAliveFixture, "AMS: a drop whose drain runs a queued open keeps the tree",
                 "[ams][keep_alive]") {
    open();
    close();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);
    REQUIRE_FALSE(helix::nav::is_showing(root));

    // The open is queued behind nothing and runs inside the drop's drain.
    helix::ui::queue_update("test::reopen", []() { navigate_to_ams_panel(); });
    helix::ui::drop_hidden_ams_panel_ui();
    drain();
    process_lvgl(50);

    CHECK(panel_obj() == root);
    CHECK(helix::nav::is_showing(root));
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: a hot-reload rebuild whose drain runs a queued open keeps the tree",
                 "[ams][keep_alive]") {
    open();
    close();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);
    AmsPanel* panel = get_existing_ams_panel();
    REQUIRE(panel != nullptr);

    helix::ui::queue_update("test::reopen", []() { navigate_to_ams_panel(); });
    CHECK_FALSE(panel->rebuild());
    drain();
    process_lvgl(50);

    CHECK(panel_obj() == root);
    CHECK(helix::nav::is_showing(root));
}

TEST_CASE_METHOD(
    AmsKeepAliveFixture,
    "AmsOverviewPanel: a hot-reload rebuild whose drain runs a queued open keeps the tree",
    "[ams][keep_alive]") {
    backend_ = use_backend(4, /*multi_unit*/ true);
    open();
    close();
    auto* overview = helix::lazy_global_if_exists<AmsOverviewPanel>();
    REQUIRE(overview != nullptr);
    lv_obj_t* root = overview->get_panel();
    REQUIRE(root != nullptr);

    helix::ui::queue_update("test::reopen", []() { navigate_to_ams_panel(); });
    CHECK_FALSE(overview->rebuild());
    drain();
    process_lvgl(50);

    CHECK(overview->get_panel() == root);
    CHECK(helix::nav::is_showing(root));
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AMS: a release keeps the tree when its drain starts an operation",
                 "[ams][keep_alive]") {
    open();
    close();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);
    AmsPanelTestAccess::set_memory_info_source(small_board_host);
    lv_subject_t* action = AmsState::instance().get_ams_action_subject();
    REQUIRE(action != nullptr);

    helix::ui::queue_update("test::start_load", [action]() {
        lv_subject_set_int(action, static_cast<int>(AmsAction::LOADING));
    });
    helix::ui::release_closed_ams_trees();
    CHECK(panel_obj() == root);
    lv_subject_set_int(action, static_cast<int>(AmsAction::IDLE));
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AMS: on an ultrawide small board a close releases the tree a waiting band "
                 "would rebuild, panel switch or not",
                 "[ams][keep_alive][uw_side_band]") {
    AmsPanelTestAccess::set_memory_info_source(small_board_host);
    lv_subject_t* gate = lv_xml_get_subject(nullptr, "has_filament_system_or_multi_tool");
    REQUIRE(gate != nullptr);
    const int gate_before = lv_subject_get_int(gate);
    lv_subject_set_int(gate, 1);
    {
        helix::test::ScopedUltrawide ultrawide(1);
        helix::ui::SideBand band{helix::ui::SideBandContent::Ams,
                                 helix::ui::make_ams_side_band_guest(), "test_filament_side_band",
                                 "ams_in_side_band"};
        band.init_subjects();
        lv_obj_t* host = helix::test::make_side_band_host(test_screen());
        band.bind(host);

        // The overlay opens while the band's host is away, then the host comes
        // back and the band waits for the tree.
        open();
        lv_obj_t* root = panel_obj();
        REQUIRE(root != nullptr);
        REQUIRE(helix::nav::is_in_stack(root));
        band.on_host_activate();
        drain();
        REQUIRE(band.hosted() == nullptr);

        static bool root_deleted;
        root_deleted = false;
        flag_on_delete(root, &root_deleted);

        SECTION("the user switches panels before the band's refresh") {
            NavigationManager::instance().go_back();
            drain();
            band.on_host_deactivate(DeactivateReason::NavigateAway);
            helix::ui::UpdateQueue::instance().drain_until_empty();
            process_lvgl(50);

            CHECK(root_deleted);
            CHECK(panel_obj() == nullptr);
            CHECK(band.hosted() == nullptr);
        }

        SECTION("the band's host stays and builds its own tree") {
            static int root_deletes;
            root_deletes = 0;
            lv_obj_add_event_cb(
                root, [](lv_event_t*) { ++root_deletes; }, LV_EVENT_DELETE, nullptr);

            // The release's teardown drains the queue, which runs the band's
            // refresh: attach destroys the cached tree and builds its own inside
            // that drain, and the release must then delete nothing.
            NavigationManager::instance().go_back();
            helix::ui::UpdateQueue::instance().drain_until_empty();
            process_lvgl(50);

            CHECK(root_deletes == 1);
            lv_obj_t* hosted = band.hosted();
            REQUIRE(hosted != nullptr);
            CHECK(hosted != root);
            CHECK(helix::test::widget_in_tree(hosted));
            CHECK(panel_obj() == hosted);
            band.on_host_deactivate(DeactivateReason::NavigateAway);
        }
        band.deinit_subjects();
    }
    lv_subject_set_int(gate, gate_before);
}

TEST_CASE_METHOD(AmsKeepAliveFixture,
                 "AmsPanel: a rotation while it is open drops its tree once it closes",
                 "[ams][keep_alive][runtime-rotation]") {
    open();
    lv_obj_t* root = panel_obj();
    REQUIRE(root != nullptr);
    bool deleted = false;
    flag_on_delete(root, &deleted);

    // rebuild() keeps a tree that is on screen, so the rebuild waits for the close.
    NavigationManager::instance().rebuild_for_layout_change(helix::LayoutChange::Rotation);
    process_lvgl(50);
    CHECK(panel_obj() == root);
    CHECK_FALSE(deleted);

    close();
    process_lvgl(600);
    drain();
    CHECK(deleted);
    CHECK(panel_obj() == nullptr);

    open();
    CHECK(panel_obj() != nullptr);
    CHECK(helix::nav::is_showing(panel_obj()));
}
