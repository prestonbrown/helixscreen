// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolchanger_medusahc.cpp
 * @brief klipper-toolchanger init states, and the feeder MedusaHC adds.
 *
 * klipper-toolchanger boots 'uninitialized' and initializes on the first tool pick when
 * initialize_on is first-use, so that state must not read as busy; 'initializing' homes and
 * moves the carriage, so it must. MedusaHC (Irbis3D/MedusaHC) ships initialize_on: manual and
 * stays 'uninitialized' until INITIALIZE_TOOLCHANGER, which the Reset button sends. Its
 * feeder is a [servo my_servo] driven by OPEN/CLOSE.
 */

#include "../test_helpers/notice_capture.h"
#include "../test_helpers/step_operation_helpers.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "error_event.h"
#include "printer_discovery.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;

namespace {

/// A stock upstream MedusaHC object list — see test_medusahc_detection.cpp.
PrinterDiscovery medusahc_discovery() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3",
                                  "pin_watch io", "servo my_servo", "extruder"}));
    return hw;
}

PrinterDiscovery plain_toolchanger_discovery() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "extruder"}));
    return hw;
}

/// Discovery for a changer whose own extra does the swapping: no [toolchanger],
/// tools enumerated off the extruders.
PrinterDiscovery standalone_medusahc_discovery(int tools) {
    auto objects = json::array({"pin_watch io", "medusahc", "toolhead", "gcode_macro DROP_TOOL"});
    for (int i = 0; i < tools; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
        objects.push_back(i == 0 ? std::string("extruder") : "extruder" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

} // namespace

// An uninitialized changer refuses a tool tap rather than letting it through.
// On initialize_on: manual (what MedusaHC ships) Klipper rejects the select,
// that rejection only logs, and the optimistic SELECTING dispatch stamped is
// never unwound: is_busy() would refuse every later op until a restart, since
// Moonraker republishes only changed fields. The refusal clears with Reset,
// which sends INITIALIZE_TOOLCHANGER. An initializing changer is moving the
// carriage, so it is busy too. The detail is a catalog key for a word we know,
// empty where the translated action says it, and the raw word otherwise.
TEST_CASE("A toolchanger's status maps to an action, and the unready ones refuse a tap",
          "[ams][toolchanger][coldstart]") {
    struct Row {
        const char* status;
        int tool;
        AmsAction action;
        bool refuses_tap;
        const char* detail;
    };
    const Row rows[] = {
        {"uninitialized", -1, AmsAction::RESETTING, true, "Not Initialized"},
        {"initializing", -1, AmsAction::RESETTING, true, "Initializing..."},
        {"ready", 0, AmsAction::IDLE, false, ""},
        {"changing", 0, AmsAction::SELECTING, false, "Tool swap"},
        {"error", -1, AmsAction::ERROR, false, ""},
    };
    for (const auto& row : rows) {
        INFO(row.status);
        ToolChangerHelper h(4);
        h.feed_status(row.status, row.tool);
        CHECK(h.get_current_action() == row.action);
        CHECK(h.get_system_info().operation_detail == row.detail);
        if (row.refuses_tap) {
            CHECK(h.get_system_info().is_busy());
            CHECK_FALSE(h.change_tool(2).success());
            CHECK(h.sent().empty());
        }
    }
}

// Feeder

TEST_CASE("A MedusaHC opens and closes its feeder; a plain changer has none",
          "[ams][toolchanger][feeder]") {
    ToolChangerHelper h(4);
    h.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    h.set_feeder(helix::toolchanger_addon::resolve_feeder(medusahc_discovery()));
    h.feed_status("ready", 0);
    REQUIRE(h.supports_feeder_control());

    auto actions = h.get_device_actions();
    REQUIRE(actions.size() == 2);
    CHECK(actions[0].id == "open_feeder");
    CHECK(actions[1].id == "close_feeder");
    // A BUTTON with no section renders nowhere in the device overlay.
    CHECK(actions[0].type == helix::printer::ActionType::BUTTON);
    CHECK_FALSE(actions[0].section.empty());
    CHECK_FALSE(h.get_device_sections().empty());

    for (bool open : {true, false}) {
        h.feed(json{
            {"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", open}}}});
        CHECK(h.feeder_open() == open);
    }

    REQUIRE(h.execute_device_action("open_feeder").success());
    REQUIRE(h.execute_device_action("close_feeder").success());
    REQUIRE(h.set_feeder_open(true).success());
    REQUIRE(h.set_feeder_open(false).success());
    CHECK(h.sent() == std::vector<std::string>{"OPEN", "CLOSE", "OPEN", "CLOSE"});
    CHECK_FALSE(h.execute_device_action("purge_everything").success());
    CHECK(h.sent().size() == 4);

    ToolChangerHelper plain(4);
    plain.feed_status("ready", 0);
    CHECK_FALSE(plain.supports_feeder_control());
    CHECK_FALSE(plain.feeder_open());
    CHECK_FALSE(plain.set_feeder_open(true).success());
    CHECK_FALSE(plain.execute_device_action("open_feeder").success());
    CHECK(plain.get_device_actions().empty());
    CHECK(plain.get_device_sections().empty());
    CHECK(plain.sent().empty());
}

