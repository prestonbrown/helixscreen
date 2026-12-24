// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_modal.h"
#include "ui_nav_manager.h"

#include "../../include/temp_graph_internal.h"
#include "../../include/ui_overlay_temp_graph.h"
#include "../../include/ui_temp_graph.h"
#include "../../src/ui/panel_widgets/temp_graph_widget.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/kept_overlay_trees.h"
#include "../test_helpers/sensors_forget.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "json_utils.h"
#include "lvgl/lvgl.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "panel_widget_size.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "scope_exit.h"
#include "temp_graph_settings_overlay.h"
#include "temperature_sensor_manager.h"
#include "tool_state.h"

#include <algorithm>
#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

// L065 friend test access: lets us drive private follow-mode logic without
// adding test-only methods to TempGraphWidget.
class helix::TempGraphWidgetTestAccess {
  public:
    static std::vector<TempGraphSeriesSpec> build_series(TempGraphWidget& w) {
        return w.build_series_from_config();
    }
    static const nlohmann::json& build_default_config(TempGraphWidget& w) {
        w.build_default_config();
        return w.config_;
    }
    static bool merge_discovered_extruders(nlohmann::json& config, bool enabled) {
        return TempGraphWidget::merge_discovered_extruders(config, enabled);
    }
    static std::string sensor_display_name(const std::string& klipper_name) {
        return TempGraphWidget::sensor_display_name(klipper_name);
    }

    static bool has_controller(const TempGraphWidget& w) {
        return w.controller_ != nullptr;
    }
    static const TempGraphController* controller(const TempGraphWidget& w) {
        return w.controller_.get();
    }
    static const nlohmann::json& get_config(const TempGraphWidget& w) {
        return w.config_;
    }
};

// Reuse the same lightweight fixture as test_temp_graph.cpp
class TempGraphFeatureFixture : public LVGLTestFixture {
  public:
    TempGraphFeatureFixture() {
        screen = lv_obj_create(NULL);
    }

    /// A destroyed graph's chart waits on an async delete; deleting the screen
    /// cancels it, so it cannot fire inside a later case.
    ~TempGraphFeatureFixture() override {
        lv_obj_delete(screen);
    }

    lv_obj_t* screen;
};

// Target lines and history come with either a normal width or a tall height, the legend and axes
// with height alone (the chart degrades gracefully in width), readouts only with wide and tall.
TEST_CASE("TempGraphWidget::features_for_size flags each size against its tier's bands",
          "[temp_graph][panel_widget][features]") {
    constexpr uint32_t kSmall = TEMP_GRAPH_FEATURE_LINES | TEMP_GRAPH_FEATURE_GRADIENTS;
    constexpr uint32_t kTargets =
        kSmall | TEMP_GRAPH_FEATURE_TARGET_LINES | TEMP_GRAPH_FEATURE_TARGET_HISTORY;
    constexpr uint32_t kAxes = kTargets | TEMP_GRAPH_FEATURE_LEGEND | TEMP_GRAPH_FEATURE_Y_AXIS |
                               TEMP_GRAPH_FEATURE_X_AXIS;
    const UiBreakpoint now = helix::widget_size::current_breakpoint();
    const int wn = helix::widget_size::w_normal(now);
    const int ww = helix::widget_size::w_wide(now);
    const int ht = helix::widget_size::h_tall(now);
    struct Row {
        const char* name;
        int w;
        int h;
        UiBreakpoint bp;
        uint32_t flags;
    };
    const Row rows[] = {
        {"below both bands", wn - 1, ht - 1, now, kSmall},
        {"normal width, short", wn, ht - 1, now, kTargets},
        {"tall, narrow", wn - 1, ht, now, kAxes},
        {"tall, just under wide", ww - 1, ht, now, kAxes},
        {"wide, short", ww, ht - 1, now, kTargets},
        {"wide and tall", ww, ht, now, TEMP_GRAPH_ALL_FEATURES},
        // Measured extents: a band is a per-tier number.
        {"Large 1x1 is one row", 107, 141, UiBreakpoint::Large, kSmall},
        {"Micro 1x2 is two rows", 70, 131, UiBreakpoint::Micro, kAxes},
        {"attach() seed, 800x480 2x2", 233, 230, UiBreakpoint::Medium, kAxes},
    };
    for (const auto& row : rows) {
        INFO(row.name << " " << row.w << "x" << row.h);
        CHECK(TempGraphWidget::features_for_size(row.w, row.h, row.bp) == row.flags);
    }
}

