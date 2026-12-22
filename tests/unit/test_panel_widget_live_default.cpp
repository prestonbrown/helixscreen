// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_panel_widget_live_default.cpp
 * @brief An unedited default home layout follows the printer's capabilities.
 *
 * Every case drives PanelWidgetManager::populate_widgets() on a measured grid
 * container, with the capability subjects the shipped default_layout.json
 * consults pinned, and changes a capability the way discovery does: by setting
 * its subject and letting the gate observers' queued rebuild run. The spool
 * slot of the medium table is the probe throughout: with `ams_slot_count` at 0
 * it seats led and filament, with an AMS it seats the `ams` tile 2x1 and
 * passes over both.
 */

#include "ui_panel_home.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/breadcrumb_capture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/failing_discovery_client.h"
#include "../test_helpers/home_panel_test_access.h"
#include "../test_helpers/moonraker_client_test_access.h"
#include "../test_helpers/page_default_record.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_config_write_counter.h"
#include "../test_helpers/scoped_int_subject.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "ams_state.h"
#include "config.h"
#include "connection_state.h"
#include "core/data_root_resolver.h"
#include "core/update_queue.h"
#include "default_layout_resolver.h"
#include "grid_edit_mode.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "moonraker_api.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "runtime_config.h"
#include "scope_exit.h"
#include "session_wiring.h"
#include "src/ui/panel_widgets/print_status_widget.h"
#include "standard_macros.h"
#include "theme_manager.h"
#include "tool_state.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::has_page_default;
using helix::test::page_arrangement_hash;
using helix::test::page_default;

using namespace helix;
using helix::test::ScopedIntSubject;

namespace {

constexpr int kConnected = static_cast<int>(ConnectionState::CONNECTED);
constexpr int kDisconnected = static_cast<int>(ConnectionState::DISCONNECTED);
constexpr int kReady = static_cast<int>(KlippyState::READY);
constexpr int kStartup = static_cast<int>(KlippyState::STARTUP);

/// A panel resolution and the measured home content box at it.
struct Geometry {
    const char* name;
    int panel_w, panel_h;
    int content_w, content_h;
    UiBreakpoint bp;
    int cols, rows;
};

// The 800x480 home content box is a 12x8 grid; 600 wide at the same tier is a
// 10x8 one, the grid a UI scale or a narrower panel gives the medium table.
constexpr Geometry kMedium12x8{"medium 12x8", 800, 480, 710, 466, UiBreakpoint::Medium, 12, 8};
constexpr Geometry kMedium10x8{"medium 10x8", 800, 480, 600, 466, UiBreakpoint::Medium, 10, 8};

/// Forces mock backends: NetworkWidget's attach() otherwise builds the real
/// platform WiFi backend against this machine's state.
struct TestModeGuard {
    RuntimeConfig* rc;
    bool prev;
    explicit TestModeGuard(RuntimeConfig* r) : rc(r), prev(r->test_mode) {
        rc->test_mode = true;
    }
    ~TestModeGuard() {
        rc->test_mode = prev;
    }
};

class LiveDefaultFixture : public LVGLUITestFixture {
  public:
    LiveDefaultFixture() : test_mode_(get_runtime_config()) {
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(false);
        ToolTopology topo;
        topo.tool_count = 1;
        topo.active_tool = 0;
        ToolState::instance().set_ams_topology(topo);
        state().temperature_state().init_extruders({"extruder"});
        if (lv_xml_get_subject(nullptr, "ams_slot_count") == nullptr) {
            AmsState::instance().init_subjects(true);
        }
        helix::ui::UpdateQueue::instance().drain();
    }

    ~LiveDefaultFixture() override {
        auto& mgr = PanelWidgetManager::instance();
        for (const auto& id : panels_) {
            PanelWidgetManager::clear_gate_observers(id);
            mgr.clear_panel_config(id);
        }
        ToolState::instance().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        res_.reset();
        if (lv_display_t* d = lv_display_get_default()) {
            theme_manager_refresh_layout_constants(d);
        }
    }

    /// Pin every subject the shipped table consults: no AMS, an LED, a
    /// filament sensor, nothing else, and a READY, discovered printer.
    void pin_capabilities(int ams_slots) {
        pin("ams_slot_count", ams_slots);
        pin("home_dryer_available", 0);
        pin("printer_has_chamber", 0);
        pin("printer_is_enclosed", 0);
        pin("led_controllable", 1);
        pin("filament_sensor_count", 1);
        pin("printer_has_spoolman", 0);
        pin("printer_connection_state", kConnected);
        pin("klippy_state", kReady);
        pin("printer_hardware_discovered", 1);
    }

    void pin(const char* name, int value) {
        pins_.push_back(std::make_unique<ScopedIntSubject>(name, value));
    }