// Clean nozzle

TEST_CASE("Clean nozzle is offered with a CLEAN macro and runs only with a tool mounted",
          "[ams][toolchanger][medusahc][clean]") {
    auto clean_gcode = [](const json& objects) {
        PrinterDiscovery hw;
        hw.parse_objects(objects);
        return toolchanger_addon::clean_nozzle_gcode(hw);
    };
    // The controller's MHC_CLEAN is a native command nothing can detect; CLEAN
    // is the [gcode_macro] MHC_macros.cfg wraps it in.
    CHECK(clean_gcode({"pin_watch io", "medusahc", "gcode_macro CLEAN", "extruder"}) == "CLEAN");
    CHECK(clean_gcode({"pin_watch io", "medusahc", "extruder"}).empty());
    CHECK(clean_gcode({"toolchanger", "tool T0", "tool T1", "gcode_macro CLEAN"}).empty());

    const auto find_clean = [](const std::vector<helix::printer::DeviceAction>& actions) {
        const auto it = std::find_if(actions.begin(), actions.end(),
                                     [](const auto& a) { return a.id == "clean_nozzle"; });
        return it == actions.end() ? std::optional<helix::printer::DeviceAction>{}
                                   : std::optional<helix::printer::DeviceAction>{*it};
    };
    ToolChangerHelper none(4);
    CHECK_FALSE(find_clean(none.get_device_actions()).has_value());

    ToolChangerHelper tc(4);
    tc.set_clean_nozzle_gcode("CLEAN");
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", -1}}}});

    auto parked = find_clean(tc.get_device_actions());
    REQUIRE(parked.has_value());
    CHECK(parked->type == helix::printer::ActionType::BUTTON);
    CHECK(parked->moves_machine); // greyed, and refused, while a print runs
    CHECK_FALSE(parked->section.empty());
    CHECK_FALSE(parked->enabled);
    CHECK_FALSE(parked->disable_reason.empty());
    CHECK_FALSE(tc.execute_device_action("clean_nozzle").success());
    CHECK(tc.sent().empty());

    tc.feed(json{{"medusahc", {{"current_tool", 2}}}});
    auto mounted = find_clean(tc.get_device_actions());
    REQUIRE(mounted.has_value());
    CHECK(mounted->enabled);
    REQUIRE(tc.execute_device_action("clean_nozzle").success());
    CHECK(tc.sent() == std::vector<std::string>{"CLEAN"});
    const auto sections = tc.get_device_sections();
    CHECK(std::any_of(sections.begin(), sections.end(),
                      [&](const auto& s) { return s.id == mounted->section; }));
}

// Dock sensors stamp the slots
//
// A dock reporting empty for a tool that is not on the head means the hot end has been taken
// out of the machine.