// A wrong-typed name drops its entry; a wrong-typed color falls back to the
// palette; well-formed siblings still render.
TEST_CASE("TempGraphWidget: build_series tolerates malformed name/color JSON types",
          "[temp_graph][panel_widget][crash-safety]") {
    TempGraphWidget widget("test_malformed_types");

    nlohmann::json config = {
        {"sensors",
         {
             // Malformed "name": a number, not a string — must be skipped.
             {{"name", 12345}, {"enabled", true}, {"color", 0xFF4444}},
             // Malformed "color": a string, not a number — entry survives with
             // a palette default color.
             {{"name", "heater_bed"}, {"enabled", true}, {"color", "not_a_color"}},
             // A float is not a color either.
             {{"name", "chamber"}, {"enabled", true}, {"color", 1234.0}},
             // Well-formed sibling — must still render.
             {{"name", "extruder"}, {"enabled", true}, {"color", 0x123456}},
         }}};

    widget.set_config(config);

    std::vector<TempGraphSeriesSpec> specs;
    REQUIRE_NOTHROW(specs = TempGraphWidgetTestAccess::build_series(widget));

    std::vector<std::string> names;
    for (const auto& s : specs)
        names.push_back(s.klipper_name);

    // Malformed-name entry dropped entirely.
    REQUIRE(std::find(names.begin(), names.end(), "12345") == names.end());
    // Both well-formed-name entries survive (bad color just falls back to default).
    REQUIRE(std::find(names.begin(), names.end(), "heater_bed") != names.end());
    REQUIRE(std::find(names.begin(), names.end(), "extruder") != names.end());
    // Only a JSON integer is a color; the others take their palette slot. A
    // color outside the palette draws as saved.
    auto color_of = [&](const char* name) {
        return std::find_if(specs.begin(), specs.end(),
                            [&](const auto& s) { return s.klipper_name == name; })
            ->color;
    };
    CHECK(lv_color_eq(color_of("heater_bed"), temp_graph_series_color(0)));
    CHECK(lv_color_eq(color_of("chamber"), temp_graph_series_color(1)));
    CHECK(lv_color_eq(color_of("extruder"), lv_color_hex(0x123456)));
}

namespace {
// RAII guard so a failing REQUIRE in the middle of a test still resets the
// process-static snapshot. Without this, a later test sees stale state.
struct VisibilitySnapshotResetGuard {
    ~VisibilitySnapshotResetGuard() {
        helix::test_access::set_temp_graph_visibility_snapshot(std::nullopt);
    }
};
} // namespace

TEST_CASE("TempGraphWidget: follow_overlay takes the overlay's selection when there is one",
          "[temp_graph][panel_widget][follow]") {
    VisibilitySnapshotResetGuard reset_guard;
    using Names = std::vector<std::string>;
    struct Row {
        const char* name;
        bool follow;
        std::optional<Names> snapshot;
        Names shown; // sorted
    };
    const Row rows[] = {
        {"follow off ignores the snapshot", false, Names{"chamber"}, {"extruder", "heater_bed"}},
        {"follow on shows the snapshot",
         true,
         Names{"chamber", "heater_bed"},
         {"chamber", "heater_bed"}},
        {"follow on, no snapshot yet", true, std::nullopt, {"extruder", "heater_bed"}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test_access::set_temp_graph_visibility_snapshot(row.snapshot);
        TempGraphWidget w("test_follow");
        w.set_config({{"follow_overlay", row.follow},
                      {"sensors",
                       {
                           {{"name", "extruder"}, {"enabled", true}},
                           {{"name", "heater_bed"}, {"enabled", true}},
                           {{"name", "chamber"}, {"enabled", false}},
                       }}});
        Names names;
        for (const auto& spec : TempGraphWidgetTestAccess::build_series(w))
            names.push_back(spec.klipper_name);
        std::sort(names.begin(), names.end());
        CHECK(names == row.shown);
    }
}

TEST_CASE("sensor_display_name maps Klipper names to user-facing labels",
          "[temp_graph][panel_widget][labels]") {
    // Static fallbacks (PrinterTemperatureState may or may not have extruders
    // populated in the global test PrinterState — these labels are derived
    // unconditionally).
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("heater_bed") == "Bed");
    // Every listed kind loses its type prefix; a humidity chip names its chip instead.
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("temperature_sensor mcu_temp") ==
            "Mcu temp");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("bme280 chamber_air") ==
            "Chamber air (BME280)");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("tmc2240 stepper_x") == "Stepper x");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("chamber") == "Chamber");

    // Pre-discovery / no extruder yet known: derived from suffix.
    auto& ps = get_printer_state();
    ps.temperature_state().init_extruders({}); // clear
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("extruder") == "Nozzle");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("extruder1") == "Nozzle 2");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("extruder5") == "Nozzle 6");

    // After discovery: defers to the cached display_name (which itself is
    // sorted/translated). Multi-extruder => "extruder" becomes "Nozzle 1".
    ps.temperature_state().init_extruders({"extruder", "extruder1", "extruder2", "extruder3"});
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("extruder") == "Nozzle 1");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("extruder1") == "Nozzle 2");
    REQUIRE(TempGraphWidgetTestAccess::sensor_display_name("extruder3") == "Nozzle 4");

    // Reset to empty so we don't leak state into other tests.
    ps.temperature_state().init_extruders({});
}

