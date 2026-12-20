// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_fixtures.h"
#include "../test_helpers/panel_widget_manager_test_access.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_xml_component_stub.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "misc/lv_timer_private.h"
#include "moonraker_client.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "scope_exit.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {} // namespace

TEST_CASE("PanelWidget: supports_reuse defaults to true", "[panel_widget]") {
    struct TestWidget : PanelWidget {
        TestWidget() : PanelWidget("test") {}
        void attach(lv_obj_t*, lv_obj_t*) override {}
        void detach() override {}
    };
    TestWidget w;
    REQUIRE(w.supports_reuse() == true);
}

TEST_CASE("PanelWidgetManager singleton access", "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();
    auto& mgr2 = PanelWidgetManager::instance();
    REQUIRE(&mgr == &mgr2);
}

TEST_CASE("PanelWidgetManager shared resources", "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();
    mgr.clear_shared_resources();

    SECTION("returns nullptr for unregistered type") {
        REQUIRE(mgr.shared_resource<int>() == nullptr);
    }

    SECTION("register and retrieve") {
        auto val = std::make_shared<int>(42);
        mgr.register_shared_resource<int>(val);
        REQUIRE(mgr.shared_resource<int>() != nullptr);
        REQUIRE(*mgr.shared_resource<int>() == 42);
    }

    SECTION("clear removes all resources") {
        auto val = std::make_shared<int>(99);
        mgr.register_shared_resource<int>(val);
        mgr.clear_shared_resources();
        REQUIRE(mgr.shared_resource<int>() == nullptr);
    }

    SECTION("multiple types coexist") {
        auto i = std::make_shared<int>(10);
        auto s = std::make_shared<std::string>("hello");
        mgr.register_shared_resource<int>(i);
        mgr.register_shared_resource<std::string>(s);
        REQUIRE(*mgr.shared_resource<int>() == 10);
        REQUIRE(*mgr.shared_resource<std::string>() == "hello");
        mgr.clear_shared_resources();
    }
}

TEST_CASE("PanelWidgetManager config change callbacks", "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();

    SECTION("callback is invoked on notify") {
        bool called = false;
        mgr.register_rebuild_callback("test_panel", [&called]() { called = true; });
        mgr.notify_config_changed("test_panel");
        REQUIRE(called);
        mgr.unregister_rebuild_callback("test_panel");
    }

    SECTION("notify for nonexistent panel does not crash") {
        mgr.notify_config_changed("nonexistent");
    }

    SECTION("unregister removes callback") {
        int count = 0;
        mgr.register_rebuild_callback("counting", [&count]() { count++; });
        mgr.notify_config_changed("counting");
        REQUIRE(count == 1);
        mgr.unregister_rebuild_callback("counting");
        mgr.notify_config_changed("counting");
        REQUIRE(count == 1);
    }
}

TEST_CASE("PanelWidgetManager populate with null container", "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();
    auto widgets = mgr.populate_widgets("home", nullptr);
    REQUIRE(widgets.empty());
}

TEST_CASE("Widget factories are self-registered", "[panel_widget][self_registration]") {
    lv_init_safe(); // Widget registration requires LVGL for XML event callbacks
    helix::init_widget_registrations();

    const char* expected[] = {"temperature", "temp_stack", "led",      "power_device",
                              "network",     "thermistor", "fan_stack"};
    for (const auto* id : expected) {
        INFO("Checking widget factory: " << id);
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        REQUIRE(def->factory != nullptr);
    }
}

TEST_CASE("PanelWidgetManager raw pointer shared resources", "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();
    mgr.clear_shared_resources();

    int stack_val = 77;
    mgr.register_shared_resource<int>(&stack_val);
    REQUIRE(mgr.shared_resource<int>() != nullptr);
    REQUIRE(*mgr.shared_resource<int>() == 77);
    mgr.clear_shared_resources();
}

