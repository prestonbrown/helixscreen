// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"
#include "ams_backend_afc_split_common.h"

#include <array>

// Multi-unit AFC scenarios (mixed topologies)

TEST_CASE("AFC mixed units arriving one at a time are ordered by lane number",
          "[ams][afc][mixed][toolchanger]") {
    // Lanes 1-8 and 13-20, with a gap at 9-12.
    std::vector<std::string> lanes;
    for (int i : {1, 2, 3, 4, 5, 6, 7, 8, 13, 14, 15, 16, 17, 18, 19, 20}) {
        lanes.push_back("lane" + std::to_string(i));
    }
    AmsBackendAfcTestHelper helper;
    helper.set_discovered_lanes(lanes, {});
    helper.initialize_slots_from_discovery();
    CHECK(helper.get_slot_name(8) == "lane13");

    helper.feed_afc_state(
        {{"units",
          {"Box_Turtle Turtle_2", "Box_Turtle Turtle_1", "ViViD vivid_1", "OpenAMS AMS_1"}},
         {"lanes", lanes},
         {"extruders", {"extruder"}}});
    REQUIRE(helper.get_unit_infos().size() == 4);
    for (const auto& lane : lanes) {
        helper.feed_afc_stepper(lane, {{"color", "FF0000"}, {"material", "PLA"}});
    }

    struct Unit {
        const char* klipper_key;
        std::vector<std::string> lanes;
        std::vector<std::string> extruders;
        std::vector<std::string> hubs;
    };
    // Arrival order is neither lane order nor name order (#554).
    const std::vector<std::string> heads = {"extruder", "extruder1", "extruder2", "extruder3"};
    const Unit arrivals[] = {
        {"AFC_BoxTurtle Turtle_2", {"lane17", "lane18", "lane19", "lane20"}, heads, {}},
        {"AFC_BoxTurtle Turtle_1", {"lane1", "lane2", "lane3", "lane4"}, heads, {}},
        {"AFC_OpenAMS AMS_1", {"lane13", "lane14", "lane15", "lane16"}, {"extruder"}, {"Hub_1"}},
        {"AFC_vivid vivid_1", {"lane5", "lane6", "lane7", "lane8"}, {"extruder"}, {"vivid_hub"}}};
    for (const auto& unit : arrivals) {
        // Rebuilding before the last unit arrives would drop that unit's lane data.
        CHECK(helper.get_system_info().units.size() == 1);
        nlohmann::json params;
        params[unit.klipper_key] = {{"lanes", unit.lanes},
                                    {"extruders", unit.extruders},
                                    {"hubs", unit.hubs},
                                    {"buffers", nlohmann::json::array()}};
        helper.feed_status_update(params);
    }

    for (const auto& info : helper.get_unit_infos()) {
        INFO(info.name);
        CHECK(info.topology ==
              (info.type == "Box_Turtle" ? PathTopology::PARALLEL : PathTopology::HUB));
    }

    const auto sys = helper.get_system_info();
    REQUIRE(sys.units.size() == 4);
    CHECK(sys.total_slots == 16);
    const char* const order[] = {"Turtle_1", "vivid_1", "AMS_1", "Turtle_2"};
    int global = 0;
    for (size_t u = 0; u < sys.units.size(); ++u) {
        INFO(sys.units[u].name);
        CHECK(sys.units[u].name.find(order[u]) != std::string::npos);
        CHECK(sys.units[u].slots.size() == 4);
        for (const auto& slot : sys.units[u].slots) {
            CHECK(slot.global_index == global++);
            CHECK(slot.material == "PLA");
            CHECK(slot.color_rgb == 0xFF0000);
        }
    }
    CHECK(global == 16);
}