    /// Set a subject the way discovery does. The gate observers queue their
    /// rebuild; run_rebuild() runs it.
    static void set(const char* name, int value) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, value);
    }

    void use_geometry(const Geometry& g) {
        lv_display_t* disp = lv_display_get_default();
        REQUIRE(disp != nullptr);
        res_.reset();
        res_ = std::make_unique<ScopedResolution>(disp, g.panel_w, g.panel_h);
        theme_manager_refresh_layout_constants(disp);
        lv_subject_t* bp_subj = theme_manager_get_breakpoint_subject();
        REQUIRE(bp_subj != nullptr);
        REQUIRE(lv_subject_get_int(bp_subj) == static_cast<int>(g.bp));
        const GridDimensions dims = GridLayout::get_dimensions(g.bp, g.content_w, g.content_h);
        REQUIRE(dims.cols == g.cols);
        REQUIRE(dims.rows == g.rows);
        container_ = make_container(g.content_w, g.content_h);
    }

    lv_obj_t* make_container(int content_w, int content_h) {
        lv_obj_t* c = lv_obj_create(test_screen());
        lv_obj_set_size(c, content_w, content_h);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_set_style_border_width(c, 0, 0);
        lv_obj_set_scrollable(c, false);
        return c;
    }

    /// A panel id with no saved layout, so it loads as a fresh default.
    std::string fresh_panel(const std::string& id) {
        Config* cfg = Config::get_instance();
        cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + id, nlohmann::json());
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config(id).mark_dirty();
        mgr.clear_panel_config(id);
        if (std::find(panels_.begin(), panels_.end(), id) == panels_.end()) {
            panels_.push_back(id);
        }
        return id;
    }

    void populate(const std::string& panel) {
        PanelWidgetManager::instance().populate_widgets(panel, container_, 0);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_obj_update_layout(container_);
    }

    /// Observe the panel's gates; the rebuild repopulates this container.
    void observe_gates(const std::string& panel) {
        PanelWidgetManager::instance().setup_gate_observers(panel, [this, panel]() {
            ++rebuilds;
            populate(panel);
        });
        run_rebuild(); // the registration itself fires every observer once
        rebuilds = 0;
    }

    void run_rebuild() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Let a save held by save_soon() come due.
    void settle_saves() {
        process_lvgl(static_cast<int>(PanelWidgetConfig::kSaveSettleMs) + 100);
    }

    PanelWidgetConfig& config(const std::string& panel) {
        return PanelWidgetManager::instance().get_widget_config(panel);
    }

    const PanelWidgetEntry* entry(const std::string& panel, const char* id) {
        for (const auto& e : config(panel).page_entries(0)) {
            if (e.id == id) {
                return &e;
            }
        }
        return nullptr;
    }

    bool placed(const std::string& panel, const char* id) {
        const auto* e = entry(panel, id);
        return e && e->is_placed();
    }

    /// The tile LVGL lays out for @p id, at the cell and span it renders at.
    void check_tile(const char* id, int col, int row, int colspan, int rowspan) {
        lv_obj_t* obj = lv_obj_find_by_name(container_, id);
        if (obj == nullptr) {
            FAIL_CHECK("widget '" << id << "' missing from the grid");
            return;
        }
        CAPTURE(id, col, row, colspan, rowspan);
        CHECK(lv_obj_get_style_grid_cell_column_pos(obj, LV_PART_MAIN) == col);
        CHECK(lv_obj_get_style_grid_cell_row_pos(obj, LV_PART_MAIN) == row);
        CHECK(lv_obj_get_style_grid_cell_column_span(obj, LV_PART_MAIN) == colspan);
        CHECK(lv_obj_get_style_grid_cell_row_span(obj, LV_PART_MAIN) == rowspan);
    }

    /// The spool slot holds the AMS tile, and its other candidates are off.
    void check_ams_slot(const std::string& panel) {
        const auto* ams = entry(panel, "ams");
        REQUIRE(ams != nullptr);
        CHECK(ams->is_placed());
        CHECK(ams->col == 4);
        CHECK(ams->row == 2);
        CHECK(ams->colspan == 4);
        CHECK(ams->rowspan == 2);
        check_tile("ams", 4, 2, 4, 2);
        CHECK_FALSE(entry(panel, "filament")->enabled);
        CHECK_FALSE(entry(panel, "led")->enabled);
        CHECK(lv_obj_find_by_name(container_, "filament") == nullptr);
    }

    /// The spool slot holds led and filament, and the AMS is off.
    void check_env_fil_slot(const std::string& panel) {
        CHECK_FALSE(entry(panel, "ams")->enabled);
        CHECK(lv_obj_find_by_name(container_, "ams") == nullptr);
        CHECK(placed(panel, "led"));
        CHECK(placed(panel, "filament"));
        check_tile("filament", 6, 2, 2, 2);
        check_tile("led", 4, 2, 2, 2);
    }

    /// Every enabled widget on the main page holds a cell.
    void check_none_enabled_unplaced(const std::string& panel) {
        for (const auto& e : config(panel).page_entries(0)) {
            if (e.enabled) {
                INFO("'" << e.id << "' is enabled with no cell");
                CHECK(e.has_grid_position());
            }
        }
    }

    /// Move two placed widgets onto each other's cells, as edit mode or
    /// `ctl home` does.
    void swap_temperatures(const std::string& panel) {
        const PanelWidgetEntry nozzle = *entry(panel, "temperature");
        const PanelWidgetEntry bed = *entry(panel, "bed_temperature");
        REQUIRE(nozzle.is_placed());
        REQUIRE(bed.is_placed());
        auto& cfg = config(panel);
        cfg.place_entry("temperature", 0, bed.col, bed.row, bed.colspan, bed.rowspan);
        cfg.place_entry("bed_temperature", 0, nozzle.col, nozzle.row, nozzle.colspan,
                        nozzle.rowspan);
        cfg.save();
    }

    nlohmann::json saved_node(const std::string& panel) {
        Config* cfg = Config::get_instance();
        return cfg->get<nlohmann::json>(cfg->df() + "panel_widgets/" + panel, nlohmann::json());
    }

    int rebuilds = 0;

  protected:
    TestModeGuard test_mode_;
    std::unique_ptr<ScopedResolution> res_;
    lv_obj_t* container_ = nullptr;
    std::vector<std::unique_ptr<ScopedIntSubject>> pins_;
    std::vector<std::string> panels_;
};

/// Drops the gate observers before the pinned subjects are put back.
struct GateObserverScope {
    std::string panel;
    ~GateObserverScope() {
        PanelWidgetManager::clear_gate_observers(panel);
    }
};

} // namespace

TEST_CASE_METHOD(LiveDefaultFixture, "live default: an AMS discovered after READY takes the slot",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    require_font_tokens_distinct();
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_k2_race");

    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    check_env_fil_slot(panel);

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    REQUIRE(rebuilds >= 1);
    check_ams_slot(panel);
    CHECK(config(panel).is_unedited_default());
    check_none_enabled_unplaced(panel);

    // And back: the backend going away again is a capability change too.
    set("ams_slot_count", 0);
    run_rebuild();
    check_env_fil_slot(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture, "live default: a moved widget makes the layout the user's",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_moved");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());

    swap_temperatures(panel);
    REQUIRE_FALSE(config(panel).is_unedited_default());
    const auto before = config(panel).page_entries(0);

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    REQUIRE(rebuilds >= 1);
    CHECK_FALSE(entry(panel, "ams")->is_placed());
    CHECK(placed(panel, "filament"));
    CHECK(placed(panel, "led"));
    CHECK(config(panel).page_entries(0) == before);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: per-widget config keeps it live and survives a re-resolve",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_led_config");
    populate(panel);
    REQUIRE(placed(panel, "led"));

    const nlohmann::json strip{{"strip", "neopixel chamber"}};
    config(panel).set_widget_config("led", strip);
    CHECK(config(panel).is_unedited_default());

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    check_ams_slot(panel);
    CHECK(config(panel).get_widget_config("led") == strip);

    set("ams_slot_count", 0);
    run_rebuild();
    check_env_fil_slot(panel);
    CHECK(config(panel).get_widget_config("led") == strip);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a default block whose hash no longer matches stays put",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_stale_hash");
    populate(panel);
    config(panel).flush_pending_save();

    // An older build moved a widget and kept the default block it could not
    // read, so the block's hash describes an arrangement that is gone.
    Config* cfg = Config::get_instance();
    const std::string path = cfg->df() + "panel_widgets/" + panel;
    nlohmann::json node = saved_node(panel);
    REQUIRE(has_page_default(node));
    for (auto& w : node["pages"][0]["widgets"]) {
        if (w["id"] == "notifications") {
            w["row"] = w["row"].get<int>() + 2;
        }
    }
    cfg->set<nlohmann::json>(path, node);
    config(panel).mark_dirty();
    REQUIRE_FALSE(config(panel).is_unedited_default());
    REQUIRE_FALSE(config(panel).default_signature().empty());

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    CHECK_FALSE(entry(panel, "ams")->is_placed());
    CHECK(placed(panel, "filament"));
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: nothing re-resolves until the printer is connected and READY",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_not_ready");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());

    GateObserverScope scope{panel};
    observe_gates(panel);

    SECTION("disconnected") {
        set("printer_connection_state", kDisconnected);
        set("ams_slot_count", 4);
        run_rebuild();
        CHECK_FALSE(entry(panel, "ams")->is_placed());
        CHECK(placed(panel, "filament"));
        CHECK_FALSE(PanelWidgetManager::instance().refresh_live_default(panel));
    }
    SECTION("connected, Klipper starting up") {
        set("klippy_state", kStartup);
        set("ams_slot_count", 4);
        run_rebuild();
        CHECK_FALSE(entry(panel, "ams")->is_placed());
        CHECK(placed(panel, "filament"));

        // READY arriving with nothing else changing is what applies it.
        rebuilds = 0;
        set("klippy_state", kReady);
        run_rebuild();
        CHECK(rebuilds >= 1);
        check_ams_slot(panel);
    }
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: each new signature saves once and an unchanged one writes nothing",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_saves");
    populate(panel);
    GateObserverScope scope{panel};
    observe_gates(panel);
    settle_saves();

    // A gate the table never consults: its flips rebuild the panel but cannot
    // change the signature.
    const auto consulted =
        helix::layout::subjects_named_by(*PanelWidgetConfig::load_default_table());
    std::string unconsulted;
    for (const auto& def : get_all_widget_defs()) {
        if (def.hardware_gate_subject &&
            std::find(consulted.begin(), consulted.end(), def.hardware_gate_subject) ==
                consulted.end() &&
            lv_xml_get_subject(nullptr, def.hardware_gate_subject) != nullptr) {
            unconsulted = def.hardware_gate_subject;
            break;
        }
    }
    REQUIRE_FALSE(unconsulted.empty());
    pin(unconsulted.c_str(), 0);
    run_rebuild();
    settle_saves();

    const std::string first_signature = config(panel).default_signature();
    std::set<std::string> signatures{first_signature};
    for (int flip = 1; flip <= 10; ++flip) {
        const int before = writes.writes();
        set("ams_slot_count", flip % 2 == 1 ? 4 : 0);
        run_rebuild();
        settle_saves();
        INFO("flip " << flip);
        CHECK(writes.writes() - before == 1);
        signatures.insert(config(panel).default_signature());
    }
    CHECK(signatures.size() == 2);
    CHECK(config(panel).default_signature() == first_signature);

    const int before = writes.writes();
    set(unconsulted.c_str(), 1);
    run_rebuild();
    set(unconsulted.c_str(), 0);
    run_rebuild();
    PanelWidgetManager::instance().populate_widgets(panel, container_, 0);
    settle_saves();
    CHECK(writes.writes() == before);
    CHECK(config(panel).default_signature() == first_signature);
}