// A dashboard widget attaches before the printer connects, with no extra tools to list. It
// watches extruder_version and rebuilds when discovery names them.
TEST_CASE_METHOD(TempGraphFeatureFixture,
                 "TempGraphWidget attached before discovery gains the nozzles it finds",
                 "[ui][temp_graph][multi_tool][follow_tool]") {
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    auto& queue = helix::ui::UpdateQueue::instance();

    for (const bool saved : {true, false}) {
        CAPTURE(saved);
        ps.temperature_state().init_extruders({});
        queue.drain();

        TempGraphWidget w("temp_graph:test_discovery");
        if (saved) {
            w.set_config({{"sensors",
                           {{{"name", "extruder"}, {"enabled", true}},
                            {{"name", "heater_bed"}, {"enabled", true}}}}});
        }
        lv_obj_t* container = lv_obj_create(screen);
        w.attach(container, screen);
        REQUIRE(TempGraphWidgetTestAccess::has_controller(w));
        CHECK_FALSE(TempGraphWidgetTestAccess::get_config(w).contains("nozzle_tool_override"));

        ps.temperature_state().init_extruders({"extruder", "extruder1", "extruder2"});
        queue.drain();
        lv_timer_handler_safe(); // lv_async_call runs here, outside the queue batch

        std::vector<std::string> names;
        for (const auto& spec : TempGraphWidgetTestAccess::build_series(w))
            names.push_back(spec.klipper_name);
        CHECK(std::count(names.begin(), names.end(), "extruder1") == 1);
        CHECK(std::count(names.begin(), names.end(), "extruder2") == 1);
        CHECK(TempGraphWidgetTestAccess::has_controller(w));
        if (!saved) { // only a fresh config starts following the active tool
            CHECK(helix::json_util::read_field<std::string>(
                      TempGraphWidgetTestAccess::get_config(w), "nozzle_tool_override") == "auto");
        }
        w.detach();
        lv_obj_delete(container);
    }
    ps.temperature_state().init_extruders({});
    queue.drain();
}

TEST_CASE_METHOD(TempGraphFeatureFixture,
                 "TempGraphWidget takes no live samples while its panel is inactive",
                 "[temp_graph][panel_widget]") {
    TempGraphWidget w("test_pause");
    lv_obj_t* container = lv_obj_create(screen);
    lv_obj_set_size(container, 400, 300);
    w.attach(container, screen);
    REQUIRE(TempGraphWidgetTestAccess::controller(w) != nullptr);
    // Attached before its panel shows it (a page off screen, or a rebuild
    // under an overlay): no samples until on_activate().
    CHECK(TempGraphWidgetTestAccess::controller(w)->paused());

    w.on_activate();
    CHECK_FALSE(TempGraphWidgetTestAccess::controller(w)->paused());

    w.on_deactivate();
    CHECK(TempGraphWidgetTestAccess::controller(w)->paused());

    SECTION("a rebuild while shown stays live") {
        w.on_activate();
        w.detach();
        w.attach(container, screen);
        CHECK_FALSE(TempGraphWidgetTestAccess::controller(w)->paused());
    }
    SECTION("a rebuild while hidden stays paused") {
        w.detach();
        w.attach(container, screen);
        CHECK(TempGraphWidgetTestAccess::controller(w)->paused());
    }

    w.detach();
    lv_obj_delete(container);
}