// Regression test for two AD5X debug bundles (v0.99.49):
// SIGBUS in unsubscribe_on_delete_cb -> lv_obj_remove_event_cb_with_user_data
// during early startup, after a burst of 8 hardware-gate subjects fired in
// ~150 ms. Each firing triggered populate_page synchronously in the same
// UpdateQueue tick; the resulting backlog of N×children async deletes
// corrupted LVGL's event list (L081 family).
//
// Fix: setup_gate_observers now coalesces multiple firings within a tick
// into a single async-deferred rebuild via lv_async_call. This test
// verifies the coalescing invariant: regardless of how many gate observers
// fire in one drain, rebuild_cb runs at most once.
TEST_CASE("PanelWidgetManager coalesces multiple gate firings into one rebuild",
          "[panel_widget][manager][regression][L081]") {
    lv_init_safe();
    helix::init_widget_registrations();

    auto& mgr = PanelWidgetManager::instance();

    // Register klippy_state (always observed by setup_gate_observers) plus
    // the hardware_gate_subject for every registered widget def. Any subject
    // that doesn't already exist gets created here so the observer chain has
    // something to attach to. nullptr scope = global.
    helix::test::xml_stand_in("klippy_state", 0);

    // Static so registrations persist across SECTION re-entries; otherwise the
    // second SECTION sees the global registrations from the first but its
    // local vector is empty and we can't iterate to set values. Never destroyed:
    // the subjects it owns stay registered in the global XML scope for the rest
    // of the process.
    static auto& all_gate_subjs = *new std::vector<std::pair<std::string, lv_subject_t*>>([]() {
        std::vector<std::pair<std::string, lv_subject_t*>> out;
        for (const auto& def : helix::get_all_widget_defs()) {
            if (!def.hardware_gate_subject)
                continue;
            const char* name = def.hardware_gate_subject;
            // De-dup
            bool dup = false;
            for (const auto& kv : out) {
                if (kv.first == name) {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;
            if (auto* existing = lv_xml_get_subject(nullptr, name)) {
                out.emplace_back(name, existing);
            } else {
                auto* subj = new helix::Subject;
                subj->init_int(0);
                lv_xml_register_subject(nullptr, name, subj->get());
                out.emplace_back(name, subj->get());
            }
        }
        return out;
    }());
    REQUIRE(all_gate_subjs.size() >= 2); // need at least 2 to test coalescing

    // A gate subject a real owner registered (perf_available, ams_slot_count)
    // outlives this case, so each one written here goes back to the value it
    // had, after the observers come off, even when an assertion fails.
    struct GateValuesRestore {
        std::vector<std::pair<lv_subject_t*, int32_t>> saved;
        ~GateValuesRestore() {
            PanelWidgetManager::instance().clear_gate_observers("test_panel");
            for (const auto& [subj, value] : saved)
                lv_subject_set_int(subj, value);
            // The owners' own observers queue on these writes.
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    } restore;
    if (auto* ks = lv_xml_get_subject(nullptr, "klippy_state"))
        restore.saved.emplace_back(ks, lv_subject_get_int(ks));
    for (const auto& [name, subj] : all_gate_subjs)
        restore.saved.emplace_back(subj, lv_subject_get_int(subj));

    int rebuild_count = 0;
    mgr.setup_gate_observers("test_panel", [&rebuild_count]() { ++rebuild_count; });

    auto& q = helix::ui::UpdateQueue::instance();

    SECTION("burst of N firings produces 1 rebuild") {
        // Set every gate subject to a new value. Each set fires the observer's
        // queue_update; combined with the immediate-fire from registration,
        // we get 2N callbacks queued. Without coalescing, each would fire its
        // own rebuild_cb — causing the L081 backlog corruption seen on AD5X.
        if (auto* ks = lv_xml_get_subject(nullptr, "klippy_state"))
            lv_subject_set_int(ks, 1);
        for (auto& [name, subj] : all_gate_subjs) {
            lv_subject_set_int(subj, 1);
        }

        // Drain the UpdateQueue — delivers all observer callbacks.
        // Each callback either schedules a new lv_async_call (the first one
        // in the tick) or coalesces (the rest).
        q.drain();

        // No rebuild has run yet — it's queued via lv_async_call.
        REQUIRE(rebuild_count == 0);

        // Run LVGL's async list. Should fire exactly one rebuild.
        process_async_timers();
        REQUIRE(rebuild_count == 1);
    }

    SECTION("late-arriving gate after rebuild starts queues another rebuild") {
        // First burst → 1 rebuild
        if (auto* ks = lv_xml_get_subject(nullptr, "klippy_state"))
            lv_subject_set_int(ks, 1);
        for (auto& [name, subj] : all_gate_subjs) {
            lv_subject_set_int(subj, 1);
        }
        q.drain();
        process_async_timers();
        REQUIRE(rebuild_count == 1);

        // Second burst (different values) after first rebuild completed →
        // pending flag was cleared, so this queues another rebuild.
        for (auto& [name, subj] : all_gate_subjs) {
            lv_subject_set_int(subj, 2);
        }
        q.drain();
        process_async_timers();
        REQUIRE(rebuild_count == 2);
    }
}

namespace {

// Spy PanelWidget used by the grid-build-race regression test. Records the
// layout that the page container had at the moment its attach() ran, so the
// test can assert children are created BEFORE the container becomes a grid.
struct GridSpyWidget : helix::PanelWidget {
    GridSpyWidget() : PanelWidget("clock") {}
    static int s_layout_at_attach; // lv_obj_get_style_layout of parent at attach
    static int s_attach_count;
    static lv_obj_t* s_attached_widget;
    static void* s_user_data_at_attach;

    void attach(lv_obj_t* widget_obj, lv_obj_t* /*parent_screen*/) override {
        s_attached_widget = widget_obj;
        s_user_data_at_attach = lv_obj_get_user_data(widget_obj);
        ++s_attach_count;
        lv_obj_t* parent = widget_obj ? lv_obj_get_parent(widget_obj) : nullptr;
        s_layout_at_attach =
            parent ? static_cast<int>(lv_obj_get_style_layout(parent, LV_PART_MAIN)) : -1;
    }
    void detach() override {}
    // Use a private, dependency-free inline XML component so we exercise the
    // real lv_xml_create() + attach() path without pulling in the clock's
    // subjects/bindings.
    std::string get_component_name() const override {
        return "test_grid_spy_widget";
    }
};

int GridSpyWidget::s_layout_at_attach = -2;
int GridSpyWidget::s_attach_count = 0;
lv_obj_t* GridSpyWidget::s_attached_widget = nullptr;
void* GridSpyWidget::s_user_data_at_attach = nullptr;

} // namespace

// Regression test for #983: SIGSEGV in LVGL grid_update() while
// PanelWidgetManager::populate_widgets() builds the home grid. The crash
// happened because the page container had LV_LAYOUT_GRID activated BEFORE its
// children (card backgrounds + widgets) were created; a widget whose attach()
// synchronously triggered lv_obj_update_layout (e.g. PrintStatusWidget ->
// lv_image_set_src -> update_align, see print_status_widget.cpp:331) cascaded a
// grid_update on a half-built grid. The manager defers grid-layout activation until
// all children exist, then runs one clean layout pass.
//
// Invariant captured here: at the moment any widget's attach() runs, the
// container's layout is NOT yet LV_LAYOUT_GRID; after populate_widgets()
// returns, the container's layout IS LV_LAYOUT_GRID and the child exists.
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager activates grid layout after children are built",
                 "[panel_widget][manager][regression]") {
    helix::init_widget_registrations();

    // Register a minimal, dependency-free XML component for the spy widget so
    // lv_xml_create() succeeds without needing the real widget's subjects.
    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    // Override the 'clock' factory with our spy factory. 'clock' is a plain
    // non-gated widget; restored at the end of the test.
    const auto* clock_def = helix::find_widget_def("clock");
    REQUIRE(clock_def != nullptr);
    WidgetFactory original_clock_factory = clock_def->factory;
    helix::register_widget_factory("clock", [](const std::string&) -> std::unique_ptr<PanelWidget> {
        return std::make_unique<GridSpyWidget>();
    });

    GridSpyWidget::s_layout_at_attach = -2;
    GridSpyWidget::s_attach_count = 0;
    GridSpyWidget::s_attached_widget = nullptr;

    const std::string panel_id = "test_grid_race";

    // Write a 2-page config: page 0 is empty, page 1 (a secondary page, which
    // does NOT get registry-default widgets appended) holds exactly one
    // enabled spy widget with an explicit 1x1 grid position. Driving
    // populate_widgets on page 1 isolates the build to our spy widget.
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);

    // Force a reload + clear any cached active config / grid descriptors so the
    // populate path does a full rebuild.
    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    // A real on-screen container with a definite size so cell math is sane.
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 300);
    process_lvgl(10);

    REQUIRE(lv_obj_get_style_layout(container, LV_PART_MAIN) != LV_LAYOUT_GRID);

    auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);

    // The spy widget's attach() must have run, and observed a non-grid layout.
    REQUIRE(GridSpyWidget::s_attach_count == 1);
    INFO("layout at attach (LV_LAYOUT_GRID=" << static_cast<int>(LV_LAYOUT_GRID)
                                             << ") was: " << GridSpyWidget::s_layout_at_attach);
    REQUIRE(GridSpyWidget::s_layout_at_attach != static_cast<int>(LV_LAYOUT_GRID));

    // After populate_widgets returns the grid IS active and the child exists.
    REQUIRE(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_GRID);
    REQUIRE(lv_obj_get_child_count(container) > 0);
    REQUIRE(GridSpyWidget::s_attached_widget != nullptr);
    // The attached widget is parented into the page container.
    REQUIRE(lv_obj_get_parent(GridSpyWidget::s_attached_widget) == container);
    // The manager binds the tile root before attach(); the widget never sets it.
    REQUIRE(GridSpyWidget::s_user_data_at_attach == widgets.front().get());

    // Restore global registry state for subsequent tests.
    helix::register_widget_factory("clock", original_clock_factory);
    mgr.clear_panel_config(panel_id);
}

