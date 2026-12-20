// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_state.h"
#include "test_helpers/toolchanger_test_access.h"
#include "test_helpers/zmod_c5_wiring.h"

#include <chrono>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;
using helix::test::wire_zmod;
using helix::test::wire_zmod_with;
using helix::test::zmod_c5_afclite_discovery;

namespace {

/// The active step operation is process-wide; restore the default for later
/// cases in other files.
struct RestoreStepOperation {
    ~RestoreStepOperation() {
        AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
    }
};

} // namespace

TEST_CASE("A Z-Mod swap the screen did not start runs until Klipper goes idle",
          "[toolchanger][zmod][steps][2278]") {
    // An _T_IN typed into Mainsail, or the pick a print's start sequence makes,
    // is a genuine swap the screen did not start; the marker reports it the
    // same way. Z-Mod never narrates its end, and no gcode ack of ours
    // resolves it, so Klipper going idle is what says it is over.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});

    RestoreStepOperation restore_step_operation;
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_FRESH);

    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T0: 1 of 5...");
    CHECK(tc.get_system_info().action == AmsAction::SELECTING);
    // Fresh mount: picking is the only step.
    CHECK(tc.get_system_info().operation_phase == 0);

    // Running: Klipper executes the macro, and the carriage seats the tool.
    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    tc.feed(json{{"zmod_color", {{"active_tool_id", 0}}}});
    CHECK(tc.get_system_info().is_busy());

    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(tc.get_system_info().is_busy());
    CHECK(tc.get_system_info().operation_phase < 0);

    // A change that opens while Klipper already reads Printing (a print start
    // sequence) ends on the same idle, and not between its two halves.
    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Unload attempt for T0: 1 of 5...");
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T2: 1 of 5...");
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::SELECTING);
    tc.feed(json{{"idle_timeout", {{"state", "Idle"}}}});
    CHECK_FALSE(tc.get_system_info().is_busy());
}

TEST_CASE("A Z-Mod swap Klipper never reports running ends after a quiet grace",
          "[toolchanger][zmod][steps][2278]") {
    // A marker whose macro makes no motion (a pick of the mounted tool), or a
    // Printing that starts and ends inside one status batch, leaves no
    // Printing frame to wait for. Frames keep arriving all the same.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    auto now = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
    ToolChangerTestAccess::set_feed_clock(tc, [&now] { return now; });
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});
    RestoreStepOperation restore_step_operation;

    const json heartbeat{{"extruder", {{"temperature", 25.1}}}};
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T1: 1 of 5...");
    REQUIRE(tc.get_system_info().action == AmsAction::SELECTING);

    // Inside the grace a frame ends nothing: a real swap has not moved yet.
    now += AmsBackendToolChanger::kMarkerSwapQuietGrace - std::chrono::seconds(1);
    tc.feed(heartbeat);
    CHECK(tc.get_system_info().is_busy());

    now += std::chrono::seconds(2);
    tc.feed(heartbeat);
    CHECK(tc.get_system_info().action == AmsAction::IDLE);

    // While Klipper reads Printing the swap is still running, however long it
    // takes: only its own idle ends it.
    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T2: 1 of 5...");
    now += AmsBackendToolChanger::kMarkerSwapQuietGrace * 10;
    tc.feed(heartbeat);
    CHECK(tc.get_system_info().is_busy());

    // A dropped connection loses Klipper's state, not the swap: the frames
    // after the reconnect end it, or the grace does, counted from the drop.
    tc.on_connection_lost();
    now += std::chrono::seconds(1);
    tc.feed(heartbeat);
    CHECK(tc.get_system_info().is_busy());
    now += AmsBackendToolChanger::kMarkerSwapQuietGrace;
    tc.feed(heartbeat);
    CHECK_FALSE(tc.get_system_info().is_busy());
}

