// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_preheat_multi_tool.cpp
 * @brief Tests for multi-tool preheat logic in PreheatWidget
 *
 * Verifies that when preheating on a multi-tool printer, the correct set of
 * heaters are targeted based on tool_target (-1 = all, 0..N = specific tool).
 */

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/preheat_widget_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/tool_topologies.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "preheat_widget.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "temperature_controller.h"
#include "tool_state.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace helix {
void register_preheat_widget();
} // namespace helix

// collect_preheat_heaters

namespace {

/// One tool per {extruder_name, heater_name}; a null leaves that name out.
std::vector<ToolInfo> make_tools(const std::vector<std::pair<const char*, const char*>>& names) {
    std::vector<ToolInfo> tools;
    for (const auto& [extruder, heater] : names) {
        ToolInfo t;
        t.index = static_cast<int>(tools.size());
        t.name = "T" + std::to_string(tools.size());
        // ToolInfo names "extruder" by default.
        t.extruder_name = extruder ? std::optional<std::string>(extruder) : std::nullopt;
        if (heater) {
            t.heater_name = heater;
        }
        tools.push_back(std::move(t));
    }
    return tools;
}

} // namespace

TEST_CASE("PreheatWidget: collect_preheat_heaters reads the heaters the tools name",
          "[preheat][panel_widget]") {
    const auto three =
        make_tools({{"extruder", nullptr}, {"extruder1", nullptr}, {"extruder2", nullptr}});
    // effective_heater() falls back to "extruder" for a tool with no name at all,
    // so no tool here names it: a kept nameless tool shows up. The numbering has
    // gaps so a fabricated name cannot match.
    const auto own = make_tools({{"extruder5", nullptr},
                                 {"extruder3", nullptr},
                                 {nullptr, nullptr},         // skipped
                                 {"extruder1", "extruder7"}, // heater_name wins
                                 {nullptr, "extruder9"},
                                 {"extruder2", nullptr}});
    // AMS lanes sharing a heater collapse to it, without losing later hotends.
    const auto lanes = make_tools({{"extruder", nullptr},
                                   {"extruder1", nullptr},
                                   {"extruder2", nullptr},
                                   {"extruder", nullptr},
                                   {"extruder2", nullptr}});
    struct Row {
        const char* name;
        std::vector<ToolInfo> tools;
        int target; ///< -1 is the only negative meaning "all"
        std::vector<std::string> want;
    };
    const Row rows[] = {
        {"first", three, 0, {"extruder"}},
        {"middle", three, 1, {"extruder1"}},
        {"last", three, 2, {"extruder2"}},
        {"out of range", three, 5, {}},
        {"other negative", three, -2, {}},
        {"no tools", {}, -1, {}},
        {"all, own names in tool order",
         own,
         -1,
         {"extruder5", "extruder3", "extruder7", "extruder9", "extruder2"}},
        {"all, shared lanes once", lanes, -1, {"extruder", "extruder1", "extruder2"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(PreheatWidget::collect_preheat_heaters(row.tools, row.target) == row.want);
    }
}

// cycle_tool_target
//
// The function reads ToolState and writes tool_target_, so it runs without an
// attached widget tree.

namespace {

/// A discovered printer with `extruders` real hotends, for init_tools() to
/// enumerate.
helix::PrinterDiscovery extruder_discovery(int extruders) {
    nlohmann::json arr = nlohmann::json::array();
    for (int i = 0; i < extruders; ++i) {
        arr.push_back(i == 0 ? "extruder" : "extruder" + std::to_string(i));
    }
    arr.push_back("heater_bed");
    arr.push_back("fan");
    helix::PrinterDiscovery disc;
    disc.parse_objects(arr);
    return disc;
}

/// Rebuild ToolState around `extruders` real hotends and drain, so
/// extruder_count() reports that number before the cycle runs.
/// `register_xml` publishes its subjects for a tile to bind.
void seed_extruders(int extruders, bool register_xml = false) {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(register_xml);
    ts.init_tools(extruder_discovery(extruders));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ts.extruder_count() == extruders);
}

/// Lane topology an AMS backend pushes: `lanes` tools, one per filament slot.
ToolTopology lane_topology(int lanes) {
    ToolTopology topo;
    topo.tool_count = lanes;
    topo.active_tool = 0;
    topo.tool_to_slot.resize(static_cast<size_t>(lanes));
    for (int i = 0; i < lanes; ++i) {
        topo.tool_to_slot[static_cast<size_t>(i)] = i;
    }
    return topo;
}

/// A TemperatureController registered for widgets to find, for as long as it lives.
struct SharedController {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    TemperatureController controller{get_printer_state(), &api};

    SharedController() {
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        helix::PanelWidgetManager::instance()
            .register_shared_resource<helix::TemperatureController>(&controller);
    }
    ~SharedController() {
        helix::PanelWidgetManager::instance()
            .register_shared_resource<helix::TemperatureController>(
                std::shared_ptr<TemperatureController>{});
    }
};

} // namespace

namespace {

/// Four tools on a tool changer whose last two name no extruder, so they are
/// heads (ToolState::physical_heads()) with nothing to heat.
void seed_tools_without_heaters() {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    helix::PrinterDiscovery disc;
    disc.parse_objects(nlohmann::json::array(
        {"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "extruder", "extruder1"}));
    ts.init_tools(disc);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ts.physical_heads().size() == 4);
    REQUIRE(ts.extruder_count() == 2);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "PreheatWidget: the tool target button cycles its own widget",
                 "[preheat][panel_widget][from_event][multi_instance]") {
    // XML resolves preheat_tool_target_cb at parse time, so it must be registered first.
    register_preheat_widget();
    seed_extruders(3);
    PanelWidgetHarness<PreheatWidget> a(test_screen(), "preheat", get_printer_state());
    PanelWidgetHarness<PreheatWidget> b(test_screen(), "preheat:2", get_printer_state());
    REQUIRE(std::string(lv_label_get_text(a.child("tool_target_label"))) == "All (3)");

    const std::string b_before = lv_label_get_text(b.child("tool_target_label"));
    lv_obj_send_event(a.child("preheat_tool_target"), LV_EVENT_CLICKED, nullptr);
    CHECK(std::string(lv_label_get_text(a.child("tool_target_label"))) != b_before);
    CHECK(std::string(lv_label_get_text(b.child("tool_target_label"))) == b_before);
}

// The tool target follows the nozzle count under a live tile. A shared-heater
// flip keeps the tool list, so no new version arrives, but the count drops to
// one: a target on head 1 must fall back to all.
TEST_CASE_METHOD(LVGLUITestFixture, "PreheatWidget: the tool target follows the nozzle count",
                 "[preheat][panel_widget][shared_heater]") {
    register_preheat_widget();
    seed_extruders(2, true);
    ToolTopology topo = helix::test::make_head_topology(2);
    ToolState::instance().set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const SharedController shared;

    PanelWidgetHarness<PreheatWidget> h(test_screen(), "preheat", get_printer_state());
    helix::ui::UpdateQueue::instance().drain_until_empty(); // the observers' first delivery
    lv_obj_t* btn = h.child("preheat_tool_target");
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr); // head 0
    lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr); // head 1
    REQUIRE(PreheatWidgetTestAccess::tool_target(h.widget()) == 1);
    helix::LogCapture log(64);
    PreheatWidgetTestAccess::set_temperatures_multi(h.widget(), 200, 60);
    // Named the way its button names it, never the 0-based G-code form.
    CHECK(log.count_containing("Preheat: Tool 2 + bed set") >= 1);
    CHECK(log.count_containing("Preheat: T1 + bed set") == 0);

    topo.heads_share_heater = true;
    ToolState::instance().set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ToolState::instance().extruder_count() == 1);

    CHECK(lv_obj_is_hidden(btn));
    CHECK(PreheatWidgetTestAccess::tool_target(h.widget()) == -1);
    CHECK(std::string(lv_label_get_text(h.child("tool_target_label"))) == "All (1)");
    PreheatWidgetTestAccess::set_temperatures_multi(h.widget(), 200, 60);
    CHECK(log.count_containing("Preheat: all") >= 1);

    topo.heads_share_heater = false;
    ToolState::instance().set_ams_topology(topo);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(lv_obj_is_hidden(btn));
    CHECK(std::string(lv_label_get_text(h.child("tool_target_label"))) == "All (2)");

    ToolState::instance().clear_ams_topology();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PreheatWidget: cycle_tool_target walks every heated nozzle, then wraps to all",
                 "[preheat][panel_widget]") {
    struct Row {
        const char* name;
        int extruders; ///< 0: four changer heads, the last two with no heater
        int lanes;     ///< 0: no AMS
        int start;     ///< a recycled widget carries a target over
        std::vector<int> seen;
    };
    // The count gating the cycle is nozzles, not lanes: every lane on one hotend
    // is another name for one heater.
    const Row rows[] = {
        {"six nozzles", 6, 0, -1, {0, 1, 2, 3, 4, 5, -1, 0}},
        {"four lanes on one nozzle", 1, 4, 2, {-1, -1}},
        {"two nozzles behind an AMS", 2, 8, -1, {0, 1, -1}},
        {"heads with no heater", 0, 0, -1, {0, 1, -1}},
    };
    auto& ts = ToolState::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        if (row.extruders > 0) {
            seed_extruders(row.extruders);
        } else {
            seed_tools_without_heaters();
        }
        if (row.lanes > 0) {
            ts.set_ams_topology(lane_topology(row.lanes));
            helix::ui::UpdateQueue::instance().drain_until_empty();
            REQUIRE(ts.tool_count() == row.lanes);
        }
        PreheatWidget widget("preheat", get_printer_state());
        PreheatWidgetTestAccess::set_tool_target(widget, row.start);
        std::vector<int> seen;
        for (size_t i = 0; i < row.seen.size(); ++i) {
            PreheatWidgetTestAccess::cycle(widget);
            seen.push_back(PreheatWidgetTestAccess::tool_target(widget));
        }
        CHECK(seen == row.seen);
        ts.clear_ams_topology();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PreheatWidget: a target on a head with no heater announces no tool",
                 "[preheat][panel_widget]") {
    seed_tools_without_heaters();

    const SharedController shared;

    PreheatWidget widget("preheat", get_printer_state());
    // A target carried over from a list where index 2 was a head.
    PreheatWidgetTestAccess::set_tool_target(widget, 2);

    helix::LogCapture log(64);
    PreheatWidgetTestAccess::set_temperatures_multi(widget, 200, 60);
    CHECK(log.count_containing("Preheat: Tool 3 + bed set") == 0);

    // A heated head still announces itself.
    PreheatWidgetTestAccess::set_tool_target(widget, 1);
    PreheatWidgetTestAccess::set_temperatures_multi(widget, 200, 60);
    CHECK(log.count_containing("Preheat: Tool 2 + bed set") >= 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PreheatWidget: a target on a hub-fed head names the head, not its lane",
                 "[preheat][panel_widget][physical-heads][seated-lane][head-identity]") {
    auto& ts = ToolState::instance();
    ts.deinit_subjects();
    ts.init_subjects(false);
    ts.init_tools(helix::test::make_head_discovery(7));
    // Head 5 (extruder5, lanes 8 to 11) holds lane 10; head 6 (extruder6,
    // lanes 12 to 17) holds nothing.
    ts.set_ams_topology(helix::test::make_hub_topology(0, {0, 10}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(ts.tool_count() == 18);
    REQUIRE(ts.heated_heads().size() == 7);

    PreheatWidget widget("preheat", get_printer_state());

    // The target counts heads, and head 5 is the changer's T5, whichever lane
    // it holds: lane 10's "Tool 11" would name a lane as a head.
    PreheatWidgetTestAccess::set_tool_target(widget, 5);
    CHECK(PreheatWidgetTestAccess::tool_target_caption(widget) == "Tool 6");
    PreheatWidgetTestAccess::set_tool_target(widget, 6);
    CHECK(PreheatWidgetTestAccess::tool_target_caption(widget) == "Tool 7");

    // Mounting another of its lanes leaves the head's name where it was.
    ts.set_ams_topology(helix::test::make_hub_topology(9, {10}));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    PreheatWidgetTestAccess::set_tool_target(widget, 5);
    CHECK(PreheatWidgetTestAccess::tool_target_caption(widget) == "Tool 6");

    ts.clear_ams_topology();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE_METHOD(LVGLTestFixture, "PreheatWidget: a refused nozzle target announces no preheat",
                 "[preheat][panel_widget][indx][heat]") {
    seed_extruders(1);

    const SharedController shared;

    // A shared-heater backend with no tool on the head refuses nozzle heat.
    helix::test::RegisteredBackend<helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>> harness;
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"indx", "save_variables", "extruder", "gcode_macro TOOL_POSITIONS",
         "gcode_macro _TOOLCHANGE_VARS", "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
    harness->set_discovery(hw);
    harness->feed(nlohmann::json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});

    PreheatWidget widget("preheat", get_printer_state());
    helix::LogCapture log(64);
    PreheatWidgetTestAccess::set_temperatures_multi(widget, 200, 60);
    CHECK(log.count_containing("Preheat: all") == 0);
}
