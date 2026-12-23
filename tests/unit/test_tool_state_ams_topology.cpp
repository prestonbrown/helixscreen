// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_tool_text.h"

#include "ams_backend.h"
#include "ams_backend_ace.h"
#include "ams_backend_afc.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_tool_topology.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "lvgl_test_fixture.h"
#include "printer_discovery.h"
#include "test_helpers/afc_wire.h"
#include "test_helpers/ams_backend_probes.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/tool_topologies.h"
#include "tool_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ToolState;
using helix::ToolTopology;
using helix::ui::UpdateQueue;

namespace {

// LVGLTestFixture brings up LVGL so ToolState::init_subjects() can register
// subjects (init uses lv_subject_init_*). HelixTestFixture alone does not.
struct ToolStateFixture : public LVGLTestFixture {
    ToolStateFixture() {
        ToolState::instance().init_subjects(/*register_xml=*/false);
    }
    ~ToolStateFixture() override {
        ToolState::instance().deinit_subjects();
    }
};

} // namespace

namespace {
// A 4-tool ToolChanger printer: tools T0..T3 and four extruder heaters.
helix::PrinterDiscovery make_toolchanger_discovery() {
    nlohmann::json objects = {"toolchanger", "tool T0",   "tool T1",   "tool T2",  "tool T3",
                              "extruder",    "extruder1", "extruder2", "extruder3"};
    helix::PrinterDiscovery disc;
    disc.parse_objects(objects);
    return disc;
}
} // namespace

namespace {
/// Single-extruder printer — one hotend, no toolchanger.
helix::PrinterDiscovery make_single_extruder_discovery() {
    nlohmann::json objects = {"extruder", "heater_bed", "fan"};
    helix::PrinterDiscovery disc;
    disc.parse_objects(objects);
    return disc;
}
} // namespace

// Tool badge staleness — the badge index must follow an AMS-driven toolchange

namespace {

// Brings up the real badge observers from src/ui/filament/ui_ams_tool_text.cpp over the
// real ToolState subjects, so nothing here reimplements the badge's gate or its
// format string. Teardown mirrors AfcToolchangeRenderFixture in
// test_afc_toolchange.cpp: deinit_one() releases the observers before the
// subjects they watch die AND clears the file-static "already initialized"
// latch, without disturbing registry entries other fixtures own.
struct ToolBadgeFixture : public LVGLTestFixture {
    ToolBadgeFixture() {
        helix::AmsState::instance().init_subjects(/*register_xml=*/false);
        ToolState::instance().init_subjects(/*register_xml=*/false);
        helix::ui::init_ams_tool_text_observers();
    }
    ~ToolBadgeFixture() override {
        StaticSubjectRegistry::instance().deinit_one("AmsToolTextObservers");
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
    }

    static std::string badge_text() {
        return lv_subject_get_string(ToolState::instance().get_tool_badge_text_subject());
    }
    static int badge_shown() {
        return lv_subject_get_int(ToolState::instance().get_show_tool_badge_subject());
    }
};

} // namespace

// Two extruders and no changer (IDEX): one head is always active, the one
// toolhead.extruder names, and either may hold filament to unload.
TEST_CASE_METHOD(ToolStateFixture, "On fixed heads the active extruder is the active tool",
                 "[tool-state][ams-topology][toolchanger]") {
    helix::PrinterDiscovery idex;
    idex.parse_objects({"extruder", "extruder1", "gcode_macro T0", "gcode_macro T1", "toolhead"});
    helix::test::WiredBackend<helix::AmsBackendToolChanger> fixed;
    fixed.set_discovery(idex);
    REQUIRE(fixed.start().success());
    for (const int head : {1, 0}) {
        fixed.fire_status({{"toolhead", {{"extruder", head == 1 ? "extruder1" : "extruder"}}}});
        // A frame about something else leaves the active head alone.
        fixed.fire_status({{"toolhead", {{"homed_axes", "xyz"}}}});
        const auto topo = helix::build_ams_topology(&fixed);
        REQUIRE(topo.has_value());
        CHECK(topo->active_tool == head);
        CHECK_FALSE(topo->allows_empty_carriage);
        CHECK(fixed.slot_filament_parked_in_toolhead(1 - head));
    }
    CHECK(fixed.load_feeds_filament());
    CHECK_FALSE(fixed.supports_tool_park());
}