namespace {

/// The console of the observed Creator 5 Pro load of tool 3, in the order it
/// printed, up to the end of the feed.
const std::vector<std::string> kObservedLoadToFeed = {
    "// Grab attempt for T3: 1 of 5...",
    "// X-Offset: 0.0000 _T_IN",
    "// Head: T3",
    "// Waiting for temperature normalization. Extruder: 248.0-252.0 T3 _T_IN_ZCOLOR",
    "// Temperature normalization completed T3 _T_IN_ZCOLOR",
    "// Reset Motion Sensor fm_ex3: reset ...",
};
const std::vector<std::string> kObservedLoadDock = {
    "// Head: T3",
    "// Unload attempt for T3: 1 of 5...",
    "// X-Offset: 0.0000 _T_OUT",
    "// Y-Offset: 0.0000 _T_OUT",
    "// Head: -1",
    "// Z-Offset: 0.0000 _T_OUT",
};

void replay(ToolChangerHelper& tc, const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        ToolChangerTestAccess::feed_zmod_marker(tc, line);
    }
}

/// A C5 whose firmware loads a head itself, idle, with nothing on the carriage.
void ready_c5_loader(ToolChangerHelper& tc, int mounted = -1) {
    wire_zmod_with(tc, zmod_c5_afclite_discovery());
    tc.feed(json{{"zmod_color", {{"active_tool_id", mounted}}}});
    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});
}

} // namespace

TEST_CASE("A load the firmware runs ends on its macro ack though the markers moved the action",
          "[toolchanger][zmod][dispatch]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    REQUIRE(tc.load_filament(3).success());
    REQUIRE(tc.ack_count() == 1);
    CHECK(tc.sent().back().find("CHANGE_TOOL") != std::string::npos);

    replay(tc, kObservedLoadToFeed);
    replay(tc, kObservedLoadDock);
    REQUIRE(tc.get_system_info().is_busy());

    tc.ack(0);
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.get_system_info().operation_phase < 0);
}

TEST_CASE("An older macro ack resolves nothing of a newer load", "[toolchanger][zmod][dispatch]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    REQUIRE(tc.load_filament(3).success());
    tc.reject_last_send(MoonrakerErrorType::UNKNOWN, "rejected");
    REQUIRE_FALSE(tc.get_system_info().is_busy());

    REQUIRE(tc.load_filament(3).success());
    REQUIRE(tc.ack_count() == 2);
    replay(tc, kObservedLoadToFeed);

    tc.ack(0);
    CHECK(tc.get_system_info().is_busy());
    tc.ack(1);
    CHECK_FALSE(tc.get_system_info().is_busy());
}

