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

TEST_CASE("tools: one entry per G-code tool, its 1-based slot or empty",
          "[print_start_params][2033]") {
    struct Row {
        std::map<int, int> mapped;
        const char* tools; ///< nullptr sends no parameter
    };
    const Row rows[] = {
        {{{0, 2}, {2, 1}}, "2,,1"},
        {{{0, 2}, {1, 1}}, "2,1"},
        {{{1, 3}}, ",3"},
        {{{0, 1}, {3, 4}}, "1,,,4"},
        {{{0, 0}, {1, 2}}, ",2"}, // a slot below 1 names no slot
        {{}, nullptr},
        {{{0, 0}, {-1, 2}}, nullptr},
    };
    for (const auto& row : rows) {
        CAPTURE(row.mapped);
        CHECK(tool_slot_params(row.mapped) ==
              (row.tools ? PrintStartParams{{"tools", row.tools}} : PrintStartParams{}));
    }
}

TEST_CASE("the tools map goes to Z-Mod's built-in AFC or a Moonraker that advertises it",
          "[print_start_params][2033]") {
    struct Row {
        std::vector<const char*> objects;
        bool advertised;
        bool takes;
    };
    const Row rows[] = {
        {{"AFC", "AFC_lane lane1", "zmod_color"}, false, true},
        // AFC=0, or a build older than the emulation, keeps its own prompt.
        {{"zmod_color", "zmod_ifs"}, false, false},
        {{"AFC", "AFC_lane E0", "zmod_afclite", "zmod_color"}, false, false},
        {{"AFC", "AFC_lane lane1", "AFC_BoxTurtle Turtle_1"}, false, false},
        {{"zmod_color", "zmod_ifs"}, true, true},
    };
    for (const auto& row : rows) {
        nlohmann::json objects = row.objects;
        CAPTURE(objects.dump(), row.advertised);
        helix::PrinterDiscovery hw;
        // Discovery reads server.info before the object list; parsing keeps the flag.
        hw.set_server_takes_print_start_tools(row.advertised);
        hw.parse_objects(objects);
        CHECK(hw.server_takes_print_start_tools() == row.advertised);
        CHECK(takes_tool_slots(hw) == row.takes);
    }
}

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

namespace {
helix::ToolMapping mapping(int tool, int slot, int backend = 0, bool is_auto = false) {
    helix::ToolMapping m;
    m.tool_index = tool;
    m.mapped_slot = slot;
    m.mapped_backend = backend;
    m.is_auto = is_auto;
    return m;
}
} // namespace

TEST_CASE("the full map carries every row and leaves Auto to the firmware",
          "[print_start_params][2033]") {
    // T0 picked onto slot 1, T1 a seed on slot 0, T2 Auto, T3 with no row.
    CHECK(full_tool_slots({mapping(0, 1), mapping(1, 0), mapping(2, -1, 0, true)}) ==
          std::map<int, int>{{0, 1}, {1, 0}});
    // An Auto row still naming a slot is Auto all the same.
    CHECK(full_tool_slots({mapping(0, 2, 0, true)}).empty());
    // A row naming no backend is the filament system's; one naming another
    // backend is not its slot.
    CHECK(full_tool_slots({mapping(0, 1, -1), mapping(1, 3, 1)}) == std::map<int, int>{{0, 1}});
}

TEST_CASE("the start request names a plate only for a printer-started .3mf plate",
          "[print_start_params][native_3mf]") {
    helix::print_3mf::Route route;
    route.kind = helix::print_3mf::RouteKind::NativePlate;
    route.plate = 5;
    CHECK(start_request_params(route, {}) == PrintStartParams{{"plateindex", "5"}});
    CHECK(start_request_params(route, {{"tools", "2,,1"}}) ==
          PrintStartParams{{"plateindex", "5"}, {"tools", "2,,1"}});
    // An extracted plate starts as G-code: the tool map alone.
    route.kind = helix::print_3mf::RouteKind::ExtractPlate;
    CHECK(start_request_params(route, {{"tools", "1"}}) == PrintStartParams{{"tools", "1"}});
    CHECK(start_request_params({}, {}).empty());
}

TEST_CASE("a .3mf's palette numbers its tools only when it came from the archive",
          "[print_start_params]") {
    CHECK(palette_numbers_tools("cube.gcode", false));
    CHECK_FALSE(palette_numbers_tools("sub/Card.gcode.3mf", false));
    CHECK(palette_numbers_tools("sub/Card.gcode.3mf", true));

    // A queued or reprinted start reads the printer's metadata palette.
    helix::FileStartFacts facts;
    facts.filename = "Card.gcode.3mf";
    helix::PrintStartContext ctx;
    helix::fill_file_context(ctx, facts);
    CHECK_FALSE(ctx.palette_numbers_tools);
    facts.filename = "cube.gcode";
    helix::PrintStartContext gcode_ctx;
    helix::fill_file_context(gcode_ctx, facts);
    CHECK(gcode_ctx.palette_numbers_tools);
}
