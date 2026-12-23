// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolchanger_vrtx.cpp
 * @brief VRTX (Slimohan/VRTX) owns the tool change: a mount goes through its T<n> macro.
 *
 * VRTX wraps klipper-toolchanger's SELECT_TOOL in `T<n>` macros that apply the tool's
 * offsets, standby temperatures and a failed-change guard. klipper-toolchanger still
 * runs underneath, so ASSIGN_TOOL, UNSELECT_TOOL and the tool listing stay as they are.
 */

#include "../fake_moonraker_client.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "tool_offset_calibration.h"
#include "toolchanger_addon.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;

namespace {

PrinterDiscovery vrtx_discovery(int tools, bool with_vrtx = true) {
    json objects = json::array({"toolchanger", "extruder", "heater_bed", "toolhead", "configfile"});
    for (int i = 0; i < tools; ++i) {
        objects.push_back("tool T" + std::to_string(i));
        if (i > 0) {
            objects.push_back("extruder" + std::to_string(i));
        }
        if (with_vrtx) {
            objects.push_back("gcode_macro T" + std::to_string(i));
        }
    }
    if (with_vrtx) {
        objects.push_back("gcode_macro _VRTX_T");
        objects.push_back("gcode_macro VRTX_CALIBRATE");
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

void wire(ToolChangerHelper& tc, const PrinterDiscovery& hw, int tools) {
    tc.set_swap_macro(toolchanger_addon::resolve_swap_macro(hw));
    json numbers = json::array();
    json names = json::array();
    for (int i = 0; i < tools; ++i) {
        numbers.push_back(i);
        names.push_back("tool T" + std::to_string(i));
    }
    tc.feed(json{{"toolchanger",
                  {{"status", "ready"},
                   {"tool_number", 0},
                   {"tool_numbers", numbers},
                   {"tool_names", names}}}});
}

} // namespace

TEST_CASE("VRTX is detected from its _VRTX_T macro and answers for the T<n> that exist",
          "[toolchanger][vrtx]") {
    const auto rule = toolchanger_addon::resolve_swap_macro(vrtx_discovery(8));
    CHECK(rule.present);
    CHECK(rule.provider_name == "VRTX");
    CHECK(rule.has_command(7));
    CHECK_FALSE(toolchanger_addon::resolve_swap_macro(vrtx_discovery(8, false)).present);

    PrinterDiscovery one_macro;
    one_macro.parse_objects(json::array(
        {"toolchanger", "tool T0", "tool T1", "gcode_macro _VRTX_T", "gcode_macro T0"}));
    const auto partial = toolchanger_addon::resolve_swap_macro(one_macro);
    CHECK(partial.has_command(0));
    CHECK_FALSE(partial.has_command(1));
}

TEST_CASE("a VRTX mount follows ASSIGN_TOOL: the tapped tool's own number", "[toolchanger][vrtx]") {
    ToolChangerHelper tc(4);
    wire(tc, vrtx_discovery(4), 4);
    // ASSIGN_TOOL TOOL="tool T2" N=0 and the reverse: tool T2 now answers to number 0.
    tc.feed(json{{"toolchanger",
                  {{"tool_numbers", {2, 1, 0, 3}},
                   {"tool_names", {"tool T0", "tool T1", "tool T2", "tool T3"}}}}});

    REQUIRE(tc.change_tool(2).success());
    CHECK(tc.sent().back() == "T0");
}

TEST_CASE("the offsets entry is VRTX_CALIBRATE unless klipper-toolchanger has its own",
          "[toolchanger][vrtx]") {
    namespace cal = helix::tool_offset_calibration;
    const auto procedure = cal::resolve_procedure(vrtx_discovery(8));
    CHECK(procedure.kind == cal::ProcedureKind::Panel);
    CHECK(procedure.gcode == "VRTX_CALIBRATE");
    CHECK(cal::supported(vrtx_discovery(8)));
    CHECK_FALSE(cal::supported(vrtx_discovery(8, false)));

    PrinterDiscovery both;
    both.parse_objects(
        json::array({"toolchanger", "tool T0", "tool T1", "gcode_macro VRTX_CALIBRATE",
                     "gcode_macro CALIBRATE_TOOL_OFFSETS"}));
    CHECK(cal::resolve_procedure(both).gcode == "CALIBRATE_TOOL_OFFSETS");
}

TEST_CASE("VRTX_CALIBRATE is refused before it can report a finished run", "[toolchanger][vrtx]") {
    namespace cal = helix::tool_offset_calibration;
    const auto vrtx = cal::resolve_procedure(vrtx_discovery(8));
    REQUIRE(vrtx.needs_homed_idle);

    CHECK(cal::start_refusal(vrtx, /*homed=*/true, /*job_holds_machine=*/false) == nullptr);
    CHECK(cal::start_refusal(vrtx, /*homed=*/false, /*job_holds_machine=*/false) != nullptr);
    CHECK(cal::start_refusal(vrtx, /*homed=*/true, /*job_holds_machine=*/true) != nullptr);

    // klipper-toolchanger's own macro is not gated here.
    json objects =
        json::array({"toolchanger", "tool T0", "tool T1", "gcode_macro CALIBRATE_TOOL_OFFSETS"});
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    const auto stock = cal::resolve_procedure(hw);
    CHECK(cal::start_refusal(stock, false, true) == nullptr);
}

TEST_CASE("a VRTX mount before the tool listing arrives is refused, never a raw SELECT_TOOL",
          "[toolchanger][vrtx]") {
    ToolChangerHelper tc(4);
    tc.set_swap_macro(toolchanger_addon::resolve_swap_macro(vrtx_discovery(4)));

    const auto result = tc.change_tool(2);
    CHECK_FALSE(result.success());
    CHECK_FALSE(result.user_msg.empty());
    CHECK(tc.sent().empty());
}

TEST_CASE("a VRTX tool numbered past its T commands is refused", "[toolchanger][vrtx]") {
    ToolChangerHelper tc(4);
    wire(tc, vrtx_discovery(4), 4);
    // ASSIGN_TOOL gave tool T3 the number 12; VRTX defines T0..T9 only (here T0..T3).
    tc.feed(json{{"toolchanger",
                  {{"tool_numbers", {0, 1, 2, 12}},
                   {"tool_names", {"tool T0", "tool T1", "tool T2", "tool T3"}}}}});

    const auto result = tc.change_tool(3);
    CHECK_FALSE(result.success());
    CHECK(tc.sent().empty());
    // The other tools still mount through their macros.
    REQUIRE(tc.change_tool(1).success());
    CHECK(tc.sent().back() == "T1");
}

TEST_CASE("VRTX's console refusal reaches the progress sink through the gcode-response listener",
          "[toolchanger][vrtx]") {
    namespace cal = helix::tool_offset_calibration;
    helix::test::FakeMoonrakerClient client;
    ToolChangerHelper tc(4);
    wire(tc, vrtx_discovery(4), 4);
    ToolChangerTestAccess::watch_console(tc, &client);

    std::vector<cal::ProgressEvent> heard;
    cal::set_progress_sink([&heard](const cal::ProgressEvent& e) { heard.push_back(e); });

    // A VRTX warning that is not a refusal of the run is not one, though it is progress.
    const std::string warning = "// VRTX WARNING: T2: the runs differ by more than 0.050 mm.";
    CHECK_FALSE(cal::parse_progress_line(warning).has_value());
    CHECK(cal::is_progress_line(warning));

    CHECK(client.fire_notification(
        "notify_gcode_response",
        json{
            {"params", json::array({"// VRTX WARNING: Home all axes first. Nothing was done."})}}));
    helix::ui::UpdateQueue::instance().drain();
    cal::set_progress_sink(nullptr);

    REQUIRE(heard.size() == 1);
    CHECK(heard[0].kind == cal::ProgressEvent::Kind::Refused);
    CHECK(heard[0].text == "Home all axes first. Nothing was done.");
}