TEST_CASE("A macro ack does not hide a fault the firmware raised during the load",
          "[toolchanger][zmod][dispatch]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    REQUIRE(tc.load_filament(3).success());
    replay(tc, kObservedLoadToFeed);
    tc.feed(json{{"zmod_afclite", {{"current_state", "idle"}, {"error_state", true}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);

    tc.ack(0);
    CHECK(tc.get_system_info().action == AmsAction::ERROR);
}

TEST_CASE("A console pickup after a resolved load opens and ends as a marker swap",
          "[toolchanger][zmod][dispatch]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    REQUIRE(tc.load_filament(3).success());
    replay(tc, kObservedLoadToFeed);
    replay(tc, kObservedLoadDock);
    tc.ack(0);
    REQUIRE_FALSE(tc.get_system_info().is_busy());

    // PURGE_FILAMENT typed into the console picks the tool up.
    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T3: 1 of 5...");
    CHECK(tc.get_system_info().action == AmsAction::SELECTING);
    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});
    CHECK_FALSE(tc.get_system_info().is_busy());
    CHECK(tc.get_system_info().operation_phase < 0);
}

TEST_CASE("A firmware load's step bar walks pick, heat, load, dock from the console",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    RestoreStepOperation restore_step_operation;
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_FRESH);
    REQUIRE(tc.load_filament(3).success());

    const auto model = tc.get_operation_step_model(StepOperationType::LOAD_FRESH);
    REQUIRE_FALSE(model.suppressed);
    REQUIRE(model.steps.size() == 4);
    const std::vector<AmsAction> actions = {AmsAction::SELECTING, AmsAction::HEATING,
                                            AmsAction::LOADING, AmsAction::UNLOADING};
    for (size_t i = 0; i < actions.size(); ++i) {
        CHECK(model.steps[i].coarse == actions[i]);
    }
    CHECK(tc.get_system_info().operation_phase < 0);

    const auto lit = [&] {
        const int phase = tc.get_system_info().operation_phase;
        // The heading is the lit step's action.
        if (phase >= 0) {
            CHECK(tc.get_system_info().action == actions[static_cast<size_t>(phase)]);
        }
        return phase;
    };
    ToolChangerTestAccess::feed_zmod_marker(tc, kObservedLoadToFeed[0]);
    CHECK(lit() == 0);
    ToolChangerTestAccess::feed_zmod_marker(tc, kObservedLoadToFeed[1]);
    CHECK(lit() == 0);
    // The wait line carries _T_IN_ZCOLOR and is a heat, not another pick.
    ToolChangerTestAccess::feed_zmod_marker(tc, kObservedLoadToFeed[3]);
    CHECK(lit() == 1);
    // A late pick echo never takes the bar back.
    ToolChangerTestAccess::feed_zmod_marker(tc, kObservedLoadToFeed[1]);
    CHECK(lit() == 1);
    ToolChangerTestAccess::feed_zmod_marker(tc, kObservedLoadToFeed[4]);
    CHECK(lit() == 2);
    replay(tc, kObservedLoadDock);
    CHECK(lit() == 3);

    tc.ack(0);
    CHECK(tc.get_system_info().operation_phase < 0);
}

TEST_CASE("A firmware load of the mounted tool may skip its pick step",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc, /*mounted=*/3);
    RestoreStepOperation restore_step_operation;
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_FRESH);
    REQUIRE(tc.load_filament(3).success());

    const auto model = tc.get_operation_step_model(StepOperationType::LOAD_FRESH);
    REQUIRE(model.steps.size() == 4);
    CHECK(model.steps.front().optional);
    CHECK(model.steps[1].coarse == AmsAction::HEATING);

    ToolChangerTestAccess::feed_zmod_marker(tc, kObservedLoadToFeed[3]);
    CHECK(tc.get_system_info().operation_phase == 1);
}

TEST_CASE("A firmware load from unhomed motors shows homing, and an early dock lights nothing",
          "[toolchanger][zmod][steps]") {
    // Observed on a Creator 5 Pro with tool 4 mounted and the motors off: the
    // firmware homes, docks the mounted tool, homes Z, picks the tool again,
    // then heats and loads.
    ToolChangerHelper tc(4);
    ready_c5_loader(tc, /*mounted=*/3);
    tc.set_homed(false);
    RestoreStepOperation restore_step_operation;
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_FRESH);
    REQUIRE(tc.load_filament(3).success());

    const auto model = tc.get_operation_step_model(StepOperationType::LOAD_FRESH);
    REQUIRE(model.steps.size() == 5);
    CHECK(model.steps.back().coarse == AmsAction::UNLOADING);
    // Homing is under way from the dispatch, and its heading agrees.
    CHECK(tc.get_system_info().operation_phase == 0);
    const AmsAction homing_action = tc.get_system_info().action;
    CHECK(homing_action == model.steps[0].coarse);

    replay(tc,
           {"// Slot 4 Config (PLA): ...", "// Head: T3", "BED_MESH_CLEAR // _T_OUT",
            "// Unload attempt for T3: 1 of 5...", "// X-Offset: 0.0000 _T_OUT", "// Head: -1"});
    // The mounted tool going back to its dock is not the load's final dock.
    CHECK(tc.get_system_info().operation_phase == 0);

    tc.feed(json{{"toolhead", {{"homed_axes", "xyz"}}}});
    CHECK(tc.get_system_info().operation_phase == 1);
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T3: 1 of 5...");
    CHECK(tc.get_system_info().operation_phase == 1);
    ToolChangerTestAccess::feed_zmod_marker(tc, "// X-Offset: 0.0000 _T_IN");
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Head: T3");
    CHECK(tc.get_system_info().operation_phase == 1);
    // LOAD_FILAMENT says what it will do before it heats: nozzle at 177 C, no
    // target yet.
    tc.set_head_heat(3, 177.0f, 0.0f);
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "info Loading filament at 240.0 for 125.0mm at 3.33 mm/s");
    CHECK(tc.get_system_info().operation_phase == 2);
    tc.set_head_heat(3, 200.0f, 240.0f);
    CHECK(tc.get_system_info().operation_phase == 2);
    // The load starts when the head reaches its target.
    tc.set_head_heat(3, 239.5f, 240.0f);
    CHECK(tc.get_system_info().operation_phase == 3);
    replay(tc, kObservedLoadDock);
    CHECK(tc.get_system_info().operation_phase == 4);
}