TEST_CASE_METHOD(LiveDefaultFixture, "live default: Reset after an edit makes it live again",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_reset");
    populate(panel);
    swap_temperatures(panel);
    REQUIRE_FALSE(config(panel).is_unedited_default());

    config(panel).reset_to_defaults();
    config(panel).save();
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    REQUIRE_FALSE(config(panel).default_signature().empty());

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    check_ams_slot(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a READY grid lets go of the default table, and Reset still "
                 "resolves it",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_release");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());

    // Nothing holds the parse once the grid is built: the next load reads the file.
    const int reads = PanelWidgetConfig::default_table_reads();
    PanelWidgetConfig::load_default_table();
    CHECK(PanelWidgetConfig::default_table_reads() == reads + 1);

    // A gate rebuild re-resolves before it repopulates, and lets go there too.
    PanelWidgetManager::instance().refresh_live_default(panel);
    const int refreshed = PanelWidgetConfig::default_table_reads();
    PanelWidgetConfig::load_default_table();
    CHECK(PanelWidgetConfig::default_table_reads() == refreshed + 1);
    PanelWidgetConfig::release_cached_tables();

    swap_temperatures(panel);
    REQUIRE_FALSE(config(panel).is_unedited_default());
    config(panel).reset_to_defaults();
    config(panel).save();
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    check_env_fil_slot(panel);

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    check_ams_slot(panel);
}

/// True when @p node places @p id on its first page.
bool node_places(const nlohmann::json& node, const char* id) {
    if (!node.contains("pages") || node["pages"].empty()) {
        return false;
    }
    for (const auto& w : node["pages"][0]["widgets"]) {
        if (w.value("id", std::string{}) == id && w.value("enabled", false) &&
            w.value("col", -1) >= 0) {
            return true;
        }
    }
    return false;
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a printer switch resolves the new printer once it is READY",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    Config* cfg = Config::get_instance();
    std::string& active = ConfigTestAccess::active_printer_id(*cfg);
    const std::string saved_active = active;
    helix::ScopeExit restore_active([&] { active = saved_active; });

    // Printer A has an AMS.
    const std::string panel = "live_default_switch";
    active = "live_default_printer_a";
    fresh_panel(panel);
    populate(panel);
    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    check_ams_slot(panel);
    config(panel).flush_pending_save();
    const std::string path_a = cfg->df() + "panel_widgets/" + panel;
    const nlohmann::json node_a = cfg->get<nlohmann::json>(path_a, nlohmann::json());
    REQUIRE(has_page_default(node_a));
    REQUIRE(node_places(node_a, "ams"));

    // The retarget: the link drops and every cached layout reloads from the new
    // printer's path while A's capabilities are still in the subjects.
    set("printer_connection_state", kDisconnected);
    run_rebuild();
    active = "live_default_printer_b";
    fresh_panel(panel);
    PanelWidgetManager::instance().clear_all_panel_configs();
    const std::string path_b = cfg->df() + "panel_widgets/" + panel;
    REQUIRE(config(panel).has_pending_anchors());
    const int before = writes.writes();

    populate(panel);
    // Shown from what the subjects hold, and left pending and unsaved.
    check_ams_slot(panel);
    CHECK(config(panel).has_pending_anchors());
    CHECK(config(panel).is_unedited_default());
    settle_saves();
    CHECK(writes.writes() == before);
    {
        // Nothing of B's layout reaches the disk before READY: a default built
        // now could carry A's capability values.
        const nlohmann::json node_b = cfg->get<nlohmann::json>(path_b, nlohmann::json());
        INFO(node_b.dump());
        CHECK_FALSE(has_page_default(node_b));
        CHECK_FALSE(node_b.contains("pages"));
    }

    // B's own values arrive before it is READY: shown, still not written.
    set("ams_slot_count", 0);
    run_rebuild();
    check_env_fil_slot(panel);
    CHECK(config(panel).has_pending_anchors());
    settle_saves();
    CHECK(writes.writes() == before);

    set("printer_connection_state", kConnected);
    run_rebuild();
    check_env_fil_slot(panel);
    CHECK_FALSE(config(panel).has_pending_anchors());
    settle_saves();
    CHECK(writes.writes() - before == 1);

    CHECK(cfg->get<nlohmann::json>(path_a, nlohmann::json()) == node_a);
    const nlohmann::json node_b = cfg->get<nlohmann::json>(path_b, nlohmann::json());
    REQUIRE(has_page_default(node_b));
    const std::string sig_b = page_default(node_b)["signature"];
    CHECK(sig_b.find("ams_slot_count=0") != std::string::npos);
    CHECK(sig_b != page_default(node_a)["signature"]);
    CHECK_FALSE(node_places(node_b, "ams"));
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: an offline grid change shows the new grid and writes at READY",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_offline_grid");
    populate(panel);
    config(panel).flush_pending_save();
    const nlohmann::json node_12 = saved_node(panel);
    REQUIRE(node_12.value("grid", std::string{}) == "12x8");
    REQUIRE_FALSE(config(panel).has_pending_anchors());

    set("printer_connection_state", kDisconnected);
    const int before = writes.writes();
    container_ = make_container(kMedium10x8.content_w, kMedium10x8.content_h);
    populate(panel);
    CHECK(config(panel).grid_signature() == "10x8");
    CHECK(config(panel).has_pending_anchors());
    CHECK(config(panel).is_unedited_default());
    check_none_enabled_unplaced(panel);
    settle_saves();
    CHECK(writes.writes() == before);
    CHECK(saved_node(panel) == node_12);

    // Another offline populate on the same grid changes nothing.
    PanelWidgetManager::instance().populate_widgets(panel, container_, 0);
    settle_saves();
    CHECK(writes.writes() == before);

    set("printer_connection_state", kConnected);
    populate(panel);
    settle_saves();
    CHECK(writes.writes() - before == 1);
    CHECK_FALSE(config(panel).has_pending_anchors());
    CHECK(config(panel).default_signature().find("|10|8|") != std::string::npos);
    const nlohmann::json node_10 = saved_node(panel);
    CHECK(node_10.value("grid", std::string{}) == "10x8");
    CHECK_FALSE(node_10.contains("parked_grids"));
}