// A backend-owned active tool. A backend whose carriage can be empty but owns
// no tool table still decides which head is mounted, because toolhead.extruder
// names the last head used rather than a mounted one
// (prestonbrown/helixscreen#1784).

namespace {

struct BackendActiveToolFixture : public ToolStateFixture {
    BackendActiveToolFixture() {
        helix::AmsState::instance().init_subjects(/*register_xml=*/false);
    }
    ~BackendActiveToolFixture() override {
        UpdateQueue::instance().drain();
        helix::AmsState::instance().clear_backends();
        helix::AmsState::instance().deinit_subjects();
    }

    static void init_tools_from(std::initializer_list<const char*> objects) {
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json(objects));
        ToolState::instance().init_tools(hw);
    }

    // Production delivers one status frame to ToolState and to the backend,
    // and AmsState syncs from the backend afterwards.
    static void deliver(helix::test::WiredBackend<helix::AmsBackendSnapmaker>& backend,
                        const nlohmann::json& frame) {
        ToolState::instance().update_from_status(frame);
        backend.fire_status(frame);
        UpdateQueue::instance().drain();
        helix::AmsState::instance().sync_from_backend();
        UpdateQueue::instance().drain();
    }
};

nlohmann::json u1_all_parked_frame() {
    return {{"extruder", {{"state", "PARKED"}}},
            {"extruder1", {{"state", "PARKED"}}},
            {"extruder2", {{"state", "PARKED"}}},
            {"extruder3", {{"state", "PARKED"}}},
            {"toolhead", {{"extruder", "extruder2"}}}};
}

} // namespace

TEST_CASE_METHOD(BackendActiveToolFixture,
                 "A carriage emptied on a table-less backend reaches ToolState",
                 "[tool-state][tool_switcher][1784]") {
    struct Step {
        nlohmann::json frame;
        int active;
        bool to_backend = true;
    };
    const nlohmann::json mounted = {{"toolhead", {{"extruder", "extruder2"}}}};
    const std::pair<const char*, std::vector<Step>> rows[] = {
        {"every head parked",
         {{mounted, 2},
          {u1_all_parked_frame(), -1},
          // toolhead.extruder arriving again on its own does not remount T2.
          {mounted, -1, false},
          {{{"extruder1", {{"state", "ACTIVE"}, {"active_pin", true}}},
            {"toolhead", {{"extruder", "extruder1"}}}},
           1}}},
        {"the mounted head parked on its own",
         {{mounted, 2}, {{{"extruder2", {{"state", "PARKED"}}}}, -1}}},
        {"a park split over two frames",
         {{{{"extruder2", {{"state", "ACTIVE"}, {"active_pin", true}}},
            {"toolhead", {{"extruder", "extruder2"}}}},
           2},
          {{{"extruder2", {{"state", "PARKED"}, {"active_pin", true}}}}, 2},
          {{{"extruder2", {{"active_pin", false}}}}, -1}}},
    };
    auto& ts = ToolState::instance();
    for (const auto& row : rows) {
        INFO(row.first);
        ts.deinit_subjects();
        ts.init_subjects(/*register_xml=*/false);
        init_tools_from({"extruder", "extruder1", "extruder2", "extruder3", "toolchanger",
                         "filament_detect", "toolhead", "heater_bed", "print_task_config"});
        REQUIRE(ts.tool_count() == 4);
        helix::test::RegisteredWired<helix::AmsBackendSnapmaker> backend;
        REQUIRE_FALSE(backend->owns_tool_mapping_table());

        for (const auto& step : row.second) {
            INFO(step.frame.dump());
            if (step.to_backend) {
                deliver(*backend, step.frame);
            } else {
                ts.update_from_status(step.frame);
            }
            CHECK(ts.active_tool_index() == step.active);
            CHECK(lv_subject_get_int(ts.get_active_tool_subject()) == step.active);
            CHECK((ts.active_tool() == nullptr) == (step.active == -1));
        }
    }
}

