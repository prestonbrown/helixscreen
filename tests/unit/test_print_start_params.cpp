// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_print_start_params.cpp
 * @brief The per-print tool -> slot map a print start carries on Z-Mod
 *        (prestonbrown/helixscreen#2033).
 *
 * Run with: ./build/bin/helix-tests "[print_start_params]"
 */

#include "../fake_moonraker_client.h"
#include "filament_mapper.h"
#include "helix_plugin_features.h"
#include "moonraker_job_api.h"
#include "print_start_checks.h"
#include "print_start_inputs.h"
#include "print_start_params.h"
#include "printer_discovery.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using helix::PrintStartParams;
using namespace helix::print_start;

TEST_CASE("server.info's print_start_tools flag is read from zmod.features",
          "[print_start_params][2033]") {
    const std::pair<const char*, bool> replies[] = {
        {R"({"zmod":{"features":["print_start_tools"]}})", true},
        {R"({"zmod":{"features":["other","print_start_tools"]}})", true},
        {R"({})", false},
        {R"({"zmod":{}})", false},
        {R"({"zmod":{"features":[]}})", false},
        {R"({"zmod":{"features":"print_start_tools"}})", false},
        {R"({"zmod":{"features":[1,2]}})", false},
        {R"({"zmod":"print_start_tools"})", false},
        {R"([])", false},
        {R"({"features":["print_start_tools"]})", false}, // only Z-Mod's own member counts
    };
    for (const auto& [reply, takes] : replies) {
        CAPTURE(reply);
        CHECK(server_takes_tool_slots(nlohmann::json::parse(reply)) == takes);
    }
}

TEST_CASE("every print start route carries the extra parameters beside the filename",
          "[print_start_params][2033][2038]") {
    const std::string method =
        GENERATE(std::string("printer.print.start"), std::string("server.helix.print_modified"),
                 std::string("server.helix.print_edited"));
    const bool with_tools = GENERATE(true, false);
    CAPTURE(method, with_tools);
    const PrintStartParams extra =
        with_tools ? PrintStartParams{{"tools", "2,,1"}} : PrintStartParams{};
    helix::test::FakeMoonrakerClient client;
    MoonrakerJobAPI job(client);
    const auto ignore = [](const MoonrakerError&) {};

    if (method == "printer.print.start") {
        job.start_print("part.gcode", [] {}, ignore, extra);
    } else if (method == "server.helix.print_modified") {
        job.start_modified_print("part.gcode", ".helix_temp/part.gcode", {}, nullptr, ignore,
                                 extra);
    } else {
        job.start_edited_print("part.gcode", ".helix_temp/part.gcode", nlohmann::json::array(), {},
                               0, nullptr, ignore, extra);
    }
    const auto it = std::find_if(client.rpc_calls.begin(), client.rpc_calls.end(),
                                 [&](const auto& c) { return c.method == method; });
    REQUIRE(it != client.rpc_calls.end());
    CHECK(it->params[method == "printer.print.start" ? "filename" : "original_filename"] ==
          "part.gcode");
    CHECK(it->params.contains("tools") == with_tools);
    if (with_tools) {
        CHECK(it->params["tools"] == "2,,1");
    }
}

TEST_CASE("a plugin start loses the tool map unless the plugin passes it on",
          "[print_start_params][2038]") {
    using helix::PluginFeatureState;
    const PrintStartParams tools{{"tools", "2,,1"}};
    CHECK_FALSE(plugin_drops_tool_map(tools, PluginFeatureState::Ready));
    CHECK(plugin_drops_tool_map(tools, PluginFeatureState::Absent));
    CHECK(plugin_drops_tool_map(tools, PluginFeatureState::Disabled));
    // Nothing to lose: no map, or only a plate.
    CHECK_FALSE(plugin_drops_tool_map({}, PluginFeatureState::Absent));
    CHECK_FALSE(plugin_drops_tool_map({{"plateindex", "2"}}, PluginFeatureState::Absent));
}