TEST_CASE("An empty dock stamps its slot EMPTY", "[ams][toolchanger][docks]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));

    tc.feed(json{{"medusahc",
                  {{"operation", "idle"},
                   {"current_tool", 1},
                   {"sensors", {{"e", 1}, {"t0", 1}, {"t1", 0}, {"t2", 0}, {"t3", 1}}}}}});

    auto info = tc.get_system_info();
    REQUIRE(info.units.size() == 1);
    const auto& slots = info.units[0].slots;
    REQUIRE(slots.size() == 4);
    CHECK(slots[0].status == SlotStatus::AVAILABLE); // docked
    CHECK(slots[1].status == SlotStatus::LOADED);    // on the head
    CHECK(slots[2].status == SlotStatus::EMPTY);     // dock empty, not mounted
    CHECK(slots[3].status == SlotStatus::AVAILABLE);
    // A docked tool carries its own hot end and strand; an ejected one draws none.
    CHECK(tc.get_slot_filament_segment(2) == PathSegment::NONE);
    CHECK(tc.get_slot_filament_segment(0) == PathSegment::NOZZLE);
    CHECK(tc.get_slot_filament_segment(1) == PathSegment::NOZZLE);
}

// Which command drives the swap

TEST_CASE("Each changer mounts and unmounts with its own commands",
          "[ams][toolchanger][commands]") {
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        const char* mount;   // for tool 2
        const char* unmount; // null: not sent here
    };
    const Row rows[] = {
        {"klipper-toolchanger", plain_toolchanger_discovery(), "SELECT_TOOL TOOL=\"tool T2\"",
         nullptr},
        {"no klipper-toolchanger", standalone_medusahc_discovery(3), "T2", "DROP_TOOL"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const int count = row.unmount ? 3 : 4;
        ToolChangerHelper tc(count);
        tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(row.hw));
        if (row.unmount) {
            tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(row.hw));
            // No toolchanger object reports "ready": the extra's operation field settles it.
            tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", -1}}}});
        } else {
            tc.feed_status("ready", -1);
        }
        REQUIRE(tc.change_tool(2).success());
        REQUIRE_FALSE(tc.sent().empty());
        CHECK(tc.sent().back() == row.mount);

        if (row.unmount) {
            tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
            REQUIRE(tc.park_active_tool().success());
            // DROP_TOOL takes no tool argument: only one tool is ever on the head.
            CHECK(tc.sent().back() == row.unmount);
        }
    }
}

// Step model

TEST_CASE("A tool changer's step bar names the swap direction and projects its actions",
          "[ams][toolchanger][steps][coarse]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    tc.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", false}}}});

    const auto swap = tc.get_operation_step_model(StepOperationType::LOAD_SWAP);
    CHECK(step_labels(swap) == std::vector<std::string>{"Release filament", "Dock tool",
                                                        "Pick up tool", "Grip filament"});
    // Nothing to dock on a fresh mount, nothing to pick up on an unmount.
    CHECK(step_labels(tc.get_operation_step_model(StepOperationType::LOAD_FRESH)) ==
          std::vector<std::string>{"Release filament", "Pick up tool", "Grip filament"});
    CHECK(step_labels(tc.get_operation_step_model(StepOperationType::UNLOAD)) ==
          std::vector<std::string>{"Release filament", "Dock tool", "Grip filament"});
    REQUIRE(swap.steps.size() == 4);
    CHECK(swap.action_at(0) == AmsAction::SELECTING); // Release filament
    CHECK(swap.action_at(1) == AmsAction::UNLOADING); // Dock tool
    CHECK(swap.action_at(2) == AmsAction::SELECTING); // Pick up tool
    CHECK(swap.action_at(3) == AmsAction::SELECTING); // Grip filament

    // The sidebar stamps HEATING the instant a user starts an operation; if the
    // changer did not follow it, the bar would restart from step 0.
    CHECK(tc.action_tracks_step_operation(AmsAction::HEATING));
    CHECK(tc.action_tracks_step_operation(AmsAction::SELECTING));
    CHECK(tc.action_tracks_step_operation(AmsAction::UNLOADING));
    CHECK_FALSE(tc.action_tracks_step_operation(AmsAction::IDLE));
    CHECK_FALSE(tc.action_tracks_step_operation(AmsAction::LOADING));
    CHECK_FALSE(tc.action_tracks_step_operation(AmsAction::PURGING));
}

