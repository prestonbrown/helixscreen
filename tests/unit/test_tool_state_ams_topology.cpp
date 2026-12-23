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

TEST_CASE_METHOD(ToolStateFixture,
                 "[ToolState][ams-topology] set_ams_topology keeps gcode identity and physical "
                 "label apart",
                 "[tool-state][ams][ams-topology][numbering]") {
    // name is what you type into a console; display_label is what is written on
    // the machine. A widget picking the wrong one is the bug this split exists
    // to make visible at the call site.
    ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};

    ToolState::instance().set_ams_topology(topo);
    UpdateQueue::instance().drain();

    REQUIRE(ToolState::instance().tool_count() == 4);
    const auto& tools = ToolState::instance().tools();
    // display_label names the printing end, not the filament lane, so it is
    // built from active_tool_noun() even where the two happen to coincide.
    const auto noun = helix::ui::active_tool_noun();

    CHECK(tools[0].name == "T0");
    CHECK(tools[0].display_label == helix::ui::lane_label(noun, 0));
    CHECK(tools[3].name == "T3");
    CHECK(tools[3].display_label == helix::ui::lane_label(noun, 3));
    // The two fields must never collapse onto the same string — that would
    // silently undo the split this test exists to pin.
    CHECK(tools[0].display_label != tools[0].name);
}