TEST_CASE("TempGraphWidget: default config lists aux heaters but not the chamber's own objects",
          "[temp_graph][panel_widget][heater_generic]") {
    // The chamber is the "chamber" row; its own sensor listed again would plot
    // the chamber twice.
    auto& tsm = sensors::TemperatureSensorManager::instance();
    helix::test::SensorsForget forget;
    tsm.discover(
        helix::test::discovery_of({"temperature_sensor chamber", "heater_generic filament_dryer"}));

    TempGraphWidget widget("test_default_chamber_skip");
    const auto& config = TempGraphWidgetTestAccess::build_default_config(widget);
    std::vector<std::string> names;
    for (const auto& entry : config["sensors"])
        names.push_back(entry["name"].get<std::string>());

    auto has = [&](const char* n) {
        return std::find(names.begin(), names.end(), n) != names.end();
    };
    CHECK(has("heater_generic filament_dryer"));
    CHECK_FALSE(has("temperature_sensor chamber"));
}

// Settings panel: rows are the XML temp_graph_series_row bound to subjects

namespace {

/// A "home" layout holding one temp graph tile, for the settings panel to save into.
/// Puts the layout and the navigation stack back as they were.
struct GraphLayoutScope {
    PanelWidgetConfig& layout = cached_panel_widget_config("home");
    std::vector<PanelWidgetEntry> kept;
    GraphLayoutScope() {
        if (layout.page_count() == 0)
            layout.add_page();
        kept = layout.page_entries(0);
        PanelWidgetEntry entry;
        entry.id = "temp_graph";
        entry.enabled = true;
        layout.page_entries_mut(0) = {entry};
        NavigationManager::instance().init();
    }
    ~GraphLayoutScope() {
        get_temp_graph_settings_overlay().destroy_overlay_ui();
        NavigationManager::instance().deinit_subjects();
        layout.page_entries_mut(0) = kept;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "TempGraphWidget config: one bound row per series, switches and follow save",
                 "[temp_graph][panel_widget][config][rows]") {
    init_widget_registrations(); // the row switches' XML callbacks are registered there
    GraphLayoutScope scope;
    TempGraphWidget widget("temp_graph");
    widget.set_panel_id("home");
    widget.set_config({{"sensors",
                        {
                            {{"name", "extruder"}, {"enabled", true}},
                            {{"name", "heater_bed"}, {"enabled", true}},
                        }}});
    OverlayBase* panel = widget.edit_settings_overlay();
    REQUIRE(panel != nullptr);
    REQUIRE(panel->show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* dialog = panel->get_root();
    REQUIRE(dialog != nullptr);

    lv_obj_t* name0 = lv_obj_find_by_name(dialog, "sensor_name_0");
    lv_obj_t* name1 = lv_obj_find_by_name(dialog, "sensor_name_1");
    REQUIRE(name0 != nullptr);
    REQUIRE(name1 != nullptr);
    CHECK(std::string(lv_label_get_text(name0)) ==
          TempGraphWidgetTestAccess::sensor_display_name("extruder"));
    CHECK(std::string(lv_label_get_text(name1)) == "Bed");
    CHECK(lv_obj_find_by_name(dialog, "sensor_name_2") == nullptr);

    lv_obj_t* sw0 = lv_obj_find_by_name(dialog, "sensor_switch_0");
    lv_obj_t* sw1 = lv_obj_find_by_name(dialog, "sensor_switch_1");
    REQUIRE(sw0 != nullptr);
    REQUIRE(sw1 != nullptr);
    CHECK(lv_obj_has_state(sw0, LV_STATE_CHECKED));
    CHECK(lv_obj_has_state(sw1, LV_STATE_CHECKED));

    // The user turns the bed off and follow on; each is saved as it is made.
    lv_obj_remove_state(sw1, LV_STATE_CHECKED);
    lv_obj_send_event(sw1, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_t* follow = lv_obj_find_by_name(dialog, "follow_switch");
    REQUIRE(follow != nullptr);
    lv_obj_add_state(follow, LV_STATE_CHECKED);
    lv_obj_send_event(follow, LV_EVENT_VALUE_CHANGED, nullptr);

    const auto saved = scope.layout.get_widget_config("temp_graph");
    REQUIRE(saved["sensors"].size() == 2);
    CHECK(saved["sensors"][0]["name"] == "extruder");
    CHECK(saved["sensors"][0]["enabled"] == true);
    CHECK(saved["sensors"][1]["name"] == "heater_bed");
    CHECK(saved["sensors"][1]["enabled"] == false);
    CHECK(saved["follow_overlay"] == true);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "TempGraphWidget config: a second tile's panel shows and saves that tile's rows",
                 "[temp_graph][panel_widget][config][rows]") {
    init_widget_registrations();
    helix::test::KeptOverlayTrees kept; // a closed panel keeps its tree where memory allows
    PanelWidgetConfig& layout = cached_panel_widget_config("home");
    if (layout.page_count() == 0)
        layout.add_page();
    const auto kept_layout = layout.page_entries(0);
    PanelWidgetEntry a;
    a.id = "temp_graph";
    a.enabled = true;
    PanelWidgetEntry b;
    b.id = "temp_graph:2";
    b.enabled = true;
    layout.page_entries_mut(0) = {a, b};
    NavigationManager::instance().init();
    auto& overlay = get_temp_graph_settings_overlay();
    ScopeExit restore([&] {
        overlay.destroy_overlay_ui();
        NavigationManager::instance().deinit_subjects();
        layout.page_entries_mut(0) = kept_layout;
    });
    const nlohmann::json only_nozzle = {{"sensors", {{{"name", "extruder"}, {"enabled", true}}}}};
    const nlohmann::json only_bed = {{"sensors", {{{"name", "heater_bed"}, {"enabled", true}}}}};

    overlay.edit("home", "temp_graph", only_nozzle);
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(500); // the slide-out ends and the closed tree is kept or freed
    helix::ui::UpdateQueue::instance().drain();

    overlay.edit("home", "temp_graph:2", only_bed);
    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);
    lv_obj_t* name0 = lv_obj_find_by_name(root, "sensor_name_0");
    REQUIRE(name0 != nullptr);
    CHECK(std::string(lv_label_get_text(name0)) == "Bed");
    CHECK(lv_obj_find_by_name(root, "sensor_name_1") == nullptr);

    lv_obj_t* sw = lv_obj_find_by_name(root, "sensor_switch_0");
    REQUIRE(sw != nullptr);
    lv_obj_remove_state(sw, LV_STATE_CHECKED);
    lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
    const auto saved_b = layout.get_widget_config("temp_graph:2");
    REQUIRE(saved_b.contains("sensors"));
    CHECK(saved_b["sensors"][0]["name"] == "heater_bed");
    CHECK(saved_b["sensors"][0]["enabled"] == false);
    CHECK_FALSE(layout.get_widget_config("temp_graph").contains("sensors"));
}

// Follow active tool: a toolchanger's graph shows the mounted nozzle

namespace {

/// A three-head toolchanger, each head its own extruder, with T0 mounted.
/// Leaves no tools behind for later cases.
struct ThreeHeadChanger {
    ThreeHeadChanger() {
        auto& ps = get_printer_state();
        ps.init_subjects(false);
        ps.temperature_state().init_extruders({"extruder", "extruder1", "extruder2"});
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(false);
        PrinterDiscovery hw;
        hw.parse_objects(
            nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "extruder",
                                   "extruder1", "extruder2", "heater_bed"}));
        ToolState::instance().init_tools(hw);
        REQUIRE(ToolState::instance().tool_count() == 3);
        mount(0);
    }
    ~ThreeHeadChanger() {
        ToolState::instance().deinit_subjects();
        get_printer_state().temperature_state().init_extruders({});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// The changer reports tool @p n on the carriage; -1 empties it.
    void mount(int n) {
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", n}}}});
        helix::ui::UpdateQueue::instance().drain();
    }
};

/// Whether @p w's graph currently draws series @p klipper_name; false when the
/// widget has no such series.
bool series_visible(const TempGraphWidget& w, const std::string& klipper_name) {
    const auto* controller = TempGraphWidgetTestAccess::controller(w);
    REQUIRE(controller != nullptr);
    const SeriesId id = controller->series_id_for(klipper_name);
    if (id == SeriesId::None)
        return false;
    const auto* meta = helix::temp_graph::detail::find_meta_by_id(controller->graph(), id);
    REQUIRE(meta != nullptr);
    return meta->visible;
}

} // namespace

TEST_CASE_METHOD(TempGraphFeatureFixture,
                 "TempGraphWidget follows the active tool on a toolchanger by default",
                 "[temp_graph][panel_widget][follow_tool]") {
    ThreeHeadChanger changer;
    TempGraphWidget w("temp_graph:test_follow_tool");
    lv_obj_t* container = lv_obj_create(screen);
    w.attach(container, screen);

    // A fresh config on a multi-tool printer follows the active tool.
    CHECK(helix::json_util::read_field<std::string>(TempGraphWidgetTestAccess::get_config(w),
                                                    "nozzle_tool_override") == "auto");

    // Every nozzle keeps a series of its own; only the mounted one draws.
    CHECK(series_visible(w, "extruder"));
    CHECK_FALSE(series_visible(w, "extruder1"));
    CHECK_FALSE(series_visible(w, "extruder2"));
    CHECK(series_visible(w, "heater_bed"));

    // A tool change swaps which nozzle draws.
    changer.mount(2);
    CHECK_FALSE(series_visible(w, "extruder"));
    CHECK_FALSE(series_visible(w, "extruder1"));
    CHECK(series_visible(w, "extruder2"));
    CHECK(series_visible(w, "heater_bed"));

    // An empty carriage keeps the last tool's line.
    changer.mount(-1);
    CHECK(series_visible(w, "extruder2"));
    CHECK_FALSE(series_visible(w, "extruder"));

    w.detach();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "TempGraphWidget config panel switches following the active tool on and off",
                 "[temp_graph][panel_widget][config][follow_tool]") {
    init_widget_registrations();
    ThreeHeadChanger changer;
    GraphLayoutScope scope;

    TempGraphWidget widget("temp_graph");
    widget.set_panel_id("home");
    widget.set_config({{"nozzle_tool_override", "auto"},
                       {"sensors",
                        {{{"name", "extruder"}, {"enabled", true}},
                         {{"name", "extruder1"}, {"enabled", false}},
                         {{"name", "extruder2"}, {"enabled", true}},
                         {{"name", "heater_bed"}, {"enabled", true}}}}});
    lv_obj_t* container = lv_obj_create(test_screen());
    widget.attach(container, test_screen());
    // Following: only the mounted T0 draws, though extruder2's switch is on.
    REQUIRE(series_visible(widget, "extruder"));
    REQUIRE_FALSE(series_visible(widget, "extruder2"));

    const auto open_panel = [&]() {
        OverlayBase* panel = widget.edit_settings_overlay();
        REQUIRE(panel != nullptr);
        REQUIRE(panel->show(test_screen()));
        helix::ui::UpdateQueue::instance().drain();
        return panel->get_root();
    };
    // The tile takes the saved config as the home screen comes back.
    const auto flip = [&](lv_obj_t* dialog, bool follow) {
        lv_obj_t* sw = lv_obj_find_by_name(dialog, "follow_tool_switch");
        REQUIRE(sw != nullptr);
        if (follow)
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        else
            lv_obj_remove_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        widget.set_config(scope.layout.get_widget_config("temp_graph"));
        widget.detach();
        widget.attach(container, test_screen());
    };

    // Two or more nozzles: the row shows, on as the config has it, and the
    // nozzles' own switches are overridden while it is; the bed's is not.
    lv_obj_t* dialog = open_panel();
    lv_obj_t* row = lv_obj_find_by_name(dialog, "follow_tool_row");
    REQUIRE(row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));
    CHECK(lv_obj_has_state(lv_obj_find_by_name(dialog, "follow_tool_switch"), LV_STATE_CHECKED));
    CHECK(lv_obj_has_state(lv_obj_find_by_name(dialog, "sensor_switch_0"), LV_STATE_DISABLED));
    CHECK_FALSE(
        lv_obj_has_state(lv_obj_find_by_name(dialog, "sensor_switch_3"), LV_STATE_DISABLED));

    // Off: the nozzles' switches decide, at once.
    flip(dialog, false);
    CHECK(series_visible(widget, "extruder"));
    CHECK_FALSE(series_visible(widget, "extruder1"));
    CHECK(series_visible(widget, "extruder2"));

    // Back on: the mounted tool alone again.
    get_temp_graph_settings_overlay().destroy_overlay_ui();
    dialog = open_panel();
    CHECK_FALSE(
        lv_obj_has_state(lv_obj_find_by_name(dialog, "sensor_switch_0"), LV_STATE_DISABLED));
    flip(dialog, true);
    CHECK(series_visible(widget, "extruder"));
    CHECK_FALSE(series_visible(widget, "extruder2"));

    widget.detach();
}