TEST_CASE_METHOD(BackendActiveToolFixture,
                 "Dropping the backend hands the active tool back to toolhead.extruder",
                 "[tool-state][tool_switcher][1784]") {
    init_tools_from({"extruder", "extruder1", "extruder2", "extruder3", "toolchanger",
                     "filament_detect", "toolhead", "heater_bed", "print_task_config"});
    {
        helix::test::RegisteredWired<helix::AmsBackendSnapmaker> backend;
        deliver(*backend, u1_all_parked_frame());
        REQUIRE(ToolState::instance().active_tool_index() == -1);
    }
    // No backend reports an empty carriage now, so T0 holds the head until a
    // frame names one.
    CHECK_FALSE(ToolState::instance().backend_owns_active_tool());
    CHECK(ToolState::instance().active_tool_index() == 0);

    ToolState::instance().update_from_status(
        nlohmann::json{{"toolhead", {{"extruder", "extruder3"}}}});
    CHECK(ToolState::instance().active_tool_index() == 3);
}

TEST_CASE_METHOD(ToolStateFixture,
                 "An AFC toolchanger with every head parked shows no tool mounted",
                 "[tool-state][ams-topology][empty-carriage][afc]") {
    helix::test::WiredBackend<helix::AmsBackendAfc> afc;
    afc.set_discovered_lanes({"lane1", "lane2", "lane3"}, {});
    REQUIRE(afc.start().success());
    UpdateQueue::instance().drain();
    const auto feed = [&afc](const nlohmann::json& frame) { afc.fire_status(frame); };
    const auto publish = [&afc] {
        auto topo = helix::build_ams_topology(&afc);
        REQUIRE(topo.has_value());
        ToolState::instance().set_ams_topology(*topo);
        UpdateQueue::instance().drain();
    };
    feed({{"AFC", {{"extruders", {"extruder", "extruder1", "extruder2"}}}}});

    feed({{"toolchanger", {{"tool_number", 2}, {"status", "ready"}}}});
    publish();
    CHECK(ToolState::instance().active_tool_index() == 2);

    feed({{"toolchanger", {{"tool_number", -1}, {"status", "ready"}}}});
    feed({{"AFC", {{"current_load", "lane1"}}}});
    publish();
    CHECK(ToolState::instance().active_tool_index() == -1);
    CHECK(ToolState::instance().active_tool() == nullptr);

    ToolState::instance().clear_ams_topology();
    UpdateQueue::instance().drain();
}

// Physical heads on a hub-fed rig. A StealthChanger whose AFC units feed some
// heads through hubs publishes one tool per lane, so the tool list is longer
// than the head list, and each lane tool must keep the extruder it prints
// through.

namespace {

/// Seven heads, as klipper-toolchanger enumerates them.
helix::PrinterDiscovery make_seven_head_discovery() {
    return helix::test::make_head_discovery(7);
}

} // namespace

TEST_CASE_METHOD(ToolStateFixture, "physical_heads follows a tool's extruder changing in status",
                 "[tool-state][physical-heads]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_seven_head_discovery());
    REQUIRE(ts.physical_heads().size() == 7);

    // T1 reports that it prints through T0's extruder: one head fewer.
    ts.update_from_status({{"tool T1", {{"extruder", "extruder"}}}});
    CHECK(ts.physical_heads().size() == 6);
    CHECK(ts.physical_heads()[0].tool_indices == std::vector<int>{0, 1});
    CHECK(ts.heated_heads().size() == 6);

    // And a tool that reports none is a head of its own, with no heater.
    ts.update_from_status({{"tool T1", {{"extruder", ""}}}});
    CHECK(ts.physical_heads().size() == 7);
    CHECK(ts.heated_heads().size() == 6);
}