namespace {

// Spy PanelWidget for the grid *rebuild* race (#983). Unlike
// GridSpyWidget it actively FORCES a synchronous layout from inside attach() —
// exactly what PrintStatusWidget does (resize_and_publish -> lv_obj_update_layout,
// ui_progress_arc.cpp). On a rebuild the page container is reused and is still in
// LV_LAYOUT_GRID from the previous pass, its grid style pointing at the old
// dsc.col_dsc buffer; populate_widgets() move-reassigns that vector (freeing the
// buffer) before reinstalling a fresh descriptor at the end. If the grid is still
// active when this forced layout runs, grid_update -> count_tracks walks the freed
// descriptor off the heap end -> SIGSEGV. The manager deactivates the grid
// (LV_LAYOUT_NONE) at the start of every (re)build so the container is not a live
// grid while children attach.
struct GridRebuildSpyWidget : helix::PanelWidget {
    GridRebuildSpyWidget() : PanelWidget("clock") {}
    static int s_layout_at_last_attach; // container layout when the most recent attach() ran
    static int s_attach_count;

    void attach(lv_obj_t* widget_obj, lv_obj_t* /*parent_screen*/) override {
        ++s_attach_count;
        lv_obj_t* parent = widget_obj ? lv_obj_get_parent(widget_obj) : nullptr;
        s_layout_at_last_attach =
            parent ? static_cast<int>(lv_obj_get_style_layout(parent, LV_PART_MAIN)) : -1;
        // Force the synchronous layout that would crash on a stale grid. The
        // parent is LV_LAYOUT_NONE here, so this is a harmless no-op walk.
        if (parent)
            lv_obj_update_layout(parent);
    }
    void detach() override {}
    std::string get_component_name() const override {
        return "test_grid_rebuild_spy_widget";
    }
};

int GridRebuildSpyWidget::s_layout_at_last_attach = -2;
int GridRebuildSpyWidget::s_attach_count = 0;

} // namespace

// #983 rebuild path: SIGSEGV in grid_update -> count_tracks while REPOPULATING
// the home grid. Activating the grid last covers only the first build. On a
// rebuild the reused container enters populate_widgets already in
// LV_LAYOUT_GRID holding the previous build's descriptor pointer, which the
// move-assignment `dsc.col_dsc = make_col_dsc(...)` then frees. A child whose
// attach() forces a layout walks the freed descriptor and crashes.
//
// Invariant: on the SECOND populate_widgets (rebuild) of the same container, the
// container's layout is NOT LV_LAYOUT_GRID at the moment a child attaches, and
// the process survives the attach-forced layout.
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager deactivates grid before rebuilding a reused container",
                 "[panel_widget][manager][regression]") {
    helix::init_widget_registrations();

    lv_xml_register_component_from_data(
        "test_grid_rebuild_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    const auto* clock_def = helix::find_widget_def("clock");
    REQUIRE(clock_def != nullptr);
    WidgetFactory original_clock_factory = clock_def->factory;
    helix::register_widget_factory("clock", [](const std::string&) -> std::unique_ptr<PanelWidget> {
        return std::make_unique<GridRebuildSpyWidget>();
    });

    const std::string panel_id = "test_grid_rebuild_race";

    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);

    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    // One reused container — the crux of the rebuild race.
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 300);
    process_lvgl(10);

    // First build: leaves the container in LV_LAYOUT_GRID with a live descriptor.
    auto widgets1 = mgr.populate_widgets(panel_id, container, /*page_index=*/1);
    REQUIRE(GridRebuildSpyWidget::s_attach_count == 1);
    REQUIRE(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_GRID);

    // Second build (rebuild) of the SAME container. clear_panel_config() is the
    // production grid-edit rebuild sequence (GridEditMode): it erases this panel's
    // active_configs_ (so populate_widgets does a full rebuild instead of taking
    // the "widget list unchanged" early-out) AND erases grid_descriptors_, which
    // *frees the descriptor buffer the reused container's grid style still points
    // at* — exactly the dangling pointer count_tracks would walk off.
    GridRebuildSpyWidget::s_layout_at_last_attach = -2;
    widgets1.clear(); // release the first build's widget instances
    mgr.clear_panel_config(panel_id);
    auto widgets2 = mgr.populate_widgets(panel_id, container, /*page_index=*/1);

    REQUIRE(GridRebuildSpyWidget::s_attach_count == 2);
    INFO("container layout at rebuild attach (LV_LAYOUT_GRID="
         << static_cast<int>(LV_LAYOUT_GRID)
         << ") was: " << GridRebuildSpyWidget::s_layout_at_last_attach);
    REQUIRE(GridRebuildSpyWidget::s_layout_at_last_attach != static_cast<int>(LV_LAYOUT_GRID));

    // After the rebuild the grid is active again with a fresh descriptor.
    REQUIRE(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_GRID);
    REQUIRE(lv_obj_get_child_count(container) > 0);

    helix::register_widget_factory("clock", original_clock_factory);
    mgr.clear_panel_config(panel_id);
}

namespace {

// Spy PanelWidget whose set_config() throws — models a widget with a malformed
// persisted config (e.g. a temp_graph entry that hits a JSON type_error). Used
// by the collection-loop guard regression test below.
struct ThrowingConfigWidget : helix::PanelWidget {
    ThrowingConfigWidget() : PanelWidget("clock") {}
    void set_config(const nlohmann::json&) override {
        throw std::runtime_error("simulated malformed widget config");
    }
    void attach(lv_obj_t*, lv_obj_t*) override {}
    void detach() override {}
    std::string get_component_name() const override {
        return "test_grid_spy_widget";
    }
};

} // namespace

// A widget whose factory/set_config throws during the populate_widgets
// COLLECTION loop must not let the exception escape the Home Panel dashboard
// rebuild -> std::terminate -> SIGABRT, taking every OTHER widget on the page down
// with it. The collection loop guards each iteration: a throwing widget is
// logged and skipped, and well-formed siblings on the same page still build.
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager skips a widget whose config throws and keeps the rest",
                 "[panel_widget][manager][regression][crash-safety]") {
    helix::init_widget_registrations();

    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    // Route "clock" -> a widget that throws in set_config (the bad entry), and
    // "shutdown" -> a well-formed spy widget (must still attach).
    const auto* clock_def = helix::find_widget_def("clock");
    const auto* shutdown_def = helix::find_widget_def("shutdown");
    REQUIRE(clock_def != nullptr);
    REQUIRE(shutdown_def != nullptr);
    WidgetFactory orig_clock = clock_def->factory;
    WidgetFactory orig_shutdown = shutdown_def->factory;
    helix::register_widget_factory("clock", [](const std::string&) -> std::unique_ptr<PanelWidget> {
        return std::make_unique<ThrowingConfigWidget>();
    });
    helix::register_widget_factory("shutdown",
                                   [](const std::string&) -> std::unique_ptr<PanelWidget> {
                                       return std::make_unique<GridSpyWidget>();
                                   });

    GridSpyWidget::s_attach_count = 0;
    GridSpyWidget::s_attached_widget = nullptr;

    // A populate while Klipper is not READY does not persist its layout, so keep
    // it READY for tests that assert on what reached disk.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_connection_state"),
                       static_cast<int>(ConnectionState::CONNECTED));
    lv_subject_set_int(lv_xml_get_subject(nullptr, "klippy_state"),
                       static_cast<int>(KlippyState::READY));

    const std::string panel_id = "test_throwing_widget";

    // Page 1 (secondary page, no registry-default append): the throwing "clock"
    // at 0,0 and the well-formed "shutdown" at 1,0.
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}},
                                      {{"id", "shutdown"},
                                       {"enabled", true},
                                       {"col", 1},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);

    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 300);
    process_lvgl(10);

    // The throwing widget must NOT bring the rebuild down — populate returns.
    std::vector<std::unique_ptr<PanelWidget>> widgets;
    REQUIRE_NOTHROW(widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1));

    // The well-formed sibling still attached exactly once; the throwing one was
    // skipped (only one PanelWidget instance survives in the result).
    REQUIRE(GridSpyWidget::s_attach_count == 1);
    REQUIRE(GridSpyWidget::s_attached_widget != nullptr);
    REQUIRE(widgets.size() == 1);

    helix::register_widget_factory("clock", orig_clock);
    helix::register_widget_factory("shutdown", orig_shutdown);
    mgr.clear_panel_config(panel_id);
}