TEST_CASE("A swap and a park walk the step bar frame by frame", "[ams][toolchanger][steps]") {
    // The active operation is process-wide; later cases expect the default.
    struct RestoreStepOperation {
        ~RestoreStepOperation() {
            AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
        }
    } restore_step_operation;
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);

    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    const auto frame = [&tc](const char* op, int tool, bool open) {
        tc.feed(
            json{{"medusahc", {{"operation", op}, {"current_tool", tool}, {"feeder_open", open}}}});
        return tc.get_system_info();
    };
    // Resting is the same wire state as the closing grip: no step, and opening
    // the gripper by hand from the feeder panel is neither a step nor busy.
    CHECK(frame("idle", 0, false).operation_phase < 0);
    CHECK(tc.get_system_info().operation_detail.empty());
    CHECK(frame("idle", 0, true).operation_phase < 0);
    CHECK(tc.get_current_action() == AmsAction::IDLE);
    frame("idle", 0, false);

    REQUIRE(tc.change_tool(2).success());
    // Dispatched but not moving: not the closing grip.
    CHECK(frame("idle", 0, false).operation_phase < 0);
    // The release is idle with the gripper open, and does not end the swap.
    CHECK(frame("idle", 0, true).operation_phase == 0);
    tc.feed(json{{"medusahc", {{"operation", "changing"}, {"current_tool", 0}}}});
    CHECK(tc.get_system_info().operation_phase == 0);
    CHECK(tc.get_system_info().action == AmsAction::SELECTING);
    // The detail is a catalog key for the word, never the raw word.
    CHECK(tc.get_system_info().operation_detail == "Tool swap");
    CHECK(frame("dropping", 0, true).operation_phase == 1); // Dock tool
    CHECK(tc.get_system_info().operation_detail == "Docking tool");
    // A delta naming only the tool carries no phase word and leaves the step.
    tc.feed(json{{"medusahc", {{"current_tool", 0}}}});
    CHECK(tc.get_system_info().operation_phase == 1);
    CHECK(frame("picking", -1, true).operation_phase == 2); // Pick up tool
    CHECK(frame("idle", 2, false).operation_phase == 3);    // Grip filament

    // A park dispatches as UNLOADING but releases first, and the finished one
    // reads IDLE whatever step index it left behind.
    AmsState::instance().set_active_step_operation(StepOperationType::UNLOAD);
    REQUIRE(tc.park_active_tool().success());
    CHECK(frame("idle", 2, true).operation_phase == 0); // Release filament
    CHECK(tc.get_system_info().action == AmsAction::SELECTING);
    CHECK(tc.get_current_action() == AmsAction::SELECTING);
    CHECK(frame("dropping", 2, true).operation_phase == 1); // Dock tool
    CHECK(tc.get_system_info().action == AmsAction::UNLOADING);
    CHECK(frame("idle", -1, false).operation_phase == 2); // Grip filament
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.get_current_action() == AmsAction::IDLE);

    // A release that is the first frame after the dispatch does not end the swap.
    ToolChangerHelper releasing(4);
    releasing.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    releasing.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", false}}}});
    REQUIRE(releasing.change_tool(2).success());
    releasing.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", true}}}});
    CHECK(releasing.get_current_action() != AmsAction::IDLE);
}