// Which source decides the current slot: AFC's current_load, the toolchanger
// carriage (#1229), or the lanes' own sensors. "Tooled" is at a toolhead,
// "Loaded" only at the hub. Tool numbers come from Klipper's toolchanger object
// or a lane's map; AFC publishes no current_tool.
TEST_CASE("AFC current slot follows the source with authority over it",
          "[ams][afc][reconciliation][toolchanger][1229]") {
    struct Row {
        const char* name;
        int lanes;
        int tools;          // 0 = no toolchanger
        const char* frames; // JSON array of status frames, fed in order
        int slot;
        std::optional<int> tool;
        std::optional<bool> loaded;
    };
    // Every lane at its own toolhead, as a toolchanger can have at once.
#define ALL_TOOLED                                                                                 \
    R"("AFC_stepper lane0": {"map": "T0", "status": "Tooled", "tool_loaded": true},)"              \
    R"("AFC_stepper lane1": {"map": "T1", "status": "Tooled", "tool_loaded": true},)"              \
    R"("AFC_stepper lane2": {"map": "T2", "status": "Tooled", "tool_loaded": true},)"              \
    R"("AFC_stepper lane3": {"map": "T3", "status": "Tooled", "tool_loaded": true})"
    const Row row = GENERATE(
        Row{"current_load beats the first loaded lane", 4, 0,
            "[{\"AFC\": {\"current_load\": \"lane2\"}, " ALL_TOOLED "}]", 2, std::nullopt, true},
        Row{"a later lane table does not overwrite current_load", 4, 0,
            R"([{"AFC": {"current_load": "lane2"}},
                {"AFC": {"lanes": {"lane0": {"tool_loaded": true}, "lane1": {"tool_loaded": true},
                                   "lane2": {"tool_loaded": true}, "lane3": {"tool_loaded": true}}}}])",
            2, std::nullopt, std::nullopt},
        Row{"stepper-only frames keep AFC's lane", 10, 0,
            R"([{"AFC": {"current_load": "lane9"},
                 "AFC_stepper lane9": {"status": "Tooled", "tool_loaded": true}},
                {"AFC_stepper lane0": {"load": true, "status": "Loaded", "tool_loaded": false}},
                {"AFC_stepper lane3": {"load": false, "status": "None", "tool_loaded": false}}])",
            9, std::nullopt, true},
        Row{"current_load moves to the next lane", 4, 0,
            R"([{"AFC": {"current_load": "lane2"},
                 "AFC_stepper lane2": {"status": "Tooled", "tool_loaded": true}},
                {"AFC": {"current_load": "lane3"},
                 "AFC_stepper lane2": {"status": "Loaded", "tool_loaded": false},
                 "AFC_stepper lane3": {"status": "Tooled", "tool_loaded": true}}])",
            3, std::nullopt, std::nullopt},
        Row{"lane sensors decide when AFC never spoke", 4, 0,
            R"([{"AFC_stepper lane2": {"status": "Tooled", "tool_loaded": true}},
                {"AFC_stepper lane2": {"status": "Loaded", "tool_loaded": false},
                 "AFC_stepper lane3": {"status": "Tooled", "tool_loaded": true}}])",
            3, std::nullopt, std::nullopt},
        Row{"an inactive extruder's lane is ignored", 4, 2,
            R"([{"AFC_stepper lane0": {"map": "T0", "status": "Tooled", "tool_loaded": true},
                 "AFC_stepper lane1": {"map": "T1", "status": "Loaded", "tool_loaded": false}},
                {"AFC": {"current_load": "lane0"}},
                {"AFC_extruder extruder1": {"lane_loaded": "lane1", "tool_start_status": false,
                                            "tool_end_status": false}}])",
            0, 0, std::nullopt},
        Row{"null current_load beats the carriage, which still names the tool", 4, 4,
            R"([{"AFC_stepper lane2": {"map": "T2", "status": "Loaded", "tool_loaded": false}},
                {"AFC": {"current_load": null}, "toolchanger": {"tool_number": 2}}])",
            -1, 2, false},
        Row{"the carriage elects on a frame silent about current_load", 4, 4,
            "[{" ALL_TOOLED R"(}, {"toolchanger": {"tool_number": 2}}])", 2, 2, std::nullopt},
        Row{"that suppression does not outlast its frame", 4, 4,
            "[{" ALL_TOOLED
            R"(}, {"AFC": {"current_load": null}, "toolchanger": {"tool_number": 2}},
                {"toolchanger": {"tool_number": 2}}])",
            2, std::nullopt, true},
        Row{"a named current_load is not the unloaded signal", 4, 4,
            "[{" ALL_TOOLED
            R"(}, {"AFC": {"current_load": "lane1"}, "toolchanger": {"tool_number": 1}}])",
            1, std::nullopt, true});