TEST_CASE_METHOD(ToolStateFixture,
                 "[ToolState][ams-topology] AFC mock with 4 lanes drives ToolState",
                 "[tool-state][ams][afc][ams-topology]") {
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(/*register_xml=*/false);

    auto mock = helix::AmsBackend::create_mock(4);
    REQUIRE(mock != nullptr);
    // A REQUIRE, not a silent skip: the plain mock stands in for a lane
    // multiplexer and owns a table by construction. Returning early here would
    // make the whole case vanish if that ever stopped being true, which is
    // exactly the regression the case exists to catch.
    REQUIRE(mock->owns_tool_mapping_table());

    ams.set_backend(std::move(mock));
    ams.sync_from_backend();
    UpdateQueue::instance().drain();

    REQUIRE(ToolState::instance().tool_count() == 4);
    REQUIRE(ToolState::instance().ams_topology_active());

    // Defensive cleanup: drop the override + backend so later tests (which share
    // the AmsState / ToolState singletons) don't inherit a stale topology.
    ToolState::instance().clear_ams_topology();
    ams.clear_backends();
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(
    ToolStateFixture,
    "[ToolState][ams-topology] a topology owns the active tool, not the per-tool status",
    "[tool-state][ams][ams-topology][regression]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_toolchanger_discovery());

    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 2;
    topo.tool_to_slot = {0, 1, 2, 3};
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();
    REQUIRE(ts.ams_topology_active());

    ts.update_from_status(
        {{"toolchanger", {{"tool_number", 0}}},
         {"toolhead", {{"extruder", "extruder"}}},
         {"tool T0", {{"mounted", true}}},
         {"tool T1", {{"mounted", true}, {"gcode_x_offset", 12.5}, {"gcode_y_offset", -3.25}}},
         {"tool T2", {{"mounted", false}}}});
    UpdateQueue::instance().drain();

    CHECK(ts.active_tool_index() == 2);
    CHECK(ts.tools()[0].mounted);
    CHECK(ts.tools()[1].mounted);
    CHECK(ts.tools()[1].gcode_offset(helix::Axis::X).mm == Catch::Approx(12.5));
    CHECK(ts.tools()[1].gcode_offset(helix::Axis::Y).mm == Catch::Approx(-3.25));
    CHECK_FALSE(ts.tools()[2].mounted);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolStateFixture,
                 "set_ams_topology preserves ToolChanger per-tool extruder_name "
                 "across rebuild (regression for ToolChanger backend)",
                 "[tool-state][ams][ams-topology][regression]") {
    // init_tools() maps each tool to its extruder, and a topology rebuild must keep
    // that mapping: ToolInfo's default would route every heater to "extruder".
    auto& ts = helix::ToolState::instance();
    auto disc = make_toolchanger_discovery();

    ts.init_tools(disc);
    UpdateQueue::instance().drain();
    REQUIRE(ts.tool_count() == 4);
    REQUIRE(ts.tools()[0].extruder_name.has_value());
    REQUIRE(ts.tools()[0].extruder_name.value() == "extruder");
    REQUIRE(ts.tools()[1].extruder_name.value() == "extruder1");
    REQUIRE(ts.tools()[2].extruder_name.value() == "extruder2");
    REQUIRE(ts.tools()[3].extruder_name.value() == "extruder3");

    // Apply a same-shape topology — this hits needs_rebuild=true because
    // ams_topology_active_ was false. The rebuild path must preserve names.
    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();

    REQUIRE(ts.tool_count() == 4);
    REQUIRE(ts.tools()[0].extruder_name.value() == "extruder");
    REQUIRE(ts.tools()[1].extruder_name.value() == "extruder1");
    REQUIRE(ts.tools()[2].extruder_name.value() == "extruder2");
    REQUIRE(ts.tools()[3].extruder_name.value() == "extruder3");

    // Force another rebuild via shape change (tool_count differs → needs_rebuild).
    // The first 3 entries must still carry their per-tool extruder names.
    topo.tool_count = 3;
    topo.tool_to_slot = {0, 1, 2};
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();

    REQUIRE(ts.tool_count() == 3);
    REQUIRE(ts.tools()[0].extruder_name.value() == "extruder");
    REQUIRE(ts.tools()[1].extruder_name.value() == "extruder1");
    REQUIRE(ts.tools()[2].extruder_name.value() == "extruder2");

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

namespace {
/// Single-extruder printer — one hotend, no toolchanger.
helix::PrinterDiscovery make_single_extruder_discovery() {
    nlohmann::json objects = {"extruder", "heater_bed", "fan"};
    helix::PrinterDiscovery disc;
    disc.parse_objects(objects);
    return disc;
}
} // namespace

TEST_CASE_METHOD(ToolStateFixture, "AMS lanes are tools but not extruders, toolheads or nozzles",
                 "[tool-state][ams][ams-topology][tool-badge][nozzle-label]") {
    struct Row {
        const char* name;
        helix::PrinterDiscovery hw;
        bool ams; ///< a 4-slot topology with its third tool active
        int tools;
        int extruders;
        bool multiple_toolheads;
        const char* label; ///< 1-based, as the temperature readouts number heads
    };
    const Row rows[] = {
        {"one hotend", make_single_extruder_discovery(), false, 1, 1, false, "Nozzle"},
        {"4-lane AMS on one hotend", make_single_extruder_discovery(), true, 4, 1, false, "Nozzle"},
        {"4-tool changer", make_toolchanger_discovery(), false, 4, 4, true, "Nozzle 3"},
        {"4-tool changer under a topology", make_toolchanger_discovery(), true, 4, 4, true,
         "Nozzle 3"},
    };
    auto& ts = helix::ToolState::instance();
    for (const auto& row : rows) {
        INFO(row.name);
        ts.deinit_subjects();
        ts.init_subjects(/*register_xml=*/false);
        ts.init_tools(row.hw);
        if (row.tools == 4) {
            // Mounts the third head on a changer.
            ts.update_from_status({{"toolchanger", {{"tool_number", 2}}}});
        }
        if (row.ams) {
            helix::ToolTopology topo;
            topo.tool_count = 4;
            topo.active_tool = 2;
            topo.tool_to_slot = {0, 1, 2, 3};
            ts.set_ams_topology(topo);
        }
        UpdateQueue::instance().drain();

        CHECK(ts.tool_count() == row.tools);
        CHECK(ts.is_multi_tool() == (row.tools > 1));
        CHECK(ts.extruder_count() == row.extruders);
        CHECK(ts.has_multiple_extruders() == (row.extruders > 1));
        CHECK(lv_subject_get_int(ts.get_extruder_count_subject()) == row.extruders);
        CHECK(ts.has_multiple_toolheads() == row.multiple_toolheads);
        CHECK(ts.nozzle_label() == row.label);

        ts.clear_ams_topology();
        UpdateQueue::instance().drain();
        CHECK(lv_subject_get_int(ts.get_extruder_count_subject()) == ts.extruder_count());
    }
}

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

TEST_CASE_METHOD(ToolBadgeFixture,
                 "tool badge index follows an AMS toolchange that does not rebuild the tool list",
                 "[tool-state][ams][ams-topology][tool-badge][regression]") {
    // set_ams_topology() bumps tools_version_ only when the topology SHAPE
    // changes; a plain active-tool move publishes active_tool_ alone. A badge
    // observer watching only tools_version_ therefore never re-ran, leaving the
    // index frozen at whatever the last rebuild produced.
    auto& ts = helix::ToolState::instance();
    auto disc = make_toolchanger_discovery();

    ts.init_tools(disc);
    UpdateQueue::instance().drain();
    REQUIRE(ts.extruder_count() == 4); // Badge only shows on real multi-nozzle hardware

    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();
    REQUIRE(badge_shown() == 1);
    REQUIRE(badge_text() == "1"); // 1-based: storage index 0 displays as "1"

    const int version_before = lv_subject_get_int(ts.get_tools_version_subject());

    // Same shape, different active tool — the AMS-driven toolchange.
    topo.active_tool = 2;
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();

    // Guard the premise: if this ever bumps, the test stops covering the bug
    // because the tools_version_ observer would mask the missing active_tool one.
    REQUIRE(lv_subject_get_int(ts.get_tools_version_subject()) == version_before);
    REQUIRE(ts.active_tool_index() == 2);
    REQUIRE(badge_text() == "3");
    REQUIRE(badge_shown() == 1);

    // And back down, so a fix that only ever counts upward still fails.
    topo.active_tool = 1;
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();
    REQUIRE(badge_text() == "2");
}

// Init order — the AMS push must not land on subjects that do not exist yet

TEST_CASE_METHOD(LVGLTestFixture,
                 "[ToolState][ams-topology] topology before init_subjects is refused whole",
                 "[tool-state][ams][ams-topology][regression]") {
    // AmsState::init_subjects() creates its backend and syncs it straight
    // through build_ams_topology() into set_ams_topology(). Reached before
    // ToolState::init_subjects() had run, every lv_subject_set_int() below
    // landed on a zeroed lv_subject_t (LV_SUBJECT_TYPE_INVALID): LVGL dropped
    // the write and warned, while tools_ was rebuilt anyway. The vector then
    // said 4 tools and tool_count/tools_version said 0 - a divergence nothing
    // republished until PrinterDiscovery's init_tools() happened to reset the
    // override. Applying nothing is the only answer that cannot diverge.
    auto& ts = helix::ToolState::instance();
    ts.deinit_subjects();

    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};

    ts.set_ams_topology(topo);

    REQUIRE_FALSE(ts.ams_topology_active());
    REQUIRE(ts.tool_count() == 0);
    REQUIRE(ts.tools().empty());

    // Same contract on the way back out: nothing to clear, nothing published.
    ts.clear_ams_topology();
    REQUIRE_FALSE(ts.ams_topology_active());
}

// Empty carriage — on a tool changer, "no tool on the carriage" is a real
// state, not "nothing loaded". Lane-based topologies keep -1 -> T0: the one
// hotend is still T0 regardless of which lane feeds it.

TEST_CASE_METHOD(ToolStateFixture,
                 "No tool mounted is empty on a changer, T0 behind lanes, never on fixed heads",
                 "[tool-state][ams-topology][empty-carriage]") {
    helix::AmsBackendToolChanger changer(nullptr, nullptr);
    changer.set_discovered_tools({"T0", "T1"});
    helix::AmsBackendAfc afc(nullptr, nullptr);
    REQUIRE(afc.owns_tool_mapping_table());
    const auto changer_topo = helix::build_ams_topology(&changer);
    const auto lane_topo = helix::build_ams_topology(&afc);
    REQUIRE(changer_topo.has_value());
    REQUIRE(lane_topo.has_value());
    CHECK(changer_topo->allows_empty_carriage);
    CHECK(changer_topo->active_tool == -1);
    CHECK_FALSE(lane_topo->allows_empty_carriage);

    // Two extruders and no changer (IDEX): one head is always active, the one
    // toolhead.extruder names, and either may hold filament to unload.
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

    auto& ts = ToolState::instance();
    ToolTopology topo;
    topo.tool_count = 4;
    topo.tool_to_slot = {0, 1, 2, 3};
    const auto mount = [&](int tool) {
        topo.active_tool = tool;
        ts.set_ams_topology(topo);
        UpdateQueue::instance().drain();
    };

    // Lanes feed one extruder: with none loaded, the hotend is still T0.
    mount(-1);
    CHECK(ts.active_tool_index() == 0);

    topo.allows_empty_carriage = true;
    mount(2);
    REQUIRE(ts.active_tool_index() == 2);
    mount(-1);
    CHECK(ts.active_tool_index() == -1);
    CHECK(ts.active_tool() == nullptr);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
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

TEST_CASE_METHOD(BackendActiveToolFixture,
                 "A backend whose carriage cannot be empty leaves toolhead.extruder in charge",
                 "[tool-state][tool_switcher][1784]") {
    init_tools_from({"extruder", "extruder1", "toolhead", "heater_bed"});
    REQUIRE(ToolState::instance().tool_count() == 2);

    helix::test::RegisteredBackend<helix::AmsBackendAce> backend(nullptr, nullptr);
    REQUIRE_FALSE(backend->owns_tool_mapping_table());
    REQUIRE_FALSE(backend->carriage_can_be_empty());
    REQUIRE(backend->get_current_tool() == -1);

    helix::AmsState::instance().sync_from_backend();
    UpdateQueue::instance().drain();
    CHECK(ToolState::instance().active_tool_index() == 0);
    CHECK(lv_subject_get_int(ToolState::instance().get_active_tool_subject()) == 0);
    CHECK_FALSE(ToolState::instance().backend_owns_active_tool());

    ToolState::instance().update_from_status(
        nlohmann::json{{"toolhead", {{"extruder", "extruder1"}}}});
    helix::AmsState::instance().sync_from_backend();
    UpdateQueue::instance().drain();
    CHECK(ToolState::instance().active_tool_index() == 1);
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

TEST_CASE_METHOD(ToolStateFixture, "Hub lanes keep their extruder and collapse onto their head",
                 "[tool-state][ams-topology][physical-heads]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_seven_head_discovery());
    REQUIRE(ts.tool_count() == 7);
    ts.set_ams_topology(helix::test::make_hub_topology());
    UpdateQueue::instance().drain();

    REQUIRE(ts.tool_count() == 18);
    const auto& tools = ts.tools();
    CHECK(tools[5].extruder_name == std::optional<std::string>("extruder4"));
    CHECK(tools[8].extruder_name == std::optional<std::string>("extruder5"));
    CHECK(tools[12].extruder_name == std::optional<std::string>("extruder6"));
    CHECK(tools[17].extruder_name == std::optional<std::string>("extruder6"));
    // A lane tool takes its head's fan, not the fan of the tool its index
    // happened to land on.
    CHECK(tools[5].fan_name == tools[4].fan_name);
    CHECK(ts.extruder_count() == 7);

    const auto heads = ts.physical_heads();
    REQUIRE(heads.size() == 7);
    CHECK(heads[0].tool_indices == std::vector<int>{0});
    CHECK(heads[4].extruder_name == std::optional<std::string>("extruder4"));
    CHECK(heads[4].tool_indices == std::vector<int>{4, 5, 6, 7});
    CHECK(heads[5].tool_indices == std::vector<int>{8, 9, 10, 11});
    CHECK(heads[6].extruder_name == std::optional<std::string>("extruder6"));
    CHECK(heads[6].tool_indices == std::vector<int>{12, 13, 14, 15, 16, 17});

    // A head stands for its mounted lane while mounted, else its lowest.
    CHECK(heads[5].representative_tool(9) == 9);
    CHECK(heads[5].representative_tool(0) == 8);
    CHECK(heads[5].representative_tool(-1) == 8);
    CHECK(helix::head_index_for_tool(heads, 14) == 6);
    CHECK(helix::head_index_for_tool(heads, 18) == -1);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolStateFixture, "a parked hub head stands for the lane seated in it",
                 "[tool-state][ams-topology][physical-heads][seated-lane]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_seven_head_discovery());

    SECTION("the seated lane, not the lowest") {
        ts.set_ams_topology(helix::test::make_hub_topology(0, {0, 10, 14}));
        const auto& heads = ts.physical_heads();
        REQUIRE(heads.size() == 7);
        CHECK(heads[5].seated_tool == 10);
        CHECK(heads[5].representative_tool(0) == 10);
        CHECK(heads[5].representative_tool(-1) == 10);
        CHECK(heads[6].representative_tool(0) == 14);
        // The mounted head keeps the lane it prints through.
        CHECK(heads[5].representative_tool(9) == 9);
        // A head with nothing seated falls back to its lowest lane.
        CHECK(heads[4].seated_tool == -1);
        CHECK(heads[4].representative_tool(0) == 4);
    }

    SECTION("two lanes claiming one head decide nothing") {
        ts.set_ams_topology(helix::test::make_hub_topology(0, {9, 11}));
        const auto& heads = ts.physical_heads();
        CHECK(heads[5].seated_tool == -1);
        CHECK(heads[5].representative_tool(0) == 8);
    }

    SECTION("a seat moving without the shape changing reaches the heads") {
        ts.set_ams_topology(helix::test::make_hub_topology(0, {10}));
        REQUIRE(ts.physical_heads()[5].representative_tool(0) == 10);
        const int version = lv_subject_get_int(ts.get_tools_version_subject());

        ts.set_ams_topology(helix::test::make_hub_topology(0, {11}));
        CHECK(ts.physical_heads()[5].representative_tool(0) == 11);
        CHECK(ts.tools()[11].lane_seated);
        CHECK_FALSE(ts.tools()[10].lane_seated);

        // A backend that stops saying leaves no lane seated.
        ts.set_ams_topology(helix::test::make_hub_topology(0));
        CHECK(ts.physical_heads()[5].representative_tool(0) == 8);
        CHECK(lv_subject_get_int(ts.get_tools_version_subject()) == version);
    }

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLTestFixture, "build_ams_topology carries each lane's extruder",
                 "[tool-state][ams-topology][physical-heads]") {
    helix::test::StartedAfc<> afc(helix::test::afc_rig("stealth"));
    auto topo = helix::build_ams_topology(&afc);
    REQUIRE(topo.has_value());
    REQUIRE(topo->tool_count == 20);
    REQUIRE(topo->tool_extruder.size() == 20);
    CHECK(topo->tool_extruder[0] == "extruder");
    CHECK(topo->tool_extruder[7] == "extruder4");
    CHECK(topo->tool_extruder[12] == "extruder6");
}

TEST_CASE_METHOD(ToolStateFixture,
                 "A lane naming an extruder no tool carries keeps its tool's own extruder",
                 "[tool-state][ams-topology][physical-heads]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_seven_head_discovery());
    REQUIRE(ts.tools()[1].extruder_name == std::optional<std::string>("extruder1"));

    // A backend reporting its own section name rather than the Klipper
    // extruder's: nothing heats under that name.
    auto topo = helix::test::make_head_topology(7);
    topo.tool_extruder[1] = "AFC_extruder_left";
    ts.set_ams_topology(topo);
    UpdateQueue::instance().drain();

    REQUIRE(ts.tool_count() == 7);
    CHECK(ts.tools()[1].extruder_name == std::optional<std::string>("extruder1"));
    CHECK(ts.tools()[1].effective_heater() == "extruder1");
    CHECK(ts.extruder_count() == 7);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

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

TEST_CASE_METHOD(ToolStateFixture, "clear_ams_topology leaves no heads behind",
                 "[tool-state][ams-topology][physical-heads]") {
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_seven_head_discovery());
    ts.set_ams_topology(helix::test::make_hub_topology());
    UpdateQueue::instance().drain();
    REQUIRE(ts.physical_heads().size() == 7);

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();

    REQUIRE(ts.tool_count() == 0);
    CHECK(ts.physical_heads().empty());
    CHECK(ts.extruder_count() == 0);
}

TEST_CASE_METHOD(ToolStateFixture, "A changer listing an extruder twice maps each tool to its own",
                 "[tool-state][toolchanger][physical-heads]") {
    helix::PrinterDiscovery disc;
    disc.parse_objects(nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "tool T2",
                                              "extruder", "extruder", "extruder1", "extruder2"}));
    auto& ts = helix::ToolState::instance();
    ts.init_tools(disc);

    REQUIRE(ts.tool_count() == 3);
    CHECK(ts.tools()[0].extruder_name == std::optional<std::string>("extruder"));
    CHECK(ts.tools()[1].extruder_name == std::optional<std::string>("extruder1"));
    CHECK(ts.tools()[2].extruder_name == std::optional<std::string>("extruder2"));
    CHECK(ts.physical_heads().size() == 3);
}

TEST_CASE("build_ams_topology's 1:1 fallback counts the slots in the snapshot it is given",
          "[tool-state][ams-topology][physical-heads]") {
    // An AFC with no lanes yet: it owns the table but has no mapping to give.
    AfcProbe afc;
    REQUIRE(afc.get_tool_mapping().empty());
    REQUIRE(afc.get_system_info().total_slots == 0);

    helix::AmsSystemInfo info;
    helix::AmsUnit unit;
    for (int i = 0; i < 3; ++i) {
        helix::SlotInfo slot;
        slot.slot_index = i;
        slot.global_index = i;
        slot.extruder_name = i == 2 ? "extruder1" : "extruder";
        unit.slots.push_back(slot);
    }
    unit.slot_count = 3;
    info.units.push_back(unit);
    info.total_slots = 3;

    auto topo = helix::build_ams_topology(&afc, info);
    REQUIRE(topo.has_value());
    CHECK(topo->tool_count == 3);
    CHECK(topo->tool_to_slot == std::vector<int>{0, 1, 2});
    CHECK(topo->tool_extruder == std::vector<std::string>{"extruder", "extruder", "extruder1"});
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

TEST_CASE_METHOD(ToolStateFixture,
                 "A remapped tool changer keeps each head on its own heater and name (#2297)",
                 "[tool-state][ams-topology][toolchanger][2297]") {
    // A file sliced for T0 printing on tool T1: ASSIGN_TOOL gives T1 number 0
    // and T0 number 1, and T1 is mounted.
    auto& ts = helix::ToolState::instance();
    ts.init_tools(make_toolchanger_discovery());
    RemapToolChanger backend(4);
    backend.feed({{"toolchanger",
                   {{"tool_numbers", {0, 1, 2, 3}},
                    {"tool_names", {"tool T0", "tool T1", "tool T2", "tool T3"}},
                    {"tool_number", 0}}}});
    backend.feed({{"toolchanger",
                   {{"tool_numbers", {0, 1, 2, 3}},
                    {"tool_names", {"tool T1", "tool T0", "tool T2", "tool T3"}},
                    {"tool_number", 0}}}});
    const auto topo = helix::build_ams_topology(&backend);
    REQUIRE(topo.has_value());
    ts.set_ams_topology(*topo);
    UpdateQueue::instance().drain();

    // The mounted head is T1, heating extruder1.
    const int active = ts.active_tool_index();
    REQUIRE(active >= 0);
    CHECK(ts.tools()[static_cast<size_t>(active)].extruder_name ==
          std::optional<std::string>("extruder1"));
    CHECK(ts.head_identity_for_tool(active).name == "T1");

    // Every head keeps the name, heater and lane it has on an unremapped
    // machine, so a selector button, the graph series for its heater and the
    // filament it shows all name the same tool.
    const char* extruders[] = {"extruder", "extruder1", "extruder2", "extruder3"};
    const auto& heads = ts.physical_heads();
    REQUIRE(heads.size() == 4);
    for (size_t i = 0; i < heads.size(); ++i) {
        CAPTURE(i);
        CHECK(heads[i].extruder_name == std::optional<std::string>(extruders[i]));
        CHECK(ts.head_identity(heads[i]).name == "T" + std::to_string(i));
        const int tool = heads[i].representative_tool(active);
        CHECK(ts.tools()[static_cast<size_t>(tool)].backend_slot == static_cast<int>(i));
    }

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolStateFixture,
                 "A tool changer whose numbers skip names each head by its own number (#2297)",
                 "[tool-state][ams-topology][toolchanger][2297]") {
    nlohmann::json objects = {"toolchanger", "tool T0", "tool T2", "extruder", "extruder1"};
    helix::PrinterDiscovery disc;
    disc.parse_objects(objects);
    auto& ts = helix::ToolState::instance();
    ts.init_tools(disc);

    RemapToolChanger backend(std::vector<std::string>{"T0", "T2"});
    const auto listing = [&](const char* first, const char* second) {
        backend.feed(
            {{"toolchanger",
              {{"tool_numbers", {0, 2}}, {"tool_names", {first, second}}, {"tool_number", 0}}}});
    };
    listing("tool T0", "tool T2");

    SECTION("unremapped") {}
    SECTION("remapped: T2's head holds number 0") {
        listing("tool T2", "tool T0");
    }

    const auto topo = helix::build_ams_topology(&backend);
    REQUIRE(topo.has_value());
    ts.set_ams_topology(*topo);
    UpdateQueue::instance().drain();

    const auto& heads = ts.physical_heads();
    REQUIRE(heads.size() == 2);
    CHECK(ts.head_identity(heads[0]).name == "T0");
    CHECK(ts.head_identity(heads[1]).name == "T2");
    CHECK(ts.tools()[0].name == "T0");
    CHECK(ts.tools()[1].name == "T2");

    ts.clear_ams_topology();
    UpdateQueue::instance().drain();
}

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