TEST_CASE("MedusaHC words a controller failure once, in the dialog or a toast",
          "[ams][toolchanger][medusahc][last_error]") {
    const std::string failure = "MHC_SET: sensors did not confirm T1";
    const std::string drop = "MHC_DROP: sensors did not confirm the drop";
    const auto fault = [](int tool, const std::string& error, json extra = json::object()) {
        json f = {{"operation", "idle"},
                  {"current_tool", tool},
                  {"sensor_error", true},
                  {"last_error", error}};
        f.update(extra);
        return f;
    };
    struct Row {
        const char* name;
        std::vector<json> frames;
        std::string dialog; // empty: nothing on screen as a fault
        std::string toast;
        helix::NoticeSeverity severity;
    };
    const auto warn = helix::NoticeSeverity::WARNING;
    const json picking = {{"operation", "picking"}, {"current_tool", 0}};
    const Row rows[] = {
        {"a fault on screen",
         {picking, fault(-2, failure)},
         "Tool change failed: " + failure,
         "",
         warn},
        {"naming the target",
         {picking, fault(-2, failure, {{"target_tool", 1}})},
         "Tool change to Tool 2 (T1) failed: " + failure,
         "",
         warn},
        {"a failed park",
         {{{"operation", "idle"}, {"current_tool", 1}},
          {{"operation", "dropping"}, {"target_tool", 1}},
          fault(-2, drop)},
         "Parking Tool 2 (T1) failed: " + drop,
         "",
         warn},
        {"a swap failing while dropping the old tool",
         {{{"operation", "idle"}, {"current_tool", 0}},
          {{"operation", "changing"}, {"target_tool", 1}},
          {{"operation", "dropping"}},
          fault(-2, failure)},
         "Tool change to Tool 2 (T1) failed: " + failure,
         "",
         warn},
        {"left over from before this connection",
         {fault(0, failure, {{"target_tool", 3}})},
         "",
         "Tool change to Tool 4 (T3) failed: " + failure,
         warn},
        {"a target past the discovered tools",
         {fault(0, failure, {{"target_tool", 7}})},
         "",
         "Tool change failed: " + failure,
         warn},
        // A message with no failed operation behind it, such as a failed initialization.
        {"the controller's own error",
         {{{"operation", "idle"},
           {"current_tool", 1},
           {"target_tool", -1},
           {"sensor_error", false},
           {"last_error", "Initialization failed; see klippy.log"}}},
         "",
         "Tool changer error: Initialization failed; see klippy.log",
         helix::NoticeSeverity::ERROR},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ToolChangerHelper tc(4);
        tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
        for (const json& frame : row.frames) {
            tc.feed(json{{"medusahc", frame}});
        }
        const auto err = tc.current_error();
        CHECK(err.has_value() == !row.dialog.empty());
        if (err) {
            CHECK(err->detail == row.dialog);
        }
        CHECK(ToolChangerTestAccess::feed_last_toast(tc) == row.toast);
        if (!row.toast.empty()) {
            CHECK(ToolChangerTestAccess::feed_last_toast_severity(tc) == row.severity);
        }
        // Told once: further frames under the same latched failure say nothing.
        ToolChangerTestAccess::clear_feed_last_toast(tc);
        tc.feed(json{{"medusahc", {{"feeder_open", false}}}});
        CHECK(ToolChangerTestAccess::feed_last_toast(tc).empty());
    }

    // A fault that was on screen toasts once the docks agree again, and the next
    // operation clears it so a new failure toasts again.
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    tc.feed(json{{"medusahc", picking}});
    tc.feed(json{{"medusahc", fault(-2, failure)}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);
    tc.feed(json{{"medusahc", {{"current_tool", -1}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(ToolChangerTestAccess::feed_last_toast(tc).find(failure) != std::string::npos);
    CHECK(ToolChangerTestAccess::feed_last_toast_severity(tc) == warn);
    ToolChangerTestAccess::clear_feed_last_toast(tc);
    tc.feed(json{{"medusahc", {{"current_tool", 1}}}});
    CHECK(ToolChangerTestAccess::feed_last_toast(tc).empty());
    tc.feed(json{{"medusahc", {{"sensor_error", false}, {"last_error", ""}}}});
    tc.feed(json{{"medusahc", fault(1, failure)}});
    CHECK(ToolChangerTestAccess::feed_last_toast(tc).find(failure) != std::string::npos);

    // A -2 the controller did not report keeps the generic words, even with an
    // older failure's message still latched.
    ToolChangerHelper unreported(4);
    unreported.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    unreported.feed(json{{"medusahc", fault(1, failure)}});
    REQUIRE(unreported.get_system_info().action != AmsAction::ERROR);
    unreported.feed(json{{"medusahc", {{"current_tool", -2}}}});
    const auto generic = unreported.current_error();
    REQUIRE(generic.has_value());
    CHECK(generic->detail == unreported.unload_blocked_reason(1));
}

TEST_CASE("A changer with no phase source shows no bar at all", "[ams][toolchanger][steps]") {
    // Plain klipper-toolchanger: the only signal is
    // toolchanger.status == "changing", which is not a sequence. The
    // legacy Heat/Feed/Purge fallback describes a filament system, so it is
    // suppressed rather than shown.
    ToolChangerHelper tc(2);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(plain_toolchanger_discovery()));
    tc.feed_status("ready", 0);

    const auto model = tc.get_operation_step_model(StepOperationType::LOAD_SWAP);
    CHECK(model.steps.empty());
    CHECK(model.suppressed);
    CHECK(tc.get_operation_step_index_subject(StepOperationType::LOAD_SWAP) == nullptr);
}

TEST_CASE("The step index stays pinned to the model actually on screen",
          "[ams][toolchanger][steps]") {
    // get_operation_step_model() and resolve_step_locked() both derive
    // their sequence from tc_step_sequence(), but the model is captured once
    // (by the sidebar, at operation start) while the index is recomputed on
    // EVERY frame from whatever feeder_state_reported_/direction_reported_
    // read right then. A machine whose early frames carry `operation` without
    // `feeder_open` gets a 2-step model (Dock/Pick). When a later frame
    // reports feeder_open for the FIRST time, the index computation must not
    // silently start resolving against the 4-step
    // Release/Dock/Pick/Grip sequence instead - landing "dropping" on index 1
    // (Pick, on the model actually rendered) instead of 0 (Dock).
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);

    // No feeder_open field at all yet: feeder_state_reported_ stays false.
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}}}});
    REQUIRE(tc.change_tool(2).success());

    // The sidebar captures the model at operation start, before feeder_open
    // has ever been reported on this backend.
    const auto model = tc.get_operation_step_model(StepOperationType::LOAD_SWAP);
    REQUIRE(step_labels(model) == std::vector<std::string>{"Dock tool", "Pick up tool"});

    // The FIRST frame to ever report feeder_open arrives mid-operation.
    tc.feed(json{
        {"medusahc", {{"operation", "dropping"}, {"current_tool", 0}, {"feeder_open", true}}}});
    // Against the 2-step model actually on screen, "dropping" is step 0
    // (Dock) - not step 1, which is only where Dock sits in the 4-step
    // sequence this same frame would build if the model were asked for fresh.
    CHECK(tc.get_system_info().operation_phase == 0);
}