TEST_CASE_METHOD(
    LiveDefaultFixture,
    "live default: an added widget freezes the page, a new page leaves it live, and retained "
    "entries survive",
    "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_freeze");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    auto& mgr = PanelWidgetManager::instance();

    SECTION("a new page") {
        // The layout as a whole is the user's now, but page 0 is still the
        // table's arrangement and keeps following it.
        REQUIRE(config(panel).add_page() == 1);
        CHECK_FALSE(config(panel).is_unedited_default());
        CHECK(config(panel).page_is_unedited(0));
        CHECK_FALSE(config(panel).page_is_unedited(1));
        set("ams_slot_count", 4);
        CHECK(mgr.refresh_live_default(panel));
        CHECK(entry(panel, "ams")->is_placed());
        CHECK(config(panel).page_entries(1).empty());
    }
    SECTION("a plugin widget placed from the catalog") {
        RuntimeWidgetDef def;
        def.id = "live_default-plug_tile";
        def.display_name = "Plug";
        def.icon = "puzzle_outline";
        helix::ScopeExit unregister(
            [] { unregister_runtime_widget_def("live_default-plug_tile"); });
        REQUIRE(register_runtime_widget_def(def));
        REQUIRE(config(panel).place_entry("live_default-plug_tile", 0, 0, 0, 2, 2) >= 0);
        CHECK_FALSE(config(panel).is_unedited_default());
        set("ams_slot_count", 4);
        CHECK_FALSE(mgr.refresh_live_default(panel));
        CHECK_FALSE(entry(panel, "ams")->is_placed());
    }
    SECTION("an unplaced retained entry rides through a re-resolve") {
        config(panel).flush_pending_save();
        Config* cfg = Config::get_instance();
        nlohmann::json node = saved_node(panel);
        const nlohmann::json retained{{"id", "absent-plugin_tile"},
                                      {"enabled", false},
                                      {"col", -1},
                                      {"row", -1},
                                      {"colspan", 2},
                                      {"rowspan", 2}};
        node["pages"][0]["widgets"].push_back(retained);
        cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel, node);
        config(panel).mark_dirty();
        REQUIRE(config(panel).is_unedited_default());
        REQUIRE(config(panel).pages()[0].retained.size() == 1);

        set("ams_slot_count", 4);
        CHECK(mgr.refresh_live_default(panel));
        CHECK(entry(panel, "ams")->is_placed());
        REQUIRE(config(panel).pages()[0].retained.size() == 1);
        CHECK(config(panel).pages()[0].retained[0] == retained);
        config(panel).flush_pending_save();
        const nlohmann::json saved = saved_node(panel);
        const auto& widgets = saved["pages"][0]["widgets"];
        INFO(saved.dump());
        CHECK(std::any_of(widgets.begin(), widgets.end(),
                          [&](const nlohmann::json& w) { return w == retained; }));
    }
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: crash-loop safe mode re-resolves what it shows and writes nothing",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedRuntimeConfig runtime;
    get_runtime_config()->crash_loop_safe_mode = true;
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_safe_mode");
    populate(panel);
    check_env_fil_slot(panel);

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 4);
    run_rebuild();
    check_ams_slot(panel);
    settle_saves();
    CHECK(writes.writes() == 0);
}

TEST_CASE_METHOD(
    LiveDefaultFixture,
    "live default: a grid change re-resolves an unedited default and parks an edited one",
    "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;

    SECTION("unedited: resolved for the new grid") {
        const std::string panel = fresh_panel("live_default_grid_unedited");
        populate(panel);
        REQUIRE(config(panel).grid_signature() == "12x8");

        container_ = make_container(kMedium10x8.content_w, kMedium10x8.content_h);
        populate(panel);
        CHECK(config(panel).grid_signature() == "10x8");
        CHECK(config(panel).is_unedited_default());
        CHECK(config(panel).default_signature().find("|10|8|") != std::string::npos);
        check_none_enabled_unplaced(panel);
        for (const auto& e : config(panel).page_entries(0)) {
            if (e.is_placed()) {
                CAPTURE(e.id);
                lv_obj_t* tile = lv_obj_find_by_name(container_, e.id.c_str());
                REQUIRE(tile != nullptr);
                CHECK(lv_obj_get_style_grid_cell_column_pos(tile, LV_PART_MAIN) == e.col);
                CHECK(lv_obj_get_style_grid_cell_row_pos(tile, LV_PART_MAIN) == e.row);
            }
        }
        config(panel).flush_pending_save();
        const nlohmann::json node = saved_node(panel);
        CHECK_FALSE(node.contains("parked_grids"));
    }
    SECTION("edited: parked and ported as before") {
        const std::string panel = fresh_panel("live_default_grid_edited");
        populate(panel);
        swap_temperatures(panel);
        REQUIRE_FALSE(config(panel).is_unedited_default());

        container_ = make_container(kMedium10x8.content_w, kMedium10x8.content_h);
        populate(panel);
        CHECK(config(panel).grid_signature() == "10x8");
        CHECK(config(panel).default_signature().empty());
        const nlohmann::json node = saved_node(panel);
        REQUIRE(node.contains("parked_grids"));
        CHECK(node["parked_grids"].contains("12x8"));
    }
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: an auto-placed widget does not make a fresh default the user's",
                 "[live_default]") {
    // On 10 columns the spool slot's 4-wide AMS tile runs off the grid, so the
    // first populate auto-places it and writes the position back.
    use_geometry(kMedium10x8);
    pin_capabilities(4);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_auto_placed");
    populate(panel);
    REQUIRE(placed(panel, "ams"));
    CHECK(config(panel).is_unedited_default());
    check_none_enabled_unplaced(panel);
    config(panel).flush_pending_save();
    {
        const nlohmann::json node = saved_node(panel);
        REQUIRE(has_page_default(node));
        CHECK(page_default(node)["hash"] == page_arrangement_hash(node));
    }

    GateObserverScope scope{panel};
    observe_gates(panel);
    set("ams_slot_count", 0);
    run_rebuild();
    CHECK_FALSE(entry(panel, "ams")->enabled);
    CHECK(placed(panel, "filament"));
    CHECK(config(panel).is_unedited_default());
    check_none_enabled_unplaced(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: every tier seats each enabled widget before and after a flip",
                 "[live_default]") {
    const Geometry geometries[] = {
        {"micro 12x8", 480, 272, 430, 264, UiBreakpoint::Micro, 12, 8},
        {"tiny 10x8", 480, 320, 418, 312, UiBreakpoint::Tiny, 10, 8},
        kMedium12x8,
        kMedium10x8,
        {"large 16x10", 1024, 600, 904, 584, UiBreakpoint::Large, 16, 10},
    };
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    int n = 0;
    for (const auto& g : geometries) {
        for (int ams : {0, 4}) {
            INFO(g.name << ", ams_slot_count " << ams);
            use_geometry(g);
            set("ams_slot_count", ams);
            const std::string panel = fresh_panel("live_default_tier_" + std::to_string(n++));
            populate(panel);
            CHECK(config(panel).is_unedited_default());
            check_none_enabled_unplaced(panel);

            set("ams_slot_count", ams == 0 ? 4 : 0);
            populate(panel);
            CHECK(config(panel).is_unedited_default());
            check_none_enabled_unplaced(panel);
        }
    }
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: an open edit session keeps the arrangement still",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    require_font_tokens_distinct();
    pin_capabilities(0);
    const std::string panel = fresh_panel("live_default_edit_session");

    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    check_env_fil_slot(panel);

    config(panel).set_edit_session_open(true);
    set("ams_slot_count", 4);
    populate(panel);
    check_env_fil_slot(panel);
    CHECK(config(panel).is_unedited_default());

    config(panel).set_edit_session_open(false);
    populate(panel);
    check_ams_slot(panel);
    CHECK(config(panel).is_unedited_default());
}

namespace {
// struct stat names its timespec fields st_atim/st_mtim on Linux and
// st_atimespec/st_mtimespec on macOS.
timespec stat_atime(const struct stat& s) {
#ifdef __APPLE__
    return s.st_atimespec;
#else
    return s.st_atim;
#endif
}
timespec stat_mtime(const struct stat& s) {
#ifdef __APPLE__
    return s.st_mtimespec;
#else
    return s.st_mtim;
#endif
}
} // namespace

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: the default table is parsed once per file stamp",
                 "[live_default]") {
    const std::string path = helix::find_readable("default_layout.json");
    REQUIRE_FALSE(path.empty());
    struct stat before {};
    REQUIRE(::stat(path.c_str(), &before) == 0);
    auto restore = helix::ScopeExit([&]() {
        struct timespec times[2] = {stat_atime(before), stat_mtime(before)};
        ::utimensat(AT_FDCWD, path.c_str(), times, 0);
    });

    PanelWidgetConfig::load_default_table();
    const int reads = PanelWidgetConfig::default_table_reads();
    const auto table = PanelWidgetConfig::load_default_table();
    PanelWidgetConfig::load_default_table();
    CHECK(PanelWidgetConfig::default_table_reads() == reads);
    CHECK(table->is_object());

    struct timespec bumped[2] = {stat_atime(before), stat_mtime(before)};
    bumped[1].tv_sec += 7;
    REQUIRE(::utimensat(AT_FDCWD, path.c_str(), bumped, 0) == 0);
    PanelWidgetConfig::load_default_table();
    CHECK(PanelWidgetConfig::default_table_reads() == reads + 1);
    PanelWidgetConfig::load_default_table();
    CHECK(PanelWidgetConfig::default_table_reads() == reads + 1);
}