TEST_CASE_METHOD(ToolStateFixture,
                 "A topology that moves a lane to another head rebuilds the tools",
                 "[tool-state][ams-topology][physical-heads]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_seven_head_discovery());
    ts.set_ams_topology(helix::test::make_head_topology(7));
    UpdateQueue::instance().drain();
    REQUIRE(ts.physical_heads().size() == 7);
    REQUIRE(ts.tools()[1].extruder_name == std::optional<std::string>("extruder1"));

    // The same tools on the same lanes, but T1's lane now feeds T0's head.
    auto topo = helix::test::make_head_topology(7);
    topo.tool_extruder[1] = "extruder";
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();

    CHECK(ts.tools()[1].extruder_name == std::optional<std::string>("extruder"));
    CHECK(ts.tools()[1].effective_heater() == "extruder");
    REQUIRE(ts.physical_heads().size() == 6);
    CHECK(ts.physical_heads()[0].tool_indices == std::vector<int>{0, 1});

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolBadgeFixture, "tool badge names the mounted nozzle on a shared heater",
                 "[tool-state][ams][tool-badge][indx]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_single_extruder_discovery());
    UpdateQueue::instance().drain();

    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 2;
    topo.allows_empty_carriage = true;
    topo.tool_to_slot = {0, 1, 2, 3};
    topo.tool_extruder = {"extruder", "extruder", "extruder", "extruder"};
    topo.heads_share_heater = true;
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();
    CHECK(badge_shown() == 1);
    CHECK(badge_text() == "3");

    topo.active_tool = -1;
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();
    CHECK(badge_shown() == 0);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

namespace {
/// The real toolchanger backend, fed status frames as Moonraker delivers them.
class RemapToolChanger : public helix::AmsBackendToolChanger {
  public:
    explicit RemapToolChanger(int tool_count) : helix::AmsBackendToolChanger(nullptr, nullptr) {
        std::vector<std::string> names;
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
    }
    explicit RemapToolChanger(std::vector<std::string> names)
        : helix::AmsBackendToolChanger(nullptr, nullptr) {
        set_discovered_tools(std::move(names));
    }
    void feed(const nlohmann::json& status) {
        handle_status_update(nlohmann::json{{"method", "notify_status_update"},
                                            {"params", nlohmann::json::array({status, 0.0})}});
    }
};
} // namespace

TEST_CASE_METHOD(
    ToolStateFixture,
    "A G-code tool number resolves the head that holds it on a remapped changer (#2297)",
    "[tool-state][ams-topology][toolchanger][2297]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_toolchanger_discovery());
    helix::test::RegisteredBackend<RemapToolChanger> harness(4);
    RemapToolChanger& backend = *harness;
    const auto listing = [&](std::initializer_list<const char*> names) {
        backend.feed({{"toolchanger",
                       {{"tool_numbers", {0, 1, 2, 3}},
                        {"tool_names", nlohmann::json(names)},
                        {"tool_number", 0}}}});
    };
    listing({"tool T0", "tool T1", "tool T2", "tool T3"});
    // ASSIGN_TOOL: head T1 now answers to number 0, head T0 to number 1.
    listing({"tool T1", "tool T0", "tool T2", "tool T3"});
    const auto topo = helix::build_ams_topology(&backend);
    REQUIRE(topo.has_value());
    ts.set_ams_topology(*topo);
    UpdateQueue::instance().drain();

    auto& ams = helix::AmsState::instance();
    const auto zero = ams.lane_feeding_gcode_tool(0);
    REQUIRE(zero.has_value());
    CHECK(zero->slot == 1);
    const auto one = ams.lane_feeding_gcode_tool(1);
    REQUIRE(one.has_value());
    CHECK(one->slot == 0);
    CHECK(ams.lane_feeding_gcode_tool(2)->slot == 2);
    // The ToolState-index question still names the head by position.
    CHECK(ams.lane_feeding_tool(0)->slot == 0);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}