#undef ALL_TOOLED
    INFO(row.name);

    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_zero_based(row.lanes);
    helper.initialize_slots_from_discovery();
    if (row.tools > 0) {
        helper.setup_toolchanger(row.tools);
    }
    const auto frames = nlohmann::json::parse(row.frames, nullptr, false);
    REQUIRE(frames.is_array());
    for (const auto& frame : frames) {
        helper.feed_status_update(frame);
    }

    const auto info = helper.get_system_info();
    CHECK(info.current_slot == row.slot);
    if (row.tool) {
        CHECK(info.current_tool == *row.tool);
    }
    if (row.loaded) {
        CHECK(info.filament_loaded == *row.loaded);
    }
}

// needs_hot_nozzle decides whether a tapped recovery runs now or after a preheat:
// false on a filament move is a cold extrude, true on a state-only action waits
// on heat it does not need.
TEST_CASE("AFC classifies a fault into the recovery actions the toolhead allows",
          "[ams][afc][classify]") {
    // Action flags: -1 absent, 0 runs cold, 1 needs a hot nozzle.
    struct Row {
        const char* name;
        const char* line;
        bool paused;
        bool error_state;
        std::optional<bool> toolhead;
        bool classified;
        std::optional<std::array<int, 4>> actions; // Resume, Unload, Eject, Recover
    };
    const Row row =
        GENERATE(Row{"jam, toolhead loaded", kJamLine, true, false, true, true,
                     std::array<int, 4>{1, 1, -1, 0}},
                 Row{"jam, toolhead empty", kJamLine, true, false, false, true,
                     std::array<int, 4>{1, -1, 0, 0}},
                 Row{"unknown !! with error_state", "!! Some AFC fault we do not recognize", true,
                     true, std::nullopt, true, std::nullopt},
                 Row{"idle and no error_state", "!! Some AFC fault", false, false, std::nullopt,
                     false, std::nullopt},
                 Row{"narration line", "// AFC_Brush: Clean Nozzle", true, false, std::nullopt,
                     false, std::nullopt},
                 Row{"ok", "ok", true, false, std::nullopt, false, std::nullopt});
    INFO(row.name);

    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    if (row.toolhead) {
        helper.feed_afc_extruder("extruder",
                                 {{"tool_start_status", *row.toolhead}, {"lane_loaded", "lane2"}});
    }
    if (row.error_state) {
        helper.feed_afc_state({{"error_state", true}});
    }
    helix::ClassifyContext ctx;
    ctx.is_paused = row.paused;
    const auto e = helper.classify_error(row.line, ctx);

    REQUIRE(e.has_value() == row.classified);
    if (!row.classified) {
        return;
    }
    CHECK(e->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(e->source == helix::ErrorSource::AFC);
    CHECK_FALSE(e->recovery_actions.empty());
    if (row.line == std::string(kJamLine)) {
        CHECK(e->detail.find("reload filament manually") != std::string::npos);
    }
    if (row.actions) {
        const char* const labels[] = {"Resume", "Unload", "Eject", "Recover"};
        for (size_t i = 0; i < 4; ++i) {
            INFO(labels[i]);
            int flag = -1;
            for (const auto& a : e->recovery_actions) {
                if (a.label == labels[i]) {
                    flag = a.needs_hot_nozzle ? 1 : 0;
                }
            }
            CHECK(flag == (*row.actions)[i]);
        }
    }
}

TEST_CASE("AFC narration maps each console line to its step", "[unit][ams][afc][narration]") {
    struct Row {
        const char* line;
        const char* phase; // nullptr = no step
    };
    // "purge" wording comes out of the poop macro. AFC_Brush says "Clean Nozzle"
    // at the default verbosity and "Move to Brush" above it. "Unloading lane1"
    // contains "loading lane", and the cut macro's retract stays on cut.
    const Row row = GENERATE(
        Row{"Purge", "poop"}, Row{"Purging old filament", "poop"},
        Row{"AFC_Poop: Move To Purge Location", "poop"}, Row{"Loading lane 2 to hub", "feed"},
        Row{"AFC_Brush: Clean Nozzle", "brush"}, Row{"Move to Brush", "brush"},
        Row{"Cutting tip", "cut"}, Row{"Poop", "poop"}, Row{"Kick", "kick"},
        Row{"lane 2 is now loaded in toolhead", "load"}, Row{"Retracting filament", "unload"},
        Row{"Retract", "unload"}, Row{"Unloading lane1", "unload"},
        Row{"Lane lane1 unload done", "unload"}, Row{"AFC_Cut: Retract Filament for Cut", "cut"},
        Row{"Klipper state: ready", nullptr}, Row{"", nullptr});
    INFO(row.line);

    AmsBackendAfcTestHelper afc;
    CHECK(afc.match_narration_phase(row.line) ==
          (row.phase ? std::optional<std::string>(row.phase) : std::nullopt));
}
// The templates follow CHANGE_TOOL (TOOL_UNLOAD then TOOL_LOAD), ordered by first
// occurrence: TOOL_LOAD purges after the feed, then wipes, kicks and wipes
// again, so brush precedes kick.
TEST_CASE("AFC step templates follow the real sequences and AFC.cfg's tip step",
          "[unit][ams][afc][narration][tip_method]") {
    using Ids = std::vector<std::string>;
    struct Row {
        const char* name;
        const char* cfg; // nullptr = AFC.cfg not loaded
        StepOperationType op;
        Ids ids;
    };
    const Row row = GENERATE(
        Row{"swap, stock cfg", AfcTestAccess::kStockAfcCfg, StepOperationType::LOAD_SWAP,
            Ids{"heat", "cut", "unload", "feed", "poop", "brush", "kick", "load"}},
        Row{"fresh load", nullptr, StepOperationType::LOAD_FRESH,
            Ids{"heat", "feed", "poop", "brush", "kick", "load"}},
        Row{"unload, cutter", "[AFC]\ntool_cut: True\n", StepOperationType::UNLOAD,
            Ids{"heat", "cut", "unload"}},
        Row{"unload, tip forming", "[AFC]\nform_tip: True\n", StepOperationType::UNLOAD,
            Ids{"heat", "form_tip", "unload"}},
        Row{"unload, cfg unknown", nullptr, StepOperationType::UNLOAD, Ids{"heat", "unload"}},
        Row{"unload, neither", "[AFC]\ntool_cut: False\nform_tip: False\n",
            StepOperationType::UNLOAD, Ids{"heat", "unload"}});
    INFO(row.name);

    AmsBackendAfcTestHelper afc;
    if (row.cfg) {
        AfcTestAccess::load_afc_cfg(afc, row.cfg);
    }
    Ids ids;
    for (const auto& p : afc.toolchange_phase_template(row.op)) {
        ids.push_back(p.id);
    }
    CHECK(ids == row.ids);
    if (row.ids == Ids{"heat", "form_tip", "unload"}) {
        CHECK(afc.match_narration_phase("AFC-TIP-FORM: Step 2: Retraction & Nozzle Separation") ==
              std::optional<std::string>("form_tip"));
    }
}

// apply_lane_status must represent AFC's CLEARS, not just its values
//
// AFC clears a lane's identity itself. LANE_UNLOAD ends with
// set_spoolID(lane, None), which (when remember_spool is false, the default)
// runs clear_values(): spool_id=None, material='', color='', weight=0.
//
// Helix could not represent any of that. `spool_id: null` fails
// is_number_integer() and kept the old id; `color: ""` threw inside std::stoul
// and was caught as "keep existing colour"; AFC's SET_COLOR with an empty value
// stores the literal '#', which stripped to "" and threw the same way. Only
// `material: ""` actually cleared. So an ejected lane kept showing the previous
// spool's identity and, worse, kept its Spoolman link — which is what aimed a
// later edit at the wrong spool.
//
// The parser's job is firmware truth, including absence. Retention across an
// eject is a policy decision that belongs one layer up, in the override store.

TEST_CASE_METHOD(AfcFourLanes, "AFC parse: null spool_id clears the Spoolman link",
                 "[ams][afc][status]") {
    helper.feed_afc_stepper("lane1", {{"spool_id", 86}});
    REQUIRE(helper.get_system_info().get_slot_global(0)->spoolman_id == 86);

    // AFC's clear_values() emits spool_id: null
    helper.feed_afc_stepper("lane1", {{"spool_id", nullptr}});
    REQUIRE(helper.get_system_info().get_slot_global(0)->spoolman_id == 0);
}

// The empty -> loaded edge is an insert, and spool_id is the plugin's only word
// on what went in: an unnamed lane asks, a named one never does. A first frame
// that already says Loaded is a baseline sighting, not an insert.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "AFC an insert on a lane the plugin names no spool for offers the notice",
                 "[ams][afc][status][1710]") {
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> harness;
    AmsBackendAfcTestHelper& helper = *harness;
    helper.initialize_test_lanes(4);
    helper.initialize_slots_from_discovery();

    SlotInfo info;
    info.material = "PETG";
    info.color_rgb = 0x1188FF;
    helix::test::apply_edit(helper, 0, info);
    REQUIRE(AfcTestAccess::overrides(helper).count(0) == 1);

    std::vector<ToastSeverity> toasts;
    helix::ui::set_test_toast_hook(
        [&](ToastSeverity severity, const std::string&, uint32_t) { toasts.push_back(severity); });
    auto feed = [&](const char* lane, const nlohmann::json& data) {
        helper.feed_afc_stepper(lane, data);
        helix::ui::UpdateQueue::instance().drain();
        return toasts.size();
    };

    CHECK(feed("lane1", {{"status", "Loaded"}}) == 0); // first sighting
    CHECK(feed("lane1", {{"status", "None"}}) == 0);
    CHECK(feed("lane2", {{"status", "None"}}) == 0);
    REQUIRE(feed("lane1", {{"status", "Loaded"}}) == 1);
    CHECK(toasts[0] == ToastSeverity::INFO);
    CHECK(helper.get_system_info().get_slot_global(0)->status == SlotStatus::AVAILABLE);
    CHECK(feed("lane2", {{"spool_id", 86}, {"status", "Loaded"}}) == 1);

    helix::ui::set_test_toast_hook(nullptr);
}