TEST_CASE("live default: the gate observers also watch a preset seed's subjects",
          "[live_default][preset]") {
    const nlohmann::json overlay = {
        {"candidate_lists",
         {{"FIL", {{{"id", "filament"}, {"requires", {"zz_seed_only_capability"}}}, "network"}}}}};

    const auto with = PanelWidgetManager::gate_subject_names(overlay);
    const auto without = PanelWidgetManager::gate_subject_names(nlohmann::json());
    CHECK(std::find(with.begin(), with.end(), "zz_seed_only_capability") != with.end());
    CHECK(std::find(without.begin(), without.end(), "zz_seed_only_capability") == without.end());
    // The seed adds to the table's and the registry's subjects, never replaces them.
    for (const char* base : {"printer_connection_state", "klippy_state", "ams_slot_count"}) {
        CHECK(std::find(with.begin(), with.end(), base) != with.end());
    }
    CHECK(std::is_sorted(with.begin(), with.end()));
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a grid change during an edit session resolves when it closes",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_edit_grid");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());

    config(panel).set_edit_session_open(true);
    container_ = make_container(kMedium10x8.content_w, kMedium10x8.content_h);
    populate(panel);
    CHECK(config(panel).grid_signature() == "10x8");
    CHECK(config(panel).is_unedited_default());
    CHECK(config(panel).has_pending_anchors());

    config(panel).set_edit_session_open(false);
    populate(panel);
    CHECK(config(panel).is_unedited_default());
    CHECK(config(panel).default_signature().find("|10|8|") != std::string::npos);
    check_none_enabled_unplaced(panel);

    // Still live: a capability change rearranges it.
    set("ams_slot_count", 4);
    CHECK(PanelWidgetManager::instance().refresh_live_default(panel));
    CHECK(entry(panel, "ams")->enabled);
    CHECK_FALSE(entry(panel, "filament")->enabled);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a restored parked default is refreshed before it is shown",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    require_font_tokens_distinct();
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_restored");

    // An unedited default for 12x8, resolved without an AMS.
    populate(panel);
    config(panel).flush_pending_save();
    const nlohmann::json node_12 = saved_node(panel);
    REQUIRE(has_page_default(node_12));
    nlohmann::json parked_12 = nlohmann::json::object();
    for (const char* key : {"pages", "main_page_index", "next_page_id"}) {
        parked_12[key] = node_12[key];
    }

    // The user's own arrangement on 10x8, with that default parked beside it.
    fresh_panel(panel);
    container_ = make_container(kMedium10x8.content_w, kMedium10x8.content_h);
    populate(panel);
    swap_temperatures(panel);
    REQUIRE_FALSE(config(panel).is_unedited_default());
    config(panel).flush_pending_save();
    nlohmann::json node_10 = saved_node(panel);
    REQUIRE(node_10.value("grid", std::string{}) == "10x8");
    node_10["parked_grids"] = {{"12x8", parked_12}};
    Config* cfg = Config::get_instance();
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel, node_10);
    config(panel).mark_dirty();

    set("ams_slot_count", 4);
    container_ = make_container(kMedium12x8.content_w, kMedium12x8.content_h);
    populate(panel);
    CHECK(config(panel).grid_signature() == "12x8");
    CHECK(config(panel).is_unedited_default());
    check_ams_slot(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: the first READY populate lays out what it resolves",
                 "[live_default]") {
    // The config loads before the AMS is known; the populate that applies the
    // pending default resolves with it and must build the tiles of that
    // resolution, not of the one load built.
    use_geometry(kMedium12x8);
    require_font_tokens_distinct();
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_first_ready");
    REQUIRE(config(panel).has_pending_anchors());
    REQUIRE_FALSE(entry(panel, "ams")->enabled);
    REQUIRE(entry(panel, "filament")->enabled);

    set("ams_slot_count", 4);
    populate(panel);
    CHECK_FALSE(config(panel).has_pending_anchors());
    check_ams_slot(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a populate while Klipper starts leaves the default live",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_starting");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    const auto resolved = config(panel).page_entries(0);

    // Resolution waits for READY, so the 12x8 arrangement is placed onto a
    // grid half its width that it does not describe. What placement takes
    // away to fit is not an edit.
    set("klippy_state", kStartup);
    container_ = make_container(kMedium12x8.content_w / 2, kMedium12x8.content_h);
    populate(panel);
    REQUIRE(config(panel).grid_signature() == "12x8");
    REQUIRE_FALSE(config(panel).page_entries(0) == resolved);
    CHECK(config(panel).is_unedited_default());

    set("klippy_state", kReady);
    container_ = make_container(kMedium12x8.content_w / 2, kMedium12x8.content_h);
    populate(panel);
    CHECK(config(panel).grid_signature() != "12x8");
    CHECK(config(panel).is_unedited_default());
    CHECK_FALSE(config(panel).default_signature().empty());
    check_none_enabled_unplaced(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: the home panel's gate rebuild lays out a rearranged default",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    require_font_tokens_distinct();
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("home");
    HomePanel& home = get_global_home_panel();
    HomePanelTestAccess::set_single_page_container(home, container_);
    helix::ScopeExit detach([&home] {
        PanelWidgetManager::clear_gate_observers("home");
        HomePanelTestAccess::clear_page_containers(home);
    });
    HomePanelTestAccess::populate(home);
    run_rebuild();
    check_env_fil_slot(panel);

    // The AMS tile is off and the slot's other widgets keep their gates, so
    // the visible widget list does not change: only the layout does.
    HomePanelTestAccess::setup_gate_observers(home);
    run_rebuild();
    set("ams_slot_count", 4);
    run_rebuild();
    check_ams_slot(panel);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: grid edit mode holds the arrangement for its session",
                 "[live_default][grid_edit]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_grid_edit_mode");
    populate(panel);
    REQUIRE(config(panel).is_unedited_default());
    auto& mgr = PanelWidgetManager::instance();

    helix::GridEditMode edit;
    REQUIRE(edit.enter(container_, &config(panel), 0));
    set("ams_slot_count", 4);
    CHECK_FALSE(mgr.refresh_live_default(panel));
    CHECK_FALSE(entry(panel, "ams")->enabled);
    edit.exit();

    CHECK(config(panel).is_unedited_default());
    CHECK(mgr.refresh_live_default(panel));
    CHECK(entry(panel, "ams")->enabled);
    CHECK_FALSE(entry(panel, "filament")->enabled);
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: opening edit mode on a moved screen is not an edit",
                 "[live_default][grid_edit]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    const bool pending = GENERATE(true, false);
    INFO((pending ? "still waiting for discovery" : "resolved"));
    set("printer_hardware_discovered", pending ? 0 : 1);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_edit_sync");
    populate(panel);
    REQUIRE(config(panel).has_pending_anchors() == pending);
    const PanelWidgetEntry nozzle = *entry(panel, "temperature");
    const PanelWidgetEntry bed = *entry(panel, "bed_temperature");
    const bool already_edited = GENERATE(false, true);
    INFO((already_edited ? "arranged by the user before" : "never edited"));
    if (already_edited) {
        const PanelWidgetEntry image = *entry(panel, "printer_image");
        config(panel).place_entry("printer_image", 0, image.col, image.row, image.colspan, 2);
        REQUIRE_FALSE(config(panel).page_is_unedited(0));
    }
    // A second page of the user's own decides nothing about the first.
    REQUIRE(config(panel).add_page() == 1);

    // The screen shows the two tiles in each other's cells.
    for (const auto& [id, cell] : {std::pair{"temperature", bed}, {"bed_temperature", nozzle}}) {
        lv_obj_t* tile = lv_obj_find_by_name(container_, id);
        REQUIRE(tile != nullptr);
        lv_obj_set_grid_cell(tile, LV_GRID_ALIGN_STRETCH, cell.col, cell.colspan,
                             LV_GRID_ALIGN_STRETCH, cell.row, cell.rowspan);
    }
    helix::GridEditMode edit;
    REQUIRE(edit.enter(container_, &config(panel), 0));
    REQUIRE(entry(panel, "temperature")->col == bed.col); // the sync did move them
    CHECK(config(panel).page_is_unedited(0) == !already_edited);
    CHECK_FALSE(config(panel).page_is_unedited(1));

    // A tile moved in the session is an edit all the same.
    config(panel).place_entry("temperature", 0, nozzle.col, nozzle.row, 2, 2);
    config(panel).place_entry("bed_temperature", 0, bed.col, bed.row, 2, 2);
    CHECK_FALSE(config(panel).page_is_unedited(0));
    CHECK_FALSE(config(panel).has_pending_anchors());
    edit.exit();
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a gate observer names its gate in the crash breadcrumbs",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    const std::string panel = fresh_panel("live_default_gate_crumb");
    populate(panel);
    GateObserverScope scope{panel};
    observe_gates(panel);

    // The observer outlives the list of names it was registered from.
    for (int i = 0; i < 256; ++i) {
        crash_handler::breadcrumb::note("drain", "drain");
    }
    set("filament_sensor_count", 3);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const auto lines = helix::capture_breadcrumb_lines();
    const bool named = std::any_of(lines.begin(), lines.end(), [](const std::string& line) {
        return line.find(" gate ") != std::string::npos &&
               line.find("filament_sensor_count 3") != std::string::npos;
    });
    INFO("last crumb: " << (lines.empty() ? std::string{} : lines.back()));
    CHECK(named);
    run_rebuild();
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a default saved under an older table takes the current one",
                 "[live_default]") {
    // A tool changer's default as the table arranged it before its version
    // moved: the nozzle and bed tiles beside a 4x4 image, the switcher under
    // them. The signature an older table stamped carries no table version.
    use_geometry(kMedium12x8);
    pin_capabilities(4);
    pin("ams_is_tool_changer", 1);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_old_table");
    populate(panel);
    config(panel).flush_pending_save();
    nlohmann::json node = saved_node(panel);
    REQUIRE(has_page_default(node));
    const std::string signature = page_default(node)["signature"];
    const std::string old_signature = signature.substr(0, signature.find("|table="));

    const std::map<std::string, std::array<int, 4>> old_arrangement = {
        {"printer_image", {0, 0, 4, 4}},   {"temperature", {4, 0, 2, 2}},
        {"bed_temperature", {6, 0, 2, 2}}, {"tool_switcher", {4, 2, 4, 2}},
        {"temp_graph", {8, 2, 4, 6}},
    };
    for (auto& w : node["pages"][0]["widgets"]) {
        const auto it = old_arrangement.find(w["id"].get<std::string>());
        if (it != old_arrangement.end()) {
            w["enabled"] = true;
            w["col"] = it->second[0];
            w["row"] = it->second[1];
            w["colspan"] = it->second[2];
            w["rowspan"] = it->second[3];
        }
    }
    page_default(node)["signature"] = old_signature;
    const bool edited = GENERATE(false, true);
    if (!edited) {
        page_default(node)["hash"] = page_arrangement_hash(node);
    }
    Config* cfg = Config::get_instance();
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel, node);
    config(panel).mark_dirty();
    REQUIRE(config(panel).is_unedited_default() == !edited);

    populate(panel);
    if (edited) {
        INFO("an edited layout is the user's and keeps every cell");
        const auto* temp = entry(panel, "temperature");
        REQUIRE(temp != nullptr);
        CHECK(temp->is_placed());
        CHECK(temp->col == 4);
        CHECK(entry(panel, "printer_image")->colspan == 4);
        CHECK(config(panel).default_signature() == old_signature);
    } else {
        CHECK_FALSE(entry(panel, "temperature")->enabled);
        CHECK(entry(panel, "printer_image")->colspan == 6);
        check_tile("tool_switcher", 8, 2, 4, 2);
        check_tile("temp_graph", 8, 4, 4, 4);
        CHECK(config(panel).is_unedited_default());
        CHECK(config(panel).default_signature() == signature);
    }
}