// Per-printer config cache invalidation on printer switch (#804 regression)
//
// PanelWidgetConfig instances are cached process-wide inside PanelWidgetManager
// and only reload from disk when marked dirty. Switching the active printer
// changes Config::df() (the /printers/<id>/ prefix the config reads from), so
// the manager must invalidate every cached panel via clear_all_panel_configs()
// — otherwise it keeps serving the previous printer's layout.
TEST_CASE_METHOD(HelixTestFixture,
                 "PanelWidgetManager: clear_all_panel_configs reloads after printer switch",
                 "[panel_widget][manager]") {
    auto* cfg = Config::get_instance();

    auto& mgr = PanelWidgetManager::instance();

    // Build two printers whose "home" panel enables a DIFFERENT, non-default
    // widget. "network" and "shutdown" both default to disabled in the registry,
    // so the registry-default append path can't muddy these assertions.
    auto make_home_layout = [](const char* enabled_id) {
        nlohmann::json widgets = nlohmann::json::array();
        widgets.push_back({{"id", enabled_id}, {"enabled", true}});
        nlohmann::json page = {{"id", "main"}, {"widgets", std::move(widgets)}};
        nlohmann::json root;
        root["pages"] = nlohmann::json::array({std::move(page)});
        root["main_page_index"] = 0;
        root["next_page_id"] = 1;
        return root;
    };

    cfg->add_printer("printer-A", nlohmann::json::object());
    cfg->add_printer("printer-B", nlohmann::json::object());
    cfg->set<nlohmann::json>("/printers/printer-A/panel_widgets/home", make_home_layout("network"));
    cfg->set<nlohmann::json>("/printers/printer-B/panel_widgets/home",
                             make_home_layout("shutdown"));

    // Active printer = A -> home reflects A's layout.
    REQUIRE(cfg->set_active_printer("printer-A"));
    {
        auto& wc = mgr.get_widget_config("home");
        REQUIRE(wc.is_enabled("network"));
        REQUIRE_FALSE(wc.is_enabled("shutdown"));
    }

    // Simulate PrinterSession::switch_printer(): change the active printer, then
    // invalidate every cached panel config so the next access re-reads df().
    REQUIRE(cfg->set_active_printer("printer-B"));
    mgr.clear_all_panel_configs();

    // Active printer = B -> home must now reflect B's layout, not the stale A cache.
    {
        auto& wc = mgr.get_widget_config("home");
        REQUIRE(wc.is_enabled("shutdown"));
        REQUIRE_FALSE(wc.is_enabled("network"));
    }

    // Services below the UI (camera_frame, telemetry) read the same cache: one
    // config per panel, so they see B's layout too.
    {
        auto& wc = helix::cached_panel_widget_config("home");
        REQUIRE(&wc == &mgr.get_widget_config("home"));
        REQUIRE(wc.is_enabled("shutdown"));
    }

    // Clean up so the cached "home" config doesn't leak the temp printers into
    // later tests sharing the process-wide cache.
    mgr.clear_all_panel_configs();
}

// Klipper-not-READY layout clobber (raza616 report): the home/tile layout
// reverts to a previous arrangement after ANY reset — power cycle, Klipper
// restart, or FIRMWARE_RESTART.
//
// Root cause: while Klipper is not READY (but connected), populate_widgets()
// injects a *temporary* `firmware_restart` widget that occupies a grid cell
// (panel_widget_manager.cpp ~line 186), then runs its auto-placement pass and
// PERSISTS the computed positions to disk (~line 444:
// `if (any_written) widget_config.save()`). The placement computed while the
// temporary widget is consuming grid space is NOT the user's intended layout,
// yet it gets frozen to disk. On the next READY populate (or next boot) the
// user sees a different, "previous" layout — exactly the reported symptom, and
// it recurs on every reset because the gate observer rebuilds on each
// klippy_state transition.
//
// Invariant: a populate that runs while klippy_state != READY must NOT mutate
// the persisted panel_widgets layout on disk. Persistence of auto-placed
// positions must wait until Klipper is READY (no firmware_restart injected).
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager does not persist layout while Klipper is not READY",
                 "[panel_widget][manager][regression]") {
    helix::init_widget_registrations();

    // Dependency-free component for the spy widgets, plus a trivial stand-in for
    // the injected firmware_restart widget so the build path stays quiet.
    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    helix::test::ScopedXmlComponentStub firmware_restart_stub("panel_widget_firmware_restart");

    // Route the two widgets we use through the dependency-free spy factory.
    auto override_factory = [](const char* id) -> WidgetFactory {
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        WidgetFactory original = def->factory;
        helix::register_widget_factory(id, [](const std::string&) -> std::unique_ptr<PanelWidget> {
            return std::make_unique<GridSpyWidget>();
        });
        return original;
    };
    WidgetFactory orig_clock = override_factory("clock");
    WidgetFactory orig_shutdown = override_factory("shutdown");

    // Connected but Klipper NOT ready -> populate_widgets injects firmware_restart.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_connection_state"),
                       static_cast<int>(ConnectionState::CONNECTED));
    lv_subject_set_int(lv_xml_get_subject(nullptr, "klippy_state"),
                       static_cast<int>(KlippyState::SHUTDOWN));

    const std::string panel_id = "test_klippy_clobber";

    // Page 1 (a secondary page: no registry-default append) holds one positioned
    // widget (clock @0,0) and one auto-placed widget (shutdown @-1,-1). The
    // auto-placed widget is what makes the buggy write-back call save().
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}},
                                      {{"id", "shutdown"},
                                       {"enabled", true},
                                       {"col", -1},
                                       {"row", -1},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    const std::string panel_path = cfg->df() + "panel_widgets/" + panel_id;
    cfg->set<nlohmann::json>(panel_path, widget_cfg);

    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 300);
    process_lvgl(10);

    // Snapshot the persisted layout, populate while Klipper is not READY, snapshot
    // again. The not-READY populate must leave the on-disk layout untouched.
    nlohmann::json before = cfg->get<nlohmann::json>(panel_path, nlohmann::json());
    auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);
    nlohmann::json after = cfg->get<nlohmann::json>(panel_path, nlohmann::json());

    INFO("before: " << before.dump());
    INFO("after:  " << after.dump());
    REQUIRE(after == before);

    helix::register_widget_factory("clock", orig_clock);
    helix::register_widget_factory("shutdown", orig_shutdown);
    mgr.clear_panel_config(panel_id);
}