// A lane colour after "#E53935" and then each value. Empty and a bare '#' (what
// SET_COLOR LANE=x COLOR= leaves) clear to the default; three digits expand,
// eight drop the alpha byte; anything else is a parse failure that keeps the
// previous colour, not a clear.
TEST_CASE("AFC parse: lane colour forms", "[ams][afc][status]") {
    struct Row {
        const char* color;
        uint32_t expected;
    };
    const Row rows[] = {
        {"", kAmsDefaultSlotColor}, {"#", kAmsDefaultSlotColor}, {"#F00", 0xFF0000},
        {"#800080FF", 0x800080},    {"#zzzzzz", 0xE53935},       {"#FF0000junk", 0xE53935},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION("\"" << r.color << "\"") {
            AmsBackendAfcTestHelper helper;
            helper.initialize_test_lanes(4);
            helper.initialize_slots_from_discovery();
            helper.feed_afc_stepper("lane1", {{"color", "#E53935"}});
            REQUIRE(helper.get_system_info().get_slot_global(0)->color_rgb == 0xE53935);

            helper.feed_afc_stepper("lane1", {{"color", r.color}});
            CHECK(helper.get_system_info().get_slot_global(0)->color_rgb == r.expected);
        }
    }
}

TEST_CASE_METHOD(AfcFourLanes, "AFC parse: absent fields are retained (deltas, not snapshots)",
                 "[ams][afc][status]") {
    helper.feed_afc_stepper("lane1", {{"spool_id", 86}, {"material", "ASA"}, {"color", "#E53935"}});

    // A weight-only delta must not disturb identity.
    helper.feed_afc_stepper("lane1", {{"weight", 500.0}});

    // get_system_info() returns by value; hold the snapshot in a named local.
    // Binding the pointer to the temporary let it die at the end of the
    // statement, so every check below read freed memory (ASAN: heap-use-after-free).
    const AmsSystemInfo info = helper.get_system_info();
    const auto* slot = info.get_slot_global(0);
    REQUIRE(slot->spoolman_id == 86);
    REQUIRE(slot->material == "ASA");
    REQUIRE(slot->color_rgb == 0xE53935);
    REQUIRE(slot->remaining_weight_g == Catch::Approx(500.0));
}