namespace {

/// A four-toolhead printer on a 480x320 screen whose Klipper reports READY some
/// time before discovery has read what the printer has.
class ToolChangerBootFixture : public LiveDefaultFixture {
  public:
    ToolChangerBootFixture() {
        use_geometry({"tiny 10x8", 480, 320, 418, 312, UiBreakpoint::Tiny, 10, 8});
        pin("ams_is_tool_changer", 0);
        pin_capabilities(0);
        fresh_panel("home");
    }
    ~ToolChangerBootFixture() override {
        PanelWidgetManager::clear_gate_observers("home");
        HomePanelTestAccess::clear_page_containers(get_global_home_panel());
    }

    /// The default a tool changer resolves to, as settings.json holds it.
    static nlohmann::json tool_changer_default() {
        return node("tiny|10|8|tiny|snapmaker_u1|ams_is_tool_changer=1|table=1", "ce9bbb3f341c01b5",
                    {{"printer_image", {0, 0, 4, 4}},
                     {"fan_stack", {6, 0, 2, 2}},
                     {"notifications", {8, 0, 2, 2}},
                     {"print_status", {0, 4, 10, 4}},
                     {"tool_switcher", {6, 2, 4, 2}}});
    }

    /// The default resolved while every capability read 0, saved over the one above.
    static nlohmann::json undiscovered_default() {
        return node("tiny|10|8|tiny|snapmaker_u1|ams_is_tool_changer=0,ams_slot_count=0,"
                    "filament_sensor_count=0,home_dryer_available=0,led_controllable=0,"
                    "printer_has_chamber=0,printer_has_spoolman=0|table=1",
                    "0a91aca8865b493e",
                    {{"printer_image", {0, 0, 4, 4}},
                     {"temperature", {4, 0, 2, 2}},
                     {"fan_stack", {4, 2, 2, 2}},
                     {"notifications", {8, 0, 2, 2}},
                     {"print_status", {0, 4, 10, 4}},
                     {"bed_temperature", {6, 0, 2, 2}}});
    }