// Transient in-memory lock-in: a not-READY populate must also not mutate the
// in-memory entry positions of auto-placed widgets. The gate observer rebuilds
// on each klippy_state transition WITHOUT reloading the cached config, so if a
// not-READY populate writes a transient slot into the in-memory entry, the
// subsequent READY populate sees an "explicit" position, never re-derives it,
// and (because nothing changed) never persists it — the widget is frozen at a
// slot computed while the temporary firmware_restart widget occupied the grid,
// and disk never records the real position.
//
// Invariant: after a not-READY populate followed by a READY populate on the
// SAME cached config (no reload — the live gate-observer rebuild path), the
// auto-placed widget is persisted at the SAME position a clean READY-only
// populate would produce. FAILS with the save-only guard (disk stays col=-1),
// PASSES once the whole write-back is skipped while not READY.
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager re-derives auto-placement cleanly after a not-READY rebuild",
                 "[panel_widget][manager][regression]") {
    helix::init_widget_registrations();

    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    helix::test::ScopedXmlComponentStub firmware_restart_stub("panel_widget_firmware_restart");

    auto override_factory = [](const char* id) -> WidgetFactory {
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        WidgetFactory original = def->factory;
        helix::register_widget_factory(id, [](const std::string&) -> std::unique_ptr<PanelWidget> {
            return std::make_unique<GridSpyWidget>();
        });
        return original;
    };
    WidgetFactory orig_clock = override_factory("clock");
    WidgetFactory orig_shutdown = override_factory("shutdown");

    auto* cfg = Config::get_instance();
    auto& mgr = PanelWidgetManager::instance();
    auto* conn = lv_xml_get_subject(nullptr, "printer_connection_state");
    auto* klippy = lv_xml_get_subject(nullptr, "klippy_state");
    lv_subject_set_int(conn, static_cast<int>(ConnectionState::CONNECTED));

    auto make_cfg = []() {
        return nlohmann::json{{"main_page_index", 0},
                              {"next_page_id", 2},
                              {"pages",
                               {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                {{"id", "spy"},
                                 {"widgets",
                                  {{{"id", "clock"},
                                    {"enabled", true},
                                    {"col", 0},
                                    {"row", 0},
                                    {"colspan", 1},
                                    {"rowspan", 1}},
                                   {{"id", "shutdown"},
                                    {"enabled", true},
                                    {"col", -1},
                                    {"row", -1},
                                    {"colspan", 1},
                                    {"rowspan", 1}}}}}}}};
    };

    // Returns the persisted {col,row} of `shutdown` after running the given
    // populate sequence on a freshly-seeded panel.
    auto persisted_shutdown = [&](const std::string& panel_id,
                                  const std::vector<KlippyState>& states) -> std::pair<int, int> {
        const std::string panel_path = cfg->df() + "panel_widgets/" + panel_id;
        cfg->set<nlohmann::json>(panel_path, make_cfg());
        mgr.get_widget_config(panel_id).mark_dirty();
        mgr.clear_panel_config(panel_id);

        lv_obj_t* container = lv_obj_create(test_screen());
        lv_obj_set_size(container, 400, 300);
        process_lvgl(10);

        // Run each populate on the SAME cached config (no mark_dirty between) —
        // this is the live gate-observer rebuild path.
        for (KlippyState s : states) {
            lv_subject_set_int(klippy, static_cast<int>(s));
            // Clear only the render caches (active_configs_/grid_descriptors_) so
            // populate rebuilds — but keep the loaded PanelWidgetConfig, exactly
            // like the gate-observer rebuild that does NOT reload from disk.
            mgr.clear_panel_config(panel_id);
            mgr.populate_widgets(panel_id, container, /*page_index=*/1);
        }

        nlohmann::json after = cfg->get<nlohmann::json>(panel_path, nlohmann::json());
        std::pair<int, int> pos{-1, -1};
        if (after.contains("pages") && after["pages"].size() > 1) {
            for (const auto& w : after["pages"][1]["widgets"]) {
                if (w.value("id", "") == "shutdown") {
                    pos = {w.value("col", -1), w.value("row", -1)};
                }
            }
        }
        return pos;
    };

    // Clean READY-only placement.
    auto clean = persisted_shutdown("test_ready_only", {KlippyState::READY});
    // not-READY rebuild, then READY rebuild on the same cached config.
    auto recovered =
        persisted_shutdown("test_transient_recover", {KlippyState::SHUTDOWN, KlippyState::READY});

    INFO("clean=(" << clean.first << "," << clean.second << ") recovered=(" << recovered.first
                   << "," << recovered.second << ")");
    REQUIRE(clean.first >= 0);
    REQUIRE(clean.second >= 0);
    REQUIRE(recovered == clean);

    helix::register_widget_factory("clock", orig_clock);
    helix::register_widget_factory("shutdown", orig_shutdown);
    mgr.clear_panel_config("test_ready_only");
    mgr.clear_panel_config("test_transient_recover");
}

// Companion to the not-READY test above: the not-READY guard must NOT suppress
// the legitimate persistence path. When Klipper IS READY (no firmware_restart
// injected), populate_widgets() must still write back and persist auto-placed
// positions so a newly added/auto-placed widget keeps its slot across reloads.
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager persists auto-placed positions while Klipper is READY",
                 "[panel_widget][manager][regression]") {
    helix::init_widget_registrations();

    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    auto override_factory = [](const char* id) -> WidgetFactory {
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        WidgetFactory original = def->factory;
        helix::register_widget_factory(id, [](const std::string&) -> std::unique_ptr<PanelWidget> {
            return std::make_unique<GridSpyWidget>();
        });
        return original;
    };
    WidgetFactory orig_clock = override_factory("clock");
    WidgetFactory orig_shutdown = override_factory("shutdown");

    // Connected AND Klipper READY -> no firmware_restart injection.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_connection_state"),
                       static_cast<int>(ConnectionState::CONNECTED));
    lv_subject_set_int(lv_xml_get_subject(nullptr, "klippy_state"),
                       static_cast<int>(KlippyState::READY));

    const std::string panel_id = "test_klippy_ready_persist";

    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}},
                                      {{"id", "shutdown"},
                                       {"enabled", true},
                                       {"col", -1},
                                       {"row", -1},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    const std::string panel_path = cfg->df() + "panel_widgets/" + panel_id;
    cfg->set<nlohmann::json>(panel_path, widget_cfg);

    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 300);
    process_lvgl(10);

    auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);

    // The READY populate auto-places `shutdown` and persists its position.
    nlohmann::json after = cfg->get<nlohmann::json>(panel_path, nlohmann::json());
    INFO("after: " << after.dump());
    REQUIRE(after.contains("pages"));
    const auto& spy_widgets = after["pages"][1]["widgets"];
    bool shutdown_persisted = false;
    for (const auto& w : spy_widgets) {
        if (w.value("id", "") == "shutdown") {
            shutdown_persisted = w.value("col", -1) >= 0 && w.value("row", -1) >= 0;
        }
    }
    REQUIRE(shutdown_persisted);

    helix::register_widget_factory("clock", orig_clock);
    helix::register_widget_factory("shutdown", orig_shutdown);
    mgr.clear_panel_config(panel_id);
}

