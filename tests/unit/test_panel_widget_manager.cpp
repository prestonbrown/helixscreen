// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_fixtures.h"
#include "../test_helpers/panel_widget_manager_test_access.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_widget_factory.h"
#include "../test_helpers/scoped_xml_component_stub.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "moonraker_client.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "scope_exit.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix_test::ScopedWidgetFactory;

namespace {

/// Counts attach and detach per widget id and records what attach() saw. It forces a layout
/// from attach(), as a widget setting an image source does: on a container that is still a
/// grid that walks whatever descriptor the grid style points at.
struct SpyWidget : helix::PanelWidget {
    explicit SpyWidget(std::string id) : PanelWidget(id) {}
    static inline std::unordered_map<std::string, int> s_attached;
    static inline std::unordered_map<std::string, int> s_detached;
    static inline int s_layout_at_attach = -1; // the container's, at the last attach()
    static inline void* s_user_data_at_attach = nullptr;

    void attach(lv_obj_t* widget_obj, lv_obj_t*) override {
        ++s_attached[id()];
        s_user_data_at_attach = lv_obj_get_user_data(widget_obj);
        lv_obj_t* parent = lv_obj_get_parent(widget_obj);
        s_layout_at_attach = static_cast<int>(lv_obj_get_style_layout(parent, LV_PART_MAIN));
        lv_obj_update_layout(parent);
    }
    void detach() override {
        ++s_detached[id()];
    }
    std::string get_component_name() const override {
        return "test_manager_spy";
    }
};

WidgetFactory spy_factory() {
    return [](const std::string& id) { return std::unique_ptr<PanelWidget>(new SpyWidget(id)); };
}

nlohmann::json at(const char* id, int col, int row, int colspan = 1, int rowspan = 1) {
    return {{"id", id},   {"enabled", true},    {"col", col},
            {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
}

/// Store @p widgets as page 1 of @p panel_id (a secondary page, so no registry default is
/// appended) and drop every cache of it. Returns the config path.
std::string seed(const std::string& panel_id, nlohmann::json widgets) {
    auto* cfg = Config::get_instance();
    const std::string path = cfg->df() + "panel_widgets/" + panel_id;
    cfg->set<nlohmann::json>(
        path, nlohmann::json{{"main_page_index", 0},
                             {"next_page_id", 2},
                             {"pages",
                              {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                               {{"id", "spy"}, {"widgets", std::move(widgets)}}}}});
    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id).mark_dirty();
    mgr.clear_panel_config(panel_id);
    return path;
}

struct ManagerFixture : XMLTestFixture {
    ManagerFixture() {
        helix::init_widget_registrations();
        lv_xml_register_component_from_data(
            "test_manager_spy",
            "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
        SpyWidget::s_attached.clear();
        SpyWidget::s_detached.clear();
    }

    lv_obj_t* make_container(int w = 400, int h = 300) {
        lv_obj_t* container = lv_obj_create(test_screen());
        lv_obj_set_size(container, w, h);
        process_lvgl(10);
        return container;
    }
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

/// Column, row, column span, row span of a grid child.
std::array<int, 4> placed_cell(lv_obj_t* obj) {
    return {lv_obj_get_style_grid_cell_column_pos(obj, LV_PART_MAIN),
            lv_obj_get_style_grid_cell_row_pos(obj, LV_PART_MAIN),
            lv_obj_get_style_grid_cell_column_span(obj, LV_PART_MAIN),
            lv_obj_get_style_grid_cell_row_span(obj, LV_PART_MAIN)};
}

} // namespace

TEST_CASE("PanelWidgetManager shared resources are owned or borrowed until cleared",
          "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();
    mgr.clear_shared_resources();
    CHECK(mgr.shared_resource<int>() == nullptr);

    mgr.register_shared_resource<int>(std::make_shared<int>(42));
    mgr.register_shared_resource<std::string>(std::make_shared<std::string>("hello"));
    REQUIRE(mgr.shared_resource<int>() != nullptr);
    CHECK(*mgr.shared_resource<int>() == 42);
    CHECK(*mgr.shared_resource<std::string>() == "hello");

    mgr.clear_shared_resources();
    CHECK(mgr.shared_resource<int>() == nullptr);

    int borrowed = 77;
    mgr.register_shared_resource<int>(&borrowed);
    CHECK(mgr.shared_resource<int>() == &borrowed);
    mgr.clear_shared_resources();
}

TEST_CASE("PanelWidgetManager config change callbacks fire until unregistered",
          "[panel_widget][manager]") {
    auto& mgr = PanelWidgetManager::instance();
    int count = 0;
    mgr.register_rebuild_callback("counting", [&count]() { count++; });
    mgr.notify_config_changed("nonexistent");
    mgr.notify_config_changed("counting");
    CHECK(count == 1);
    mgr.unregister_rebuild_callback("counting");
    mgr.notify_config_changed("counting");
    CHECK(count == 1);
}

// A burst of gate subjects firing in one tick rebuilds the page once: a rebuild per firing
// piles up async deletes that corrupt LVGL's event list.
TEST_CASE_METHOD(ManagerFixture,
                 "PanelWidgetManager coalesces a burst of gate firings into one rebuild",
                 "[panel_widget][manager][regression][L081]") {
    auto& mgr = PanelWidgetManager::instance();
    lv_subject_t* klippy = lv_xml_get_subject(nullptr, "klippy_state");
    REQUIRE(klippy != nullptr);
    lv_subject_t* led = helix::test::xml_stand_in("led_controllable", 0);
    const int klippy_before = lv_subject_get_int(klippy);
    const int led_before = lv_subject_get_int(led);
    int rebuilds = 0;
    helix::ScopeExit restore([&] {
        mgr.clear_gate_observers("test_panel");
        lv_subject_set_int(klippy, klippy_before);
        lv_subject_set_int(led, led_before);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    });
    mgr.setup_gate_observers("test_panel", [&rebuilds]() { ++rebuilds; });

    for (int burst = 1; burst <= 2; ++burst) {
        CAPTURE(burst);
        lv_subject_set_int(klippy, burst);
        lv_subject_set_int(led, burst);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(rebuilds == burst - 1); // queued through lv_async_call
        process_async_timers();
        CHECK(rebuilds == burst);
    }
}

// The container is not a live grid while children attach, neither on the first build nor on a
// rebuild, where its grid style still points at the descriptor the rebuild frees (#983).
TEST_CASE_METHOD(ManagerFixture, "PanelWidgetManager activates the grid after children attach",
                 "[panel_widget][manager][regression]") {
    ScopedWidgetFactory clock("clock", spy_factory());
    const std::string panel_id = "test_grid_race";
    seed(panel_id, nlohmann::json::array({at("clock", 0, 0)}));
    lv_obj_t* container = make_container();
    auto& mgr = PanelWidgetManager::instance();

    for (int build = 1; build <= 2; ++build) {
        CAPTURE(build);
        mgr.clear_panel_config(panel_id);
        auto widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1);
        REQUIRE(SpyWidget::s_attached["clock"] == build);
        CHECK(SpyWidget::s_layout_at_attach != static_cast<int>(LV_LAYOUT_GRID));
        // The manager binds the tile root before attach(); the widget never sets it.
        CHECK(SpyWidget::s_user_data_at_attach == widgets.front().get());
        CHECK(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_GRID);
        CHECK(find_tile(container, "clock") != nullptr);
    }
    mgr.clear_panel_config(panel_id);
}

namespace {

struct ThrowingConfigWidget : SpyWidget {
    using SpyWidget::SpyWidget;
    void set_config(const nlohmann::json&) override {
        throw std::runtime_error("simulated malformed widget config");
    }
};

} // namespace

TEST_CASE_METHOD(ManagerFixture,
                 "PanelWidgetManager skips a widget whose config throws and keeps the rest",
                 "[panel_widget][manager][regression][crash-safety]") {
    ScopedWidgetFactory bad("clock", [](const std::string& id) {
        return std::unique_ptr<PanelWidget>(new ThrowingConfigWidget(id));
    });
    ScopedWidgetFactory good("shutdown", spy_factory());
    const std::string panel_id = "test_throwing_widget";
    seed(panel_id, {at("clock", 0, 0), at("shutdown", 1, 0)});
    lv_obj_t* container = make_container();
    auto& mgr = PanelWidgetManager::instance();

    std::vector<std::unique_ptr<PanelWidget>> widgets;
    REQUIRE_NOTHROW(widgets = mgr.populate_widgets(panel_id, container, /*page_index=*/1));
    CHECK(SpyWidget::s_attached["shutdown"] == 1);
    CHECK(widgets.size() == 1);
    mgr.clear_panel_config(panel_id);
}

// While connected and not READY a temporary firmware_restart tile takes a cell, so placements
// computed then are neither written to disk nor kept in the loaded config: the next READY
// rebuild derives the same slots a READY start would.
TEST_CASE_METHOD(ManagerFixture,
                 "PanelWidgetManager persists auto-placement only while Klipper is READY",
                 "[panel_widget][manager][regression]") {
    helix::test::ScopedXmlComponentStub firmware_restart_stub("panel_widget_firmware_restart");
    ScopedWidgetFactory clock("clock", spy_factory());
    ScopedWidgetFactory shutdown("shutdown", spy_factory());
    auto& mgr = PanelWidgetManager::instance();
    auto* cfg = Config::get_instance();
    lv_subject_t* klippy = lv_xml_get_subject(nullptr, "klippy_state");
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_connection_state"),
                       static_cast<int>(ConnectionState::CONNECTED));
    lv_obj_t* container = make_container();
    const auto widgets = [] { return nlohmann::json{at("clock", 0, 0), at("shutdown", -1, -1)}; };
    // Rebuild from the config already loaded, as a gate observer does.
    auto rebuild = [&](const std::string& panel_id, KlippyState state) {
        lv_subject_set_int(klippy, static_cast<int>(state));
        mgr.clear_panel_config(panel_id);
        mgr.populate_widgets(panel_id, container, /*page_index=*/1);
    };
    auto stored_slot = [&](const std::string& path) {
        const auto stored = cfg->get<nlohmann::json>(path, nlohmann::json());
        const auto& entry = stored["pages"][1]["widgets"][1];
        return std::pair<int, int>{entry["col"].get<int>(), entry["row"].get<int>()};
    };

    const std::string clean_path = seed("test_ready_only", widgets());
    rebuild("test_ready_only", KlippyState::READY);
    const auto clean = stored_slot(clean_path);
    REQUIRE(clean.first >= 0);
    REQUIRE(clean.second >= 0);

    const std::string path = seed("test_transient_recover", widgets());
    const auto before = cfg->get<nlohmann::json>(path, nlohmann::json());
    rebuild("test_transient_recover", KlippyState::SHUTDOWN);
    CHECK(cfg->get<nlohmann::json>(path, nlohmann::json()) == before);
    rebuild("test_transient_recover", KlippyState::READY);
    CHECK(stored_slot(path) == clean);

    mgr.clear_panel_config("test_ready_only");
    mgr.clear_panel_config("test_transient_recover");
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

// LVGL keeps raw pointers into the manager's descriptor arrays, so the arrays live as long as
// the container laid out with them. A printer switch drops every cached panel config while the
// old container still awaits its deferred delete. B is taller than A, so its arrays cannot
// reuse A's freed chunks and read back as plausible.
TEST_CASE_METHOD(ManagerFixture,
                 "PanelWidgetManager keeps a container's grid descriptor as long as the container",
                 "[panel_widget][manager][switch]") {
    ScopedWidgetFactory clock("clock", spy_factory());
    const std::string panel_id = "test_switch_dsc_lifetime";
    seed(panel_id, nlohmann::json::array({at("clock", 0, 0)}));
    auto& mgr = PanelWidgetManager::instance();

    lv_obj_t* container_a = make_container();
    auto widgets_a = mgr.populate_widgets(panel_id, container_a, /*page_index=*/1);
    REQUIRE(lv_obj_get_style_layout(container_a, LV_PART_MAIN) == LV_LAYOUT_GRID);
    const auto [col_expected, row_expected] = snapshot_grid_dsc(container_a);
    // Long enough that the sentinel sits past the bytes an allocator writes into a freed chunk.
    REQUIRE(col_expected.size() >= 4);
    REQUIRE(row_expected.size() >= 4);

    widgets_a.clear();
    mgr.clear_all_panel_configs();
    lv_obj_t* container_b = make_container(400, 700);
    auto widgets_b = mgr.populate_widgets(panel_id, container_b, /*page_index=*/1);
    REQUIRE(lv_obj_get_style_layout(container_b, LV_PART_MAIN) == LV_LAYOUT_GRID);

    const auto [col_now, row_now] = snapshot_grid_dsc(container_a);
    CHECK(col_now == col_expected);
    CHECK(row_now == row_expected);
    lv_obj_update_layout(container_a);

    const size_t held = PanelWidgetManagerTestAccess::grid_descriptor_count(mgr);
    lv_obj_delete(container_a);
    CHECK(PanelWidgetManagerTestAccess::grid_descriptor_count(mgr) == held - 1);
    mgr.clear_panel_config(panel_id);
}

TEST_CASE("gate_flips_only refuses a change that is not a hardware-gate flip",
          "[panel_widget][manager][gate_swap]") {
    using Ids = std::vector<std::string>;
    const std::string g = kGatedIdSuffix;
    CHECK_FALSE(PanelWidgetManager::gate_flips_only(Ids{"clock", "led"}, Ids{"led", "clock"}));
    CHECK_FALSE(PanelWidgetManager::gate_flips_only(Ids{"clock"}, Ids{"clock", "led" + g}));
    CHECK_FALSE(PanelWidgetManager::gate_flips_only(Ids{"clock", "led" + g}, Ids{"clock", "fan"}));
}

TEST_CASE_METHOD(ManagerFixture,
                 "A hardware gate flip re-creates only the flipped tile, in its own cell",
                 "[panel_widget][manager][gate_swap]") {
    lv_subject_t* gate = helix::test::xml_stand_in("led_controllable", 0);
    const int gate_before = lv_subject_get_int(gate);

    ScopedWidgetFactory clock("clock", spy_factory());
    ScopedWidgetFactory led("led", spy_factory());
    const std::string panel_id = "test_gate_swap";
    seed(panel_id, {at("clock", 0, 0), at("led", 2, 0, 2, 2)});
    auto& mgr = PanelWidgetManager::instance();
    lv_obj_t* container = make_container(800, 480);

    lv_subject_set_int(gate, 0);
    const auto gated_ids = mgr.compute_visible_widget_ids(panel_id, 1);
    auto widgets = mgr.populate_widgets(panel_id, container, 1);
    lv_obj_t* clock_tile = find_tile(container, "clock");
    lv_obj_t* gated_led = find_tile(container, "led");
    REQUIRE(clock_tile != nullptr);
    REQUIRE(gated_led != nullptr);
    REQUIRE(widgets.size() == 1); // the gated led has no instance
    PanelWidget* clock_instance = widgets[0].get();
    const auto led_cell = placed_cell(gated_led);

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
    CHECK(SpyWidget::s_attached["led"] == 1);
    CHECK(SpyWidget::s_attached["clock"] == 1);
    CHECK(find_tile(container, "clock") == clock_tile);
    CHECK(widgets.size() == 2);
    CHECK(widgets[0].get() == clock_instance);
    lv_obj_t* live_led = find_tile(container, "led");
    REQUIRE(live_led != nullptr);
    CHECK(live_led != gated_led);
    CHECK(placed_cell(live_led) == led_cell);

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
    CHECK(SpyWidget::s_detached["led"] == 1);
    CHECK(SpyWidget::s_detached["clock"] == 0);
    REQUIRE(widgets.size() == 1);
    CHECK(widgets[0].get() == clock_instance);
    CHECK(find_tile(container, "clock") == clock_tile);

    process_async_timers();
    widgets.clear();
    lv_obj_delete(container);
    lv_subject_set_int(gate, gate_before);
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
                 "A widget retired as native keeps its placement and returns beside its taker",
                 "[panel_widget][manager][plugin]") {
    // The real clock widget is drawn here; its subjects must be live.
    helix::test::init_panel_widget_subjects();
    lv_xml_register_component_from_data(
        "panel_widget_retire-plug__tile",
        "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
    helix::ScopeExit cleanup([] { helix::unregister_runtime_widget_def("retire-plug__tile"); });

    // The retiring widget is listed first and overlaps the clock from column 2, so seating in list
    // order would give it the cells.
    const std::string panel_id = "test_retired_tile";
    seed(panel_id, {at("retire-plug__tile", 2, 0, 2, 2), at("clock", 3, 0, 2, 2)});
    auto& mgr = PanelWidgetManager::instance();
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_size(container, 800, 480);
    process_lvgl(10);

    // ff_vds is a native dryer provider, on any printer.
    REQUIRE(helix::register_runtime_widget_def(retired_tile_def("ff_vds")));
    const auto native_ids = mgr.compute_visible_widget_ids(panel_id, 1);
    CHECK(std::find(native_ids.begin(), native_ids.end(), "clock") != native_ids.end());
    CHECK(std::find(native_ids.begin(), native_ids.end(), "retire-plug__tile") == native_ids.end());
    auto widgets = mgr.populate_widgets(panel_id, container, 1);
    REQUIRE(find_tile(container, "clock") != nullptr);
    CHECK(find_tile(container, "retire-plug__tile") == nullptr);
    // No card background is left behind for it: an unnamed grid child is a card.
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
        lv_obj_t* child = lv_obj_get_child(container, static_cast<int32_t>(i));
        if (!lv_obj_get_name(child) && !lv_obj_is_hidden(child))
            CHECK(placed_cell(child)[0] != 2); // the retired tile's column, which the clock leaves
    }
    const auto& saved = mgr.get_widget_config(panel_id).page_entries(1);
    REQUIRE(saved.size() == 2);
    CHECK(saved[0].enabled);
    CHECK(saved[0].col == 2);

    // The object stops being native: the same saved entry is drawn again, clear of the clock.
    REQUIRE(helix::register_runtime_widget_def(retired_tile_def("no_such_klipper_object")));
    widgets = mgr.populate_widgets(panel_id, container, 1);
    lv_obj_t* clock_tile = find_tile(container, "clock");
    lv_obj_t* returned = find_tile(container, "retire-plug__tile");
    REQUIRE(clock_tile != nullptr);
    REQUIRE(returned != nullptr);
    const auto a = placed_cell(clock_tile);
    const auto b = placed_cell(returned);
    CHECK(a[0] == 3);
    CHECK(a[1] == 0);
    CHECK(
        (a[0] + a[2] <= b[0] || b[0] + b[2] <= a[0] || a[1] + a[3] <= b[1] || b[1] + b[3] <= a[1]));
}
