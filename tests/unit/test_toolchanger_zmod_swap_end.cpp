// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_state.h"
#include "test_helpers/toolchanger_test_access.h"
#include "test_helpers/zmod_c5_wiring.h"

#include <chrono>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;
using helix::test::wire_zmod;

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