// The set of visible widgets must not depend on klippy_state. Nothing observes
// that subject for panel rebuilds any more, so a widget that DID vary with it
// would change on screen only when some unrelated gate happened to fire.
TEST_CASE_METHOD(XMLTestFixture, "Visible widget ids do not depend on klippy_state",
                 "[panel_widget][manager]") {
    helix::init_widget_registrations();

    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_connection_state"),
                       static_cast<int>(ConnectionState::CONNECTED));

    const std::string panel_id = "test_klippy_independent_ids";
    auto& mgr = PanelWidgetManager::instance();

    lv_subject_set_int(lv_xml_get_subject(nullptr, "klippy_state"),
                       static_cast<int>(KlippyState::READY));
    const std::vector<std::string> when_ready = mgr.compute_visible_widget_ids(panel_id);

    lv_subject_set_int(lv_xml_get_subject(nullptr, "klippy_state"),
                       static_cast<int>(KlippyState::SHUTDOWN));
    const std::vector<std::string> when_shutdown = mgr.compute_visible_widget_ids(panel_id);

    // Non-empty, or this compares two empty vectors and proves nothing.
    REQUIRE_FALSE(when_ready.empty());
    CHECK(when_ready == when_shutdown);

    mgr.clear_panel_config(panel_id);
}

namespace {

/// Copy the descriptor arrays a container's grid style points at, up to (not
/// including) the LV_GRID_TEMPLATE_LAST sentinel. Reading them back later and
/// comparing is the whole test: LVGL stores the RAW pointers, so anything that
/// frees the arrays between the two reads shows up as changed contents.
std::pair<std::vector<int32_t>, std::vector<int32_t>> snapshot_grid_dsc(lv_obj_t* container) {
    std::pair<std::vector<int32_t>, std::vector<int32_t>> out;
    for (const int32_t* p = lv_obj_get_style_grid_column_dsc_array(container, LV_PART_MAIN);
         *p != LV_GRID_TEMPLATE_LAST; ++p) {
        out.first.push_back(*p);
    }
    for (const int32_t* p = lv_obj_get_style_grid_row_dsc_array(container, LV_PART_MAIN);
         *p != LV_GRID_TEMPLATE_LAST; ++p) {
        out.second.push_back(*p);
    }
    return out;
}

/// Render a descriptor snapshot for a Catch2 INFO line.
std::string dsc_to_string(const std::vector<int32_t>& v) {
    std::string out;
    for (int32_t x : v) {
        if (!out.empty())
            out += ", ";
        out += std::to_string(x);
    }
    return out;
}

} // namespace

// A printer switch clears every cached panel config and the new session
// populates a NEW page container for the same panel:page while the previous
// session's container is still alive awaiting its deferred delete. The old
// container's grid style holds raw pointers into the manager's descriptor
// arrays (LVGL does not copy them), so those arrays must stay valid for as
// long as any container laid out with them exists - their lifetime belongs to
// the container, not to the cache key.
//
// B is deliberately taller than A: a same-size B could have its fresh arrays
// land on A's just-freed buffers (malloc reuses the chunk), which would make
// A read plausible-but-aliasing data. A different row count keeps the row
// arrays in different size classes.
TEST_CASE_METHOD(
    XMLTestFixture,
    "PanelWidgetManager keeps the old container's grid readable across a printer switch",
    "[panel_widget][manager][switch]") {
    helix::init_widget_registrations();

    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    const auto* clock_def = helix::find_widget_def("clock");
    REQUIRE(clock_def != nullptr);
    WidgetFactory original_clock_factory = clock_def->factory;
    helix::register_widget_factory("clock", [](const std::string&) -> std::unique_ptr<PanelWidget> {
        return std::make_unique<GridSpyWidget>();
    });

    const std::string panel_id = "test_switch_dsc_lifetime";

    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);

    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    // Session 1: populate container A for the key.
    lv_obj_t* container_a = lv_obj_create(test_screen());
    lv_obj_set_size(container_a, 400, 300);
    process_lvgl(10);
    auto widgets_a = mgr.populate_widgets(panel_id, container_a, /*page_index=*/1);
    REQUIRE(lv_obj_get_style_layout(container_a, LV_PART_MAIN) == LV_LAYOUT_GRID);

    const auto [col_expected, row_expected] = snapshot_grid_dsc(container_a);
    // The arrays must be long enough that the sentinel sits past the 16 bytes
    // an allocator writes into a freed small chunk; otherwise the snapshot
    // read below could itself walk off a freed array.
    REQUIRE(col_expected.size() >= 4);
    REQUIRE(row_expected.size() >= 4);

    // The switch: every cached panel config invalidated, then the new session
    // builds a NEW container for the SAME key while A is still alive.
    widgets_a.clear();
    mgr.clear_all_panel_configs();

    lv_obj_t* container_b = lv_obj_create(test_screen());
    lv_obj_set_size(container_b, 400, 700);
    process_lvgl(10);
    auto widgets_b = mgr.populate_widgets(panel_id, container_b, /*page_index=*/1);
    REQUIRE(lv_obj_get_style_layout(container_b, LV_PART_MAIN) == LV_LAYOUT_GRID);
    REQUIRE(container_b != container_a);

    // A's grid must still read exactly what was installed into it.
    const auto [col_now, row_now] = snapshot_grid_dsc(container_a);
    INFO("col expected: " << dsc_to_string(col_expected) << " now: " << dsc_to_string(col_now));
    INFO("row expected: " << dsc_to_string(row_expected) << " now: " << dsc_to_string(row_now));
    CHECK(col_now == col_expected);
    CHECK(row_now == row_expected);

    // And a layout pass over A must survive - the lv_refr_now() the switch
    // takes right after building the new tree is what walked the freed arrays
    // in count_tracks.
    lv_obj_update_layout(container_a);

    helix::register_widget_factory("clock", original_clock_factory);
    mgr.clear_panel_config(panel_id);
}

// The container owns its descriptor slot: deleting it drops the slot, so the
// map is bounded by live containers no matter how many printer switches or
// rebuilds came before.
TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetManager drops grid descriptors when their container is deleted",
                 "[panel_widget][manager][switch]") {
    helix::init_widget_registrations();

    lv_xml_register_component_from_data(
        "test_grid_spy_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    const auto* clock_def = helix::find_widget_def("clock");
    REQUIRE(clock_def != nullptr);
    WidgetFactory original_clock_factory = clock_def->factory;
    helix::register_widget_factory("clock", [](const std::string&) -> std::unique_ptr<PanelWidget> {
        return std::make_unique<GridSpyWidget>();
    });

    const std::string panel_id = "test_switch_dsc_delete";
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "spy"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);

    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    // Whatever earlier tests in this binary left behind, the count starts known.
    const size_t before = PanelWidgetManagerTestAccess::grid_descriptor_count(mgr);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 400, 300);
    process_lvgl(10);
    auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);
    REQUIRE(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_GRID);
    REQUIRE(PanelWidgetManagerTestAccess::grid_descriptor_count(mgr) == before + 1);

    lv_obj_delete(container);
    REQUIRE(PanelWidgetManagerTestAccess::grid_descriptor_count(mgr) == before);

    helix::register_widget_factory("clock", original_clock_factory);
    mgr.clear_panel_config(panel_id);
}