TEST_CASE("An aborted swap that ends with the head empty does not latch busy",
          "[ams][toolchanger][steps]") {
    // A real firmware unmount can end with the carriage empty and nothing to
    // re-grip, so the gripper stays open on the swap's LAST idle frame too -
    // the other helpers in this file always close it before ending, so this
    // drives the backend through a real dropping frame first. A hold in
    // apply_tool_sensor_locked() can re-arm itself forever:
    // was_mid_operation is partly derived from the action the hold itself
    // sets, so every later idle+open frame satisfied the same condition that
    // created it and the backend never reached IDLE again.
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));

    // Settle at idle with tool 0 mounted.
    tc.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", false}}}});
    REQUIRE(tc.get_current_action() == AmsAction::IDLE);

    // The unmount releases the filament and confirms it is actually running.
    tc.feed(json{
        {"medusahc", {{"operation", "dropping"}, {"current_tool", 0}, {"feeder_open", true}}}});
    REQUIRE(tc.get_current_action() != AmsAction::IDLE);

    // The head ends up empty, and the gripper never re-closes over nothing.
    tc.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", -1}, {"feeder_open", true}}}});
    CHECK(tc.get_current_action() == AmsAction::IDLE);
    CHECK_FALSE(tc.get_system_info().is_busy());

    // A later swap must still get the ordinary hold on ITS OWN opening frame -
    // the hold must not be removed outright, and the bound must have
    // reset rather than staying latched true from the aborted swap above.
    REQUIRE(tc.change_tool(1).success());
    tc.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", -1}, {"feeder_open", true}}}});
    CHECK(tc.get_current_action() != AmsAction::IDLE);
}