    void save_home(const nlohmann::json& home) {
        Config* cfg = Config::get_instance();
        cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/home", home);
    }

    /// Start the app on the saved layout and connect to a READY Klipper.
    void boot_until_ready() {
        PanelWidgetManager::clear_gate_observers("home");
        set("printer_connection_state", kDisconnected);
        set("klippy_state", static_cast<int>(KlippyState::SHUTDOWN));
        set("printer_hardware_discovered", 0);
        set_capabilities(false);
        config("home").mark_dirty();
        PanelWidgetManager::instance().clear_panel_config("home");
        container_ = make_container(418, 312);
        HomePanel& home = get_global_home_panel();
        HomePanelTestAccess::set_single_page_container(home, container_);
        HomePanelTestAccess::populate(home);
        HomePanelTestAccess::setup_gate_observers(home);
        run_rebuild();
        set("printer_connection_state", kConnected);
        run_rebuild();
        set("klippy_state", kReady);
        run_rebuild();
        settle_saves();
    }

    /// Discovery reads the hardware, then completes.
    void finish_discovery() {
        set_capabilities(true);
        run_rebuild();
        set("printer_hardware_discovered", 1);
        run_rebuild();
        settle_saves();
    }

    /// Where the saved layout puts each enabled widget.
    std::map<std::string, std::array<int, 4>> saved_cells() {
        std::map<std::string, std::array<int, 4>> cells;
        const nlohmann::json home = saved_node("home");
        for (const auto& w : home["pages"][0]["widgets"]) {
            if (w["enabled"].get<bool>()) {
                cells[w["id"].get<std::string>()] = {w["col"].get<int>(), w["row"].get<int>(),
                                                     w["colspan"].get<int>(),
                                                     w["rowspan"].get<int>()};
            }
        }
        return cells;
    }

    ScopedConfigWriteCounter writes;

  private:
    static nlohmann::json node(const char* signature, const char* hash,
                               const std::map<std::string, std::array<int, 4>>& cells) {
        // In the order the resolver saves them, which the hash covers.
        nlohmann::json widgets = nlohmann::json::array();
        for (const char* id :
             {"printer_image", "temperature", "fan_stack", "notifications", "print_status",
              "tool_switcher", "led", "filament", "bed_temperature"}) {
            const auto it = cells.find(id);
            const std::array<int, 4> c =
                it != cells.end() ? it->second : std::array<int, 4>{-1, -1, 2, 2};
            widgets.push_back({{"id", id},
                               {"enabled", it != cells.end()},
                               {"col", c[0]},
                               {"row", c[1]},
                               {"colspan", c[2]},
                               {"rowspan", c[3]}});
        }
        return {{"grid", "10x8"},
                {"main_page_index", 0},
                {"next_page_id", 1},
                {"pages",
                 {{{"id", "main"},
                   {"default", {{"signature", signature}, {"hash", hash}}},
                   {"widgets", widgets}}}}};
    }

    void set_capabilities(bool known) {
        set("ams_is_tool_changer", known ? 1 : 0);
        set("ams_slot_count", known ? 4 : 0);
        set("filament_sensor_count", known ? 4 : 0);
        set("led_controllable", known ? 1 : 0);
        set("printer_has_chamber", known ? 1 : 0);
        set("printer_has_spoolman", known ? 1 : 0);
    }
};

} // namespace

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: Klipper READY before discovery completes saves nothing",
                 "[live_default]") {
    const nlohmann::json saved = tool_changer_default();
    save_home(saved);

    // Discovery never completes this time.
    const int before = writes.writes();
    boot_until_ready();
    REQUIRE(config("home").is_unedited_default());
    CHECK(saved_node("home") == saved);
    CHECK(writes.writes() == before);
    check_tile("tool_switcher", 6, 2, 4, 2);

    // The next boot, with a Moonraker that answers.
    boot_until_ready();
    finish_discovery();
    CHECK(config("home").is_unedited_default());
    CHECK(saved_cells().at("tool_switcher") == std::array<int, 4>{6, 2, 4, 2});
    CHECK(saved_cells().count("temperature") == 0);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: a default saved from undiscovered hardware recovers",
                 "[live_default]") {
    save_home(undiscovered_default());
    boot_until_ready();
    REQUIRE(config("home").is_unedited_default());
    REQUIRE(saved_cells().count("tool_switcher") == 0);

    finish_discovery();
    CHECK(saved_cells() == std::map<std::string, std::array<int, 4>>{
                               {"printer_image", {0, 0, 4, 4}},
                               {"fan_stack", {6, 0, 2, 2}},
                               {"notifications", {8, 0, 2, 2}},
                               {"print_status", {0, 4, 10, 4}},
                               {"tool_switcher", {6, 2, 4, 2}},
                           });
    check_tile("tool_switcher", 6, 2, 4, 2);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: a layout the user arranged survives slow and healthy boots",
                 "[live_default]") {
    const bool from_undiscovered = GENERATE(false, true);
    INFO("arranged from the " << (from_undiscovered ? "undiscovered" : "tool changer")
                              << " default");
    nlohmann::json saved = from_undiscovered ? undiscovered_default() : tool_changer_default();
    // The printer picture gives up its lower half.
    for (auto& w : saved["pages"][0]["widgets"]) {
        if (w["id"] == "printer_image") {
            w["rowspan"] = 2;
        }
    }
    save_home(saved);

    boot_until_ready();
    REQUIRE_FALSE(config("home").is_unedited_default());
    CHECK(saved_node("home") == saved);

    boot_until_ready();
    finish_discovery();
    CHECK(saved_node("home") == saved);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: a fresh layout is saved once discovery has completed",
                 "[live_default]") {
    boot_until_ready();
    CHECK(config("home").has_pending_anchors());
    CHECK(saved_node("home").is_null());

    finish_discovery();
    CHECK_FALSE(config("home").has_pending_anchors());
    CHECK(saved_cells().count("tool_switcher") == 1);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: a Moonraker that stalls at boot, then answers, needs no reconnect",
                 "[live_default][discovery_retry]") {
    // The whole path: the real discovery, its wiring and the tool changer's own backend.
    ScopedRuntimeConfig runtime;
    get_runtime_config()->use_real_ams = true;
    // A mock backend from the fixture's setup would keep discovery from creating one.
    AmsState::instance().clear_backends();
    HardwareChangeTracker changes;
    helix::testing::ShutdownFirst<helix::test::FailingDiscoveryClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, get_printer_state());
    ScopeExit teardown([&] {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        PanelWidgetManager::clear_gate_observers("home");
        AmsState::instance().clear_backends();
        led::LedAutoState::instance().deinit();
        led::LedController::instance().deinit();
        StandardMacros::instance().reset();
    });
    wire_discovery(api, client, {changes, nullptr, nullptr, nullptr});
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.replies["printer.objects.list"] = {
        {"objects",
         {"extruder", "extruder1", "extruder2", "extruder3", "heater_bed", "fan", "toolhead",
          "print_stats", "webhooks", "filament_detect", "led cavity_led"}}};

    const nlohmann::json saved = tool_changer_default();
    save_home(saved);
    boot_until_ready();
    client.time_out("printer.objects.list");
    client.discover(nullptr);
    run_rebuild();
    settle_saves();
    REQUIRE(client.requests["printer.objects.list"] == 1);
    CHECK(saved_node("home") == saved);

    // Moonraker answers again, on the same connection.
    client.failing.clear();
    MoonrakerClientTestAccess::health_tick_at(client, std::chrono::steady_clock::now() +
                                                          std::chrono::seconds(6));
    run_rebuild();
    settle_saves();
    REQUIRE(client.requests["printer.objects.list"] == 2);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "printer_hardware_discovered")) == 1);
    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_is_tool_changer")) == 1);
    CHECK(config("home").is_unedited_default());
    CHECK(saved_cells().at("tool_switcher") == std::array<int, 4>{6, 2, 4, 2});
    check_tile("tool_switcher", 6, 2, 4, 2);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: a page edited before discovery completes stays as edited",
                 "[live_default]") {
    boot_until_ready();
    auto& cfg = config("home");
    REQUIRE(cfg.has_pending_anchors());

    const std::string edit = GENERATE(as<std::string>{}, "move", "resize", "remove", "add");
    INFO(edit);
    const PanelWidgetEntry image = *entry("home", "printer_image");
    REQUIRE(image.is_placed());
    if (edit == "move") {
        const PanelWidgetEntry bell = *entry("home", "notifications");
        const PanelWidgetEntry fan = *entry("home", "fan_stack");
        cfg.place_entry("notifications", 0, fan.col, fan.row, bell.colspan, bell.rowspan);
        cfg.place_entry("fan_stack", 0, bell.col, bell.row, fan.colspan, fan.rowspan);
    } else if (edit == "resize") {
        cfg.place_entry("printer_image", 0, image.col, image.row, image.colspan, 2);
    } else {
        const auto& entries = cfg.page_entries(0);
        const auto it = std::find_if(entries.begin(), entries.end(),
                                     [](const auto& e) { return e.id == "fan_stack"; });
        cfg.remove_from_page(0, static_cast<size_t>(it - entries.begin()));
        if (edit == "add") {
            cfg.place_entry("clock", 0, 4, 2, 2, 2);
        }
    }
    cfg.save();
    const auto edited = saved_cells();
    REQUIRE_FALSE(edited.empty());

    const bool restart = GENERATE(false, true);
    INFO((restart ? "after a restart" : "in the same run"));
    if (restart) {
        boot_until_ready();
        CHECK(saved_cells() == edited);
    }
    HomePanelTestAccess::populate(get_global_home_panel());
    finish_discovery();
    HomePanelTestAccess::populate(get_global_home_panel());
    settle_saves();
    CHECK(saved_cells() == edited);
    for (const auto& e : config("home").page_entries(0)) {
        CHECK(e.is_placed() == (edited.count(e.id) == 1));
    }

    // And on every boot after that.
    boot_until_ready();
    finish_discovery();
    CHECK(saved_cells() == edited);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: an edit to a pending page saved without a hash is kept",
                 "[live_default]") {
    nlohmann::json home = undiscovered_default();
    const std::string spelling = GENERATE(as<std::string>{}, "page", "panel", "anchors");
    INFO(spelling);
    if (spelling == "page") {
        home["pages"][0]["default"] = {{"signature", ""}, {"hash", ""}};
    } else {
        home["pages"][0].erase("default");
        if (spelling == "panel") {
            home["default"] = {{"signature", ""}, {"hash", ""}};
        } else {
            home["anchors"] = "pending";
        }
    }
    save_home(home);
    boot_until_ready();
    REQUIRE(config("home").has_pending_anchors());
    config("home").place_entry("printer_image", 0, 0, 0, 4, 2);
    config("home").save();
    const auto edited = saved_cells();

    finish_discovery();
    HomePanelTestAccess::populate(get_global_home_panel());
    settle_saves();
    CHECK(saved_cells() == edited);
}