TEST_CASE("gate_flips_only accepts only hardware-gate flips",
          "[panel_widget][manager][gate_swap]") {
    using Ids = std::vector<std::string>;
    const std::string g = kGatedIdSuffix;

    SECTION("identical lists flip nothing") {
        auto flips =
            PanelWidgetManager::gate_flips_only({"clock", "led" + g}, {"clock", "led" + g});
        REQUIRE(flips.has_value());
        CHECK(flips->empty());
    }
    SECTION("un-gating and gating are reported with their direction") {
        auto flips = PanelWidgetManager::gate_flips_only(Ids{"clock", "led" + g, "fan" + g},
                                                         Ids{"clock", "led", "fan" + g});
        REQUIRE(flips.has_value());
        REQUIRE(flips->size() == 1);
        CHECK((*flips)[0].index == 1);
        CHECK_FALSE((*flips)[0].now_gated);

        flips = PanelWidgetManager::gate_flips_only(Ids{"led"}, Ids{"led" + g});
        REQUIRE(flips.has_value());
        REQUIRE(flips->size() == 1);
        CHECK((*flips)[0].now_gated);
    }
    SECTION("anything else is not a flip") {
        CHECK_FALSE(PanelWidgetManager::gate_flips_only(Ids{"clock", "led"}, Ids{"led", "clock"}));
        CHECK_FALSE(PanelWidgetManager::gate_flips_only(Ids{"clock"}, Ids{"clock", "led" + g}));
        CHECK_FALSE(
            PanelWidgetManager::gate_flips_only(Ids{"clock", "led" + g}, Ids{"clock", "fan"}));
    }
}

namespace {

// Records attach/detach per widget id, on a dependency-free component.
struct GateSwapSpyWidget : helix::PanelWidget {
    explicit GateSwapSpyWidget(std::string id) : PanelWidget(id) {}
    static inline std::unordered_map<std::string, int> s_attached;
    static inline std::unordered_map<std::string, int> s_detached;

    void attach(lv_obj_t*, lv_obj_t*) override {
        ++s_attached[id()];
    }
    void detach() override {
        ++s_detached[id()];
    }
    std::string get_component_name() const override {
        return "test_gate_swap_widget";
    }

  private:
};

lv_obj_t* find_tile(lv_obj_t* container, const char* id) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
        lv_obj_t* child = lv_obj_get_child(container, static_cast<int32_t>(i));
        const char* name = lv_obj_get_name(child);
        if (name && std::strcmp(name, id) == 0) {
            return child;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "A hardware gate flip re-creates only the flipped tile, in its own cell",
                 "[panel_widget][manager][gate_swap]") {
    helix::init_widget_registrations();
    lv_xml_register_component_from_data(
        "test_gate_swap_widget",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");

    lv_subject_t* gate = helix::test::xml_stand_in("led_controllable", 0);
    const int gate_before = lv_subject_get_int(gate);

    const WidgetFactory orig_clock = helix::find_widget_def("clock")->factory;
    const WidgetFactory orig_led = helix::find_widget_def("led")->factory;
    for (const char* id : {"clock", "led"}) {
        helix::register_widget_factory(id,
                                       [](const std::string& wid) -> std::unique_ptr<PanelWidget> {
                                           return std::make_unique<GateSwapSpyWidget>(wid);
                                       });
    }
    GateSwapSpyWidget::s_attached.clear();
    GateSwapSpyWidget::s_detached.clear();

    const std::string panel_id = "test_gate_swap";
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "swap"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}},
                                      {{"id", "led"},
                                       {"enabled", true},
                                       {"col", 2},
                                       {"row", 0},
                                       {"colspan", 2},
                                       {"rowspan", 2}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);
    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 800, 480);
    process_lvgl(10);

    lv_subject_set_int(gate, 0);
    const auto gated_ids = mgr.compute_visible_widget_ids(panel_id, 1);
    auto widgets = mgr.populate_widgets(panel_id, container, 1);
    lv_obj_t* clock_tile = find_tile(container, "clock");
    lv_obj_t* gated_led = find_tile(container, "led");
    REQUIRE(clock_tile != nullptr);
    REQUIRE(gated_led != nullptr);
    REQUIRE(widgets.size() == 1); // the gated led has no instance
    PanelWidget* clock_instance = widgets[0].get();
    const int led_col = lv_obj_get_style_grid_cell_column_pos(gated_led, LV_PART_MAIN);
    const int led_colspan = lv_obj_get_style_grid_cell_column_span(gated_led, LV_PART_MAIN);
    const int led_row = lv_obj_get_style_grid_cell_row_pos(gated_led, LV_PART_MAIN);
    const int led_rowspan = lv_obj_get_style_grid_cell_row_span(gated_led, LV_PART_MAIN);

    // Un-gate: only the led tile is replaced, in the cell it held.
    lv_subject_set_int(gate, 1);
    const auto live_ids = mgr.compute_visible_widget_ids(panel_id, 1);
    auto flips = PanelWidgetManager::gate_flips_only(gated_ids, live_ids);
    REQUIRE(flips.has_value());
    REQUIRE(flips->size() == 1);
    auto fresh = mgr.swap_gated_tiles(panel_id, container, 1, live_ids, *flips, widgets);
    REQUIRE(fresh.has_value());
    REQUIRE(fresh->size() == 1);
    CHECK(std::string((*fresh)[0]->id()) == "led");
    CHECK(GateSwapSpyWidget::s_attached["led"] == 1);
    CHECK(GateSwapSpyWidget::s_attached["clock"] == 1);
    CHECK(find_tile(container, "clock") == clock_tile);
    CHECK(widgets.size() == 2);
    CHECK(widgets[0].get() == clock_instance);
    lv_obj_t* live_led = find_tile(container, "led");
    REQUIRE(live_led != nullptr);
    CHECK(live_led != gated_led);
    CHECK(lv_obj_get_style_grid_cell_column_pos(live_led, LV_PART_MAIN) == led_col);
    CHECK(lv_obj_get_style_grid_cell_column_span(live_led, LV_PART_MAIN) == led_colspan);
    CHECK(lv_obj_get_style_grid_cell_row_pos(live_led, LV_PART_MAIN) == led_row);
    CHECK(lv_obj_get_style_grid_cell_row_span(live_led, LV_PART_MAIN) == led_rowspan);

    // The manager's cache names the swapped state, so the same list is a no-op.
    CHECK(mgr.populate_widgets(panel_id, container, 1).empty());
    CHECK(find_tile(container, "clock") == clock_tile);

    // Gate again: the led instance is detached and dropped, the clock stays.
    lv_subject_set_int(gate, 0);
    flips =
        PanelWidgetManager::gate_flips_only(live_ids, mgr.compute_visible_widget_ids(panel_id, 1));
    REQUIRE(flips.has_value());
    fresh = mgr.swap_gated_tiles(panel_id, container, 1, gated_ids, *flips, widgets);
    REQUIRE(fresh.has_value());
    CHECK(fresh->empty());
    CHECK(GateSwapSpyWidget::s_detached["led"] == 1);
    CHECK(GateSwapSpyWidget::s_detached["clock"] == 0);
    REQUIRE(widgets.size() == 1);
    CHECK(widgets[0].get() == clock_instance);
    CHECK(find_tile(container, "clock") == clock_tile);

    process_async_timers();
    widgets.clear();
    lv_obj_delete(container);
    lv_subject_set_int(gate, gate_before);
    helix::register_widget_factory("clock", orig_clock);
    helix::register_widget_factory("led", orig_led);
    mgr.clear_panel_config(panel_id);
}