TEST_CASE("A swap settled by toolchanger.status alone leaves nothing latched",
          "[ams][toolchanger][steps]") {
    // A "ready" frame with no medusahc data settles the action without the
    // sensor branch that clears the per-operation latches.
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
    tc.feed(json{
        {"medusahc", {{"operation", "dropping"}, {"current_tool", 0}, {"feeder_open", true}}}});
    REQUIRE(tc.get_current_action() != AmsAction::IDLE);
    tc.feed_status("ready", 0);
    REQUIRE(tc.get_current_action() == AmsAction::IDLE);

    // The next dispatch holds busy through its own opening frame, and its closed
    // gripper before the machine moves is no step, least of all the last one.
    const bool gripper_open = GENERATE(false, true);
    CAPTURE(gripper_open);
    REQUIRE(tc.change_tool(1).success());
    tc.feed(json{
        {"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", gripper_open}}}});
    if (gripper_open) {
        CHECK(tc.get_current_action() != AmsAction::IDLE);
    } else {
        CHECK(tc.get_system_info().operation_phase == -1);
    }
}

// Wording and refusals

TEST_CASE("Discovery makes a MedusaHC changer load and unload through the carriage",
          "[ams][toolchanger][labels][mount_feed]") {
    // One extruder drive serves every tool, so a load mounts the tool first;
    // to the UI it is simply an automatic Load and Unload.
    ToolChangerHelper tc(2);
    tc.set_discovery(medusahc_discovery());
    const auto ops = tc.head_filament_ops(0);
    CHECK(ops.load == FilamentOpSupport::Automatic);
    CHECK(ops.unload == FilamentOpSupport::Automatic);
    CHECK(tc.carriage_can_be_empty());
    CHECK(tc.load_feeds_filament());

    // A plain klipper-toolchanger keeps filament by hand.
    ToolChangerHelper plain(2);
    CHECK(plain.head_filament_ops(0).load == FilamentOpSupport::Manual);
}

TEST_CASE("Sensors losing track of the carriage withdraws Unmount, with a reason",
          "[ams][toolchanger][labels]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));

    // Nothing mounted needs no explanation: there is visibly nothing to unmount.
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", -1}}}});
    CHECK(tc.unload_blocked_reason(0).empty());
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", -2}}}});
    CHECK_FALSE(tc.unload_blocked_reason(0).empty());

    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
    REQUIRE(tc.can_unload_from_toolhead(1));
    REQUIRE(tc.unload_blocked_reason(1).empty());
    REQUIRE(tc.slot_is_actively_loaded(1));

    // The sensor-error path holds the last known tool on purpose, so current_slot
    // and filament_loaded still name a plausible tool. Both halves of the loaded
    // signal the context menu ORs must withdraw it.
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", -2}}}});
    REQUIRE(tc.get_current_slot() == 1);
    REQUIRE(tc.is_filament_loaded());
    CHECK_FALSE(tc.unload_blocked_reason(1).empty());
    CHECK_FALSE(tc.can_unload_from_toolhead(1));
    CHECK_FALSE(tc.slot_is_actively_loaded(1));
    CHECK_FALSE(tc.slot_has_filament_at_toolhead(1));

    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
    CHECK(tc.unload_blocked_reason(1).empty());
    CHECK(tc.can_unload_from_toolhead(1));
    CHECK(tc.slot_is_actively_loaded(1));
}