// can_recover_lane_position — AFC_LANE_RESET has real preconditions
//
// Lane-position recovery has no static capability gate, so the "Reset" menu
// entry was once offered on every AFC lane regardless of state. But AFC_LANE_RESET means
// "retract filament from the bowden back to the hub" (AFC_functions.py), and it
// refuses unless the lane's filament is actually at the hub:
//     if not CUR_HUB.state: AFC_error("Hub is already clear while trying to
//                                      reset '<lane>'"); return
// It also refuses while the toolhead is loaded. Offering it on an ejected lane
// produced exactly that error, which then LATCHED in printer.AFC.message and
// kept re-firing error toasts for the rest of the session (seen on the .112
// BoxTurtle). Reported upstream as AFCProject/AFC-Klipper-Add-On#803.

TEST_CASE_METHOD(AfcFourLanes, "AFC can_recover_lane_position requires filament at the hub",
                 "[ams][afc][reset]") {
    helper.set_discovered_lanes({}, {"Turtle_1"}); // so AFC_hub status updates route
    helper.feed_afc_stepper("lane1", {{"hub", "Turtle_1"}, {"load", true}});

    // Attribution comes from AFC.current_lane, which get_status() populates from
    // AFC.current_loading — set at the top of TOOL_LOAD/TOOL_UNLOAD and cleared
    // only by set_loaded()/set_unloaded() on success. A toolchange that strands
    // filament past the hub therefore leaves this naming the guilty lane, which
    // is what makes the attributed case reachable with the toolhead free.
    // Driving it through feed_afc_state() (rather than the setter) proves
    // apply_afc_state() actually wires the field.
    helper.feed_afc_state({{"current_lane", "lane1"}});

    // loaded_to_hub is latched at prep and never updated (see the [recovery]
    // cases above), so this now drives the real signal: AFC_hub.state.
    SECTION("hub sensor triggered, toolhead free, lane attributed -> reset is possible") {
        helper.feed_afc_hub("Turtle_1", {{"state", true}});
        CHECK(helper.can_recover_lane_position(0));
    }

    SECTION("hub sensor clear -> reset refused") {
        helper.feed_afc_hub("Turtle_1", {{"state", false}});
        CHECK_FALSE(helper.can_recover_lane_position(0));
    }

    SECTION("toolhead loaded -> reset refused even with hub sensor triggered") {
        helper.feed_afc_hub("Turtle_1", {{"state", true}});
        helper.feed_afc_state({{"current_load", "lane1"}});
        CHECK_FALSE(helper.can_recover_lane_position(0));
    }

    SECTION("AFC names no lane -> reset refused despite a triggered hub") {
        helper.feed_afc_hub("Turtle_1", {{"state", true}});
        helper.feed_afc_state({{"current_lane", nullptr}});
        CHECK_FALSE(helper.can_recover_lane_position(0));
    }

    SECTION("lane's own load switch clear -> reset refused") {
        helper.feed_afc_hub("Turtle_1", {{"state", true}});
        helper.feed_afc_stepper("lane1", {{"load", false}});
        CHECK_FALSE(helper.can_recover_lane_position(0));
    }

    SECTION("out-of-range slot is never resettable") {
        helper.feed_afc_hub("Turtle_1", {{"state", true}});
        CHECK_FALSE(helper.can_recover_lane_position(99));
        CHECK_FALSE(helper.can_recover_lane_position(-1));
    }
}