namespace {
helix::RuntimeWidgetDef retired_tile_def(const char* hidden_when_native) {
    helix::RuntimeWidgetDef d;
    d.id = "retire-plug__tile";
    d.display_name = "Retire Tile";
    d.icon = "puzzle_outline";
    d.colspan = 2;
    d.rowspan = 2;
    d.hidden_when_native = hidden_when_native;
    d.factory = [](const std::string&) -> std::unique_ptr<PanelWidget> { return nullptr; };
    return d;
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "A widget whose hidden_when_native object is native is not drawn, and its saved "
                 "placement stays",
                 "[panel_widget][manager][plugin]") {
    // The real clock widget is drawn here; its subjects must be live.
    helix::test::init_panel_widget_subjects();
    lv_xml_register_component_from_data(
        "panel_widget_retire-plug__tile",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    helix::ScopeExit cleanup([] { helix::unregister_runtime_widget_def("retire-plug__tile"); });

    const std::string panel_id = "test_retired_tile";
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "p"},
                                    {"widgets",
                                     {{{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 0},
                                       {"row", 0},
                                       {"colspan", 1},
                                       {"rowspan", 1}},
                                      {{"id", "retire-plug__tile"},
                                       {"enabled", true},
                                       {"col", 2},
                                       {"row", 0},
                                       {"colspan", 2},
                                       {"rowspan", 2}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);
    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 800, 480);
    process_lvgl(10);

    // ff_vds is a native dryer provider, on any printer.
    REQUIRE(helix::register_runtime_widget_def(retired_tile_def("ff_vds")));
    const auto native_ids = mgr.compute_visible_widget_ids(panel_id, 1);
    CHECK(std::find(native_ids.begin(), native_ids.end(), "clock") != native_ids.end());
    CHECK(std::find(native_ids.begin(), native_ids.end(), "retire-plug__tile") == native_ids.end());
    auto widgets = mgr.populate_widgets(panel_id, container, 1);
    CHECK(find_tile(container, "clock") != nullptr);
    CHECK(find_tile(container, "retire-plug__tile") == nullptr);
    // No card background is left behind for it: an unnamed grid child is a card.
    auto card_count = [&] {
        int cards = 0;
        for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
            lv_obj_t* child = lv_obj_get_child(container, static_cast<int32_t>(i));
            if (!lv_obj_get_name(child) && !lv_obj_is_hidden(child))
                ++cards;
        }
        return cards;
    };
    const int native_cards = card_count();

    // The placement is still saved.
    const auto& saved = mgr.get_widget_config(panel_id).page_entries(1);
    const auto it = std::find_if(saved.begin(), saved.end(),
                                 [](const auto& e) { return e.id == "retire-plug__tile"; });
    REQUIRE(it != saved.end());
    CHECK(it->enabled);
    CHECK(it->col == 2);

    // The object stops being native: the same saved entry is drawn again.
    REQUIRE(helix::register_runtime_widget_def(retired_tile_def("no_such_klipper_object")));
    const auto live_ids = mgr.compute_visible_widget_ids(panel_id, 1);
    CHECK(std::find(live_ids.begin(), live_ids.end(), "retire-plug__tile") != live_ids.end());
    widgets = mgr.populate_widgets(panel_id, container, 1);
    CHECK(find_tile(container, "retire-plug__tile") != nullptr);
    CHECK(card_count() == native_cards + 1);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "A widget returning from native retirement yields cells another widget took",
                 "[panel_widget][manager][plugin]") {
    // The real clock widget is drawn here; its subjects must be live.
    helix::test::init_panel_widget_subjects();
    lv_xml_register_component_from_data(
        "panel_widget_retire-plug__tile",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    helix::ScopeExit cleanup([] { helix::unregister_runtime_widget_def("retire-plug__tile"); });

    // The returning widget is listed first, so seating in list order would give it the cells.
    const std::string panel_id = "test_retired_yields";
    auto* cfg = Config::get_instance();
    nlohmann::json widget_cfg = {{"main_page_index", 0},
                                 {"next_page_id", 2},
                                 {"pages",
                                  {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                                   {{"id", "p"},
                                    {"widgets",
                                     {{{"id", "retire-plug__tile"},
                                       {"enabled", true},
                                       {"col", 2},
                                       {"row", 0},
                                       {"colspan", 2},
                                       {"rowspan", 2}},
                                      {{"id", "clock"},
                                       {"enabled", true},
                                       {"col", 2},
                                       {"row", 0},
                                       {"colspan", 2},
                                       {"rowspan", 2}}}}}}}};
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, widget_cfg);
    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);

    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 800, 480);
    process_lvgl(10);

    REQUIRE(helix::register_runtime_widget_def(retired_tile_def("no_such_klipper_object")));
    auto widgets = mgr.populate_widgets(panel_id, container, 1);
    lv_obj_t* clock_tile = find_tile(container, "clock");
    lv_obj_t* returned = find_tile(container, "retire-plug__tile");
    REQUIRE(clock_tile != nullptr);
    REQUIRE(returned != nullptr);
    CHECK(lv_obj_get_style_grid_cell_column_pos(clock_tile, LV_PART_MAIN) == 2);
    CHECK(lv_obj_get_style_grid_cell_row_pos(clock_tile, LV_PART_MAIN) == 0);

    auto rect = [](lv_obj_t* t) {
        return std::array<int, 4>{lv_obj_get_style_grid_cell_column_pos(t, LV_PART_MAIN),
                                  lv_obj_get_style_grid_cell_row_pos(t, LV_PART_MAIN),
                                  lv_obj_get_style_grid_cell_column_span(t, LV_PART_MAIN),
                                  lv_obj_get_style_grid_cell_row_span(t, LV_PART_MAIN)};
    };
    const auto a = rect(clock_tile);
    const auto b = rect(returned);
    const bool disjoint =
        a[0] + a[2] <= b[0] || b[0] + b[2] <= a[0] || a[1] + a[3] <= b[1] || b[1] + b[3] <= a[1];
    CHECK(disjoint);
}