TEST_CASE_METHOD(ToolChangerBootFixture,
                 "live default: an untouched page resolves beside one edited before discovery",
                 "[live_default]") {
    // Both pages wait for discovery; the second holds what the first had no room for.
    nlohmann::json home = tool_changer_default();
    nlohmann::json second = home["pages"][0];
    second["id"] = "page_1";
    for (nlohmann::json* page : {&home["pages"][0], &second}) {
        (*page)["default"] = {{"signature", ""}, {"hash", "ce9bbb3f341c01b5"}};
    }
    second["widgets"] = nlohmann::json::array({{{"id", "clock"},
                                                {"enabled", true},
                                                {"col", 0},
                                                {"row", 0},
                                                {"colspan", 2},
                                                {"rowspan", 2}}});
    const int edited_page = GENERATE(0, 1);
    INFO("edited page " << edited_page);
    if (edited_page == 0) {
        // A stored edit: the first page's hash is of another arrangement.
        home["pages"][0]["widgets"][0]["rowspan"] = 2;
        second["default"]["hash"] = "";
    }
    home["pages"].push_back(second);
    save_home(home);
    boot_until_ready();
    REQUIRE(config("home").has_pending_anchors());
    REQUIRE(config("home").page_is_pending(static_cast<size_t>(1 - edited_page)));
    REQUIRE_FALSE(config("home").page_is_unedited(static_cast<size_t>(edited_page)));
    const auto placed_on = [&](int page) {
        std::map<std::string, std::array<int, 4>> cells;
        for (const auto& e : config("home").page_entries(static_cast<size_t>(page))) {
            if (e.is_placed()) {
                cells[e.id] = {e.col, e.row, e.colspan, e.rowspan};
            }
        }
        return cells;
    };
    const auto edited = placed_on(edited_page);
    REQUIRE_FALSE(edited.empty());

    finish_discovery();
    HomePanelTestAccess::populate(get_global_home_panel());
    CHECK(placed_on(edited_page) == edited);
    CHECK_FALSE(config("home").has_pending_anchors());
    CHECK(config("home").page_is_unedited(static_cast<size_t>(1 - edited_page)));
}

TEST_CASE_METHOD(LiveDefaultFixture,
                 "live default: a page edited while pending is ported to a new grid",
                 "[live_default]") {
    use_geometry(kMedium12x8);
    pin_capabilities(0);
    set("printer_hardware_discovered", 0);
    ScopedConfigWriteCounter writes;
    const std::string panel = fresh_panel("live_default_pending_grid");
    populate(panel);
    REQUIRE(config(panel).has_pending_anchors());
    swap_temperatures(panel);
    // A second page still waiting for discovery.
    REQUIRE(config(panel).add_page_from_template("", -1, 12, 8) == 1);
    config(panel).flush_pending_save();
    nlohmann::json node = saved_node(panel);
    node["pages"][1]["default"]["signature"] = "";
    Config* cfg = Config::get_instance();
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel, node);
    config(panel).mark_dirty();
    REQUIRE(config(panel).has_pending_anchors());
    REQUIRE_FALSE(config(panel).page_is_unedited(0));

    set("printer_hardware_discovered", GENERATE(0, 1));
    container_ = make_container(kMedium10x8.content_w, kMedium10x8.content_h);
    populate(panel);
    CHECK(config(panel).grid_signature() == "10x8");
    for (const auto& e : config(panel).page_entries(0)) {
        if (e.is_placed()) {
            CAPTURE(e.id, e.col, e.colspan);
            CHECK(e.col + e.colspan <= 10);
        }
    }
    const nlohmann::json saved = saved_node(panel);
    REQUIRE(saved.contains("parked_grids"));
    CHECK(saved["parked_grids"].contains("12x8"));
}