// Partial status frames

TEST_CASE("A gripper-only frame leaves the mounted tool, its slot and an empty dock as they were",
          "[ams][toolchanger][medusahc][docks]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    // The mounted tool's own dock reads vacant: that is where the tool came from.
    tc.feed(json{{"medusahc",
                  {{"operation", "idle"},
                   {"current_tool", 1},
                   {"tool_count", 4},
                   {"sensors", {{"e", 1}, {"t0", 1}, {"t1", 0}, {"t2", 0}, {"t3", 1}}}}}});
    REQUIRE(tc.get_slot_info(1).status == SlotStatus::LOADED);
    REQUIRE(tc.get_slot_info(2).status == SlotStatus::EMPTY);

    // Moonraker republishes only the fields that changed.
    tc.feed(json{{"medusahc", {{"feeder_open", true}}}});

    CHECK(tc.get_current_slot() == 1);
    CHECK(tc.is_filament_loaded());
    CHECK(tc.slot_is_actively_loaded(1));
    CHECK(tc.can_unload_from_toolhead(1));
    CHECK(tc.get_slot_info(1).status == SlotStatus::LOADED);
    CHECK(tc.get_slot_info(2).status == SlotStatus::EMPTY);
}

// The overloaded -2

TEST_CASE("A -2 during a swap is transitional, not a sensor fault",
          "[ams][toolchanger][medusahc]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));

    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
    REQUIRE(tc.slot_is_actively_loaded(1));

    // The tool is now between its dock and the head, where no settled switch
    // pattern exists and the firmware answers -2 for want of anything better.
    tc.feed(json{{"medusahc", {{"operation", "changing"}, {"current_tool", 1}}}});
    REQUIRE(tc.get_system_info().is_busy());

    tc.feed(json{{"medusahc", {{"operation", "changing"}, {"current_tool", -2}}}});

    CHECK(tc.get_system_info().action != AmsAction::ERROR);
    CHECK(tc.get_current_slot() == 1);
    CHECK_FALSE(tc.current_error().has_value());
}

TEST_CASE("A published sensor_error is a fault mid-swap", "[ams][toolchanger][medusahc]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));

    tc.feed(json{{"medusahc", {{"operation", "picking"}, {"current_tool", 1}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::SELECTING);

    // Irbis3D publishes the flag itself; that is the firmware's own verdict and
    // outranks the phase.
    tc.feed(json{
        {"medusahc", {{"operation", "picking"}, {"current_tool", 1}, {"sensor_error", true}}}});

    CHECK(tc.get_system_info().action == AmsAction::ERROR);
    CHECK(tc.current_error().has_value());
}

TEST_CASE("A tool put back by hand clears the controller's latched sensor_error",
          "[ams][toolchanger][medusahc]") {
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));

    tc.feed(json{{"medusahc", {{"operation", "picking"}, {"current_tool", 1}}}});
    tc.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", -2}, {"sensor_error", true}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);
    REQUIRE_FALSE(tc.unload_blocked_reason(1).empty());

    // A delta carrying none of the carriage holds the fault.
    tc.feed(json{{"medusahc", {{"feeder_open", false}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);

    // The controller republishes current_tool as the docks change, never the
    // flag: it stays true until its next operation begins.
    tc.feed(json{{"medusahc", {{"current_tool", -1}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.get_current_slot() == -1);
    CHECK(tc.unload_blocked_reason(1).empty());
}

TEST_CASE("MedusaHC publishes the controller's own error as a notice",
          "[ams][toolchanger][medusahc][last_error]") {
    lv_init_safe();
    helix::test::ScopedNoticeCapture notices;
    ToolChangerHelper tc(4);
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(medusahc_discovery()));
    tc.feed(json{{"medusahc",
                  {{"operation", "idle"},
                   {"current_tool", 1},
                   {"target_tool", -1},
                   {"sensor_error", false},
                   {"last_error", "Initialization failed"}}}});
    CHECK(notices.count("Tool changer error: Initialization failed") == 1);
}