TEST_CASE("A firmware load from a homed machine has no homing step", "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    RestoreStepOperation restore_step_operation;
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_FRESH);
    REQUIRE(tc.load_filament(3).success());
    CHECK(tc.get_operation_step_model(StepOperationType::LOAD_FRESH).steps.size() == 4);
    CHECK(tc.get_system_info().operation_phase < 0);
}

TEST_CASE("A LOAD_FILAMENT typed into the console reads as heating, then loading, until idle",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc, /*mounted=*/3);
    tc.set_head_heat(3, 177.0f, 0.0f);

    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "info Loading filament at 240.0 for 125.0mm at 3.33 mm/s");
    CHECK(tc.get_system_info().action == AmsAction::HEATING);
    tc.set_head_heat(3, 239.5f, 240.0f);
    CHECK(tc.get_system_info().action == AmsAction::LOADING);
    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});
    CHECK_FALSE(tc.get_system_info().is_busy());
    CHECK(tc.get_system_info().operation_phase < 0);
}

TEST_CASE("A load from a head already at its target passes heating at once",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc, /*mounted=*/3);
    tc.set_head_heat(3, 240.0f, 240.0f);
    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "info Loading filament at 240.0 for 125.0mm at 3.33 mm/s");
    CHECK(tc.get_system_info().action == AmsAction::LOADING);
}

TEST_CASE("A console pickup that goes on to load reads as loading, not as a swap",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc);
    tc.set_head_heat(3, 240.0f, 240.0f);

    tc.feed(json{{"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T3: 1 of 5...");
    REQUIRE(tc.get_system_info().action == AmsAction::SELECTING);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 3}}}});
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "info Loading filament at 240.0 for 125.0mm at 3.33 mm/s");
    CHECK(tc.get_system_info().action == AmsAction::LOADING);
    tc.feed(json{{"idle_timeout", {{"state", "Ready"}}}});
    CHECK_FALSE(tc.get_system_info().is_busy());
}

TEST_CASE("A load line inside a running print opens no console load",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc, /*mounted=*/3);
    tc.set_head_heat(3, 240.0f, 240.0f);

    tc.feed(
        json{{"print_stats", {{"state", "printing"}}}, {"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "info Loading filament at 240.0 for 125.0mm at 3.33 mm/s");
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(tc.get_system_info().is_busy());
}

TEST_CASE("A load line in a paused print still reads as a console load",
          "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    ready_c5_loader(tc, /*mounted=*/3);
    tc.set_head_heat(3, 240.0f, 240.0f);

    tc.feed(
        json{{"print_stats", {{"state", "paused"}}}, {"idle_timeout", {{"state", "Printing"}}}});
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "info Loading filament at 240.0 for 125.0mm at 3.33 mm/s");
    CHECK(tc.get_system_info().action == AmsAction::LOADING);
}