// AFC's own clears (spool_id null, empty color) empty the firmware reading. The
// user's identity lives in the override store, which also holds what AFC cannot:
// brand, spool name, total weight, color name, filament and vendor ids.

// A fresh lane given a weight states a total too. AFC holds the remaining
// weight on its lane's meter and has no command for a total, so the total lands
// only in HelixScreen's own record: the edit settles once AFC's meter and that
// record both state what was saved.
TEST_CASE("AFC edit on a fresh unlinked lane settles once AFC echoes what it holds",
          "[ams][afc][override][afc-edit-echo]") {
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    MockPrinter printer;
    helix::test::RegisteredBackend<helix::test::WiredBackend<AmsBackendAfc>> afc_reg(&printer.api);
    auto& afc = *afc_reg;
    afc.set_discovered_lanes({"lane1", "lane2"}, {});
    REQUIRE(afc.start().success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    afc.fire_status({{"AFC_stepper lane1", {{"status", "Loaded"}, {"weight", 0.0}}}});

    const SlotInfo original = afc.get_slot_info(0);
    SlotInfo edit = original;
    edit.material = "PLA";
    edit.color_rgb = 0xFFFFFF;
    edit.remaining_weight_g = 1000.0f;
    edit.total_weight_g = 1000.0f;
    REQUIRE(afc.commit_user_edit(0, original, edit).success());
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // A weight AFC reports that is not the edit's leaves the edit waiting.
    afc.fire_status(
        {{"AFC_stepper lane1", {{"material", "PLA"}, {"color", "#FFFFFF"}, {"weight", 990.0}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    {
        const auto waiting = helix::ams::lane_sources(afc_reg.lane(0)).pending;
        REQUIRE(waiting.has_value());
        CHECK(waiting->remaining_weight_g.has_value());
    }

    afc.fire_status(
        {{"AFC_stepper lane1", {{"material", "PLA"}, {"color", "#FFFFFF"}, {"weight", 1000.0}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const auto pending = helix::ams::lane_sources(afc_reg.lane(0)).pending;
    CHECK_FALSE((pending && pending->remaining_weight_g.has_value()));
    CHECK_FALSE((pending && pending->total_weight_g.has_value()));
    CHECK_FALSE(pending.has_value());
    CHECK(afc.get_slot_info(0).total_weight_g == Catch::Approx(1000.0f));
    const nlohmann::json record =
        printer.client.mock_db_get(AmsBackendAfc::kOverrideNamespace, "lane1");
    REQUIRE(record.contains("total_weight_g"));
    CHECK(record["total_weight_g"].get<double>() == Catch::Approx(1000.0));
}

// AFC meters a lane's weight down in fractions of a gram while it prints, and a
// step in the editor keeps the fraction. SET_WEIGHT stores whole grams, so the
// edit settles on the weight AFC holds rather than on the fraction.
TEST_CASE("AFC edit stepped from a metered weight settles on the whole grams AFC stores",
          "[ams][afc][override][afc-edit-echo]") {
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    MockPrinter printer;
    helix::test::RegisteredBackend<helix::test::WiredBackend<AmsBackendAfc>> afc_reg(&printer.api);
    auto& afc = *afc_reg;
    afc.set_discovered_lanes({"lane1", "lane2"}, {});
    REQUIRE(afc.start().success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    afc.fire_status(
        {{"AFC_stepper lane1",
          {{"status", "Loaded"}, {"material", "PLA"}, {"color", "#0097D2"}, {"weight", 919.7}}}});

    const SlotInfo original = afc.get_slot_info(0);
    SlotInfo edit = original;
    edit.remaining_weight_g = original.remaining_weight_g + 10.0f;
    REQUIRE(afc.commit_user_edit(0, original, edit).success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(helix::ams::lane_sources(afc_reg.lane(0)).pending.has_value());

    afc.fire_status({{"AFC_stepper lane1", {{"weight", 930.0}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK_FALSE(helix::ams::lane_sources(afc_reg.lane(0)).pending.has_value());
    CHECK(afc.get_slot_info(0).remaining_weight_g == Catch::Approx(930.0f));
}

// Binding a spool makes AFC fetch it from Spoolman and take its material, color
// and remaining weight, so the edit sends none of them and settles on what AFC
// reports, whether or not the spool's record holds what the edit stated: the
// edit may name the type more precisely ("ABS+" for a filament Spoolman
// records as "ABS"), or carry a color or weight Spoolman never received.
TEST_CASE("AFC spool link settles on the material, color and weight AFC takes from Spoolman",
          "[ams][afc][override][afc-edit-echo]") {
    struct Fetched {
        const char* material;
        const char* color;
        double weight;
    };
    const Fetched fetched =
        GENERATE(Fetched{"ABS+", "#E53935", 812.4}, Fetched{"ABS", "#C62828", 790.0});
    CAPTURE(fetched.material, fetched.color, fetched.weight);
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> helper_reg;
    AmsBackendAfcTestHelper& helper = *helper_reg;
    helper.initialize_test_lanes(2);
    helper.initialize_slots_from_discovery();
    helper.feed_afc_stepper(
        "lane1",
        {{"status", "Loaded"}, {"material", "PLA"}, {"color", "#0097D2"}, {"weight", 500.0}});

    const SlotInfo original = helper.get_slot_info(0);
    SlotInfo edit = original;
    edit.spoolman_id = 42;
    edit.material = "ABS+";
    edit.color_rgb = 0xE53935;
    edit.remaining_weight_g = 812.4f;
    helper.clear_captured_gcodes();
    REQUIRE(helper.commit_user_edit(0, original, edit).success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(helix::ams::lane_sources(helper_reg.lane(0)).pending.has_value());
    CHECK(helper.has_gcode("SET_SPOOL_ID LANE=lane1 SPOOL_ID=42"));
    CHECK_FALSE(helper.has_gcode_starting_with("SET_COLOR"));
    CHECK_FALSE(helper.has_gcode_starting_with("SET_MATERIAL"));
    CHECK_FALSE(helper.has_gcode_starting_with("SET_WEIGHT"));

    helper.feed_afc_stepper("lane1", {{"spool_id", 42},
                                      {"material", fetched.material},
                                      {"color", fetched.color},
                                      {"weight", fetched.weight}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK_FALSE(helix::ams::lane_sources(helper_reg.lane(0)).pending.has_value());
    CHECK(helper.get_slot_info(0).material == fetched.material);
}

TEST_CASE("AFC override survives an eject that clears firmware fields", "[ams][afc][override]") {
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> helper_reg;
    AmsBackendAfcTestHelper& helper = *helper_reg;
    helper.initialize_test_lanes(4);
    helper.initialize_slots_from_discovery();

    // User attaches identity to lane 1, through both halves of a commit: the
    // backend write and the declaration that stands behind it.
    SlotInfo info = helper.get_slot_info(0);
    info.brand = "Likesilk";
    info.spool_name = "Black ASA";
    info.spoolman_id = 86;
    info.spoolman_filament_id = 55;
    info.material = "ASA";
    info.color_rgb = 0x1A1A1A;
    info.total_weight_g = 1000.0f;
    helix::test::edit_slot_as_user(helper, 0, info);
    REQUIRE(helper.get_slot_info(0).spoolman_filament_id == 55);

    // AFC ejects the lane: clear_values() nulls spool_id and empties
    // colour/material, and apply_lane_status now represents that faithfully.
    helper.feed_afc_stepper(
        "lane1", {{"spool_id", nullptr}, {"material", ""}, {"color", ""}, {"status", "None"}});

    const SlotInfo after = helper.get_slot_info(0);

    // Identity the user attached is re-supplied by the override layer.
    CHECK(after.brand == "Likesilk");
    CHECK(after.spool_name == "Black ASA");
    CHECK(after.spoolman_id == 86);
    CHECK(after.spoolman_filament_id == 55);
    CHECK(after.total_weight_g == Catch::Approx(1000.0f));
}

TEST_CASE_METHOD(AfcFourLanes, "AFC clearing a lane drops its identity and every handle",
                 "[ams][afc][override][1625][1661]") {
    SlotInfo info;
    info.brand = "Likesilk";
    info.spoolman_id = 86;
    info.material = "ASA";
    helix::test::apply_edit(helper, 0, info);
    helper.set_lane_spoolman_link(0, 86, 77, 3);
    REQUIRE(helper.get_slot_info(0).spoolman_filament_id == 77);

    helper.captured_gcodes.clear();
    helper.clear_slot_override(0);
    // An unlinked clear sends no SET_SPOOL_ID, so each field is named.
    for (const char* gcode : {"SET_MATERIAL LANE=lane1 MATERIAL=", "SET_COLOR LANE=lane1 COLOR=",
                              "SET_WEIGHT LANE=lane1 WEIGHT=0"}) {
        CAPTURE(gcode);
        CHECK(helper.has_gcode(gcode));
    }

    helper.feed_afc_stepper("lane1", {{"spool_id", nullptr}, {"material", ""}});
    const SlotInfo after = helper.get_slot_info(0);
    CHECK(after.brand.empty());
    CHECK(after.spoolman_id == 0);
    CHECK(after.spoolman_filament_id == 0);
    CHECK(after.spoolman_vendor_id == 0);
}

TEST_CASE("AFC unit rebuild keeps the hub reading it took before the unit arrived",
          "[ams][afc][mixed][hub_strand]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_zero_based(4);
    helper.initialize_slots_from_discovery();
    // The hub reads filament before AFC has described the unit that owns it.
    helper.set_hub_sensor("Ace_1", true);

    nlohmann::json afc_state;
    afc_state["units"] = nlohmann::json::array({"ACE Ace_1"});
    afc_state["lanes"] = nlohmann::json::array({"lane0", "lane1", "lane2", "lane3"});
    afc_state["extruders"] = nlohmann::json::array({"extruder"});
    helper.feed_afc_state(afc_state);

    nlohmann::json params;
    params["AFC_ACE Ace_1"] = {
        {"lanes", nlohmann::json::array({"lane0", "lane1", "lane2", "lane3"})},
        {"extruders", nlohmann::json::array({"extruder"})},
        {"hubs", nlohmann::json::array({"Ace_1"})},
        {"buffers", nlohmann::json::array()}};
    helper.feed_status_update(params);

    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].has_hub_sensor);
    CHECK(info.units[0].hub_sensor_triggered);
}
