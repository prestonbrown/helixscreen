// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_env.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "test_helpers/mock_client_subclass.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::toolchanger_addon::read_tool;
using json = nlohmann::json;
using helix::PrinterDiscovery;
using namespace helix;

namespace {

PrinterDiscovery changer_with(const std::vector<std::string>& tools) {
    json objects = json::array({"toolchanger", "extruder", "heater_bed", "toolhead"});
    for (const auto& t : tools) {
        objects.push_back("tool " + t);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

std::vector<std::string> names(const PrinterDiscovery& hw) {
    return hw.tool_names();
}

/// A configfile.settings object giving each `[tool <name>]` its own tool_number.
json configured(const std::vector<std::pair<std::string, int>>& own) {
    json settings = json::object();
    for (const auto& [name, number] : own) {
        settings["tool " + name] = {{"tool_number", number}};
    }
    return settings;
}

/// Runs the real discovery sequence over the mock transport, with the
/// subscription's initial toolchanger status replaced by @p tool_names.
class ReorderingClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;

    helix::RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms,
                 bool silent,
                 std::optional<helix::rpc_error_policy::CallerIntent> intent) override {
        if (method == "printer.objects.subscribe") {
            subscribed = params.value("objects", json::object());
            if (tool_names) {
                auto names = *tool_names;
                success_cb = [names, inner = std::move(success_cb)](const json& response) {
                    json patched = response;
                    seen_toolchanger = patched["result"]["status"].contains("toolchanger");
                    patched["result"]["status"]["toolchanger"]["tool_names"] = names;
                    inner(patched);
                };
            } else {
                success_cb = [inner = std::move(success_cb)](const json& response) {
                    if (response.contains("result") && response["result"].contains("status")) {
                        reported_status = response["result"]["status"];
                    }
                    inner(response);
                };
            }
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, success_cb, error_cb, timeout_ms,
                                                 silent, intent);
    }

    bool discover_real() {
        bool done = false;
        MoonrakerClient::discover_printer([&done]() { done = true; }, [](const std::string&) {});
        helix::ui::UpdateQueue::instance().drain();
        return done;
    }

    std::optional<json> tool_names;
    json subscribed;
    static inline bool seen_toolchanger = false;
    static inline json reported_status;
};

PrinterDiscovery medusahc_hw(bool official_macros = false) {
    PrinterDiscovery hw;
    auto objects = json::array(
        {"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3", "pin_watch io", "extruder"});
    if (official_macros) {
        objects.push_back("gcode_macro MHC_OPEN");
        objects.push_back("gcode_macro MHC_CLOSE");
    }
    hw.parse_objects(objects);
    return hw;
}

} // namespace

// A tool's slot is its Klipper tool number, so the tool list follows the numbers.
//
// Everything downstream of discovery takes a tool's slot from its position in
// tool_names(): the backend selects slot i by naming tool_names()[i], the switcher
// labels it "T<i>", and ToolState pairs it with the i-th extruder. Ordered by
// name, `[tool Left]` numbered 1 lands in slot 0, so tapping it mounts the tool
// Klipper numbers 0.

TEST_CASE("a remapped listing keeps each tool in the slot of its own number (#2297)",
          "[toolchanger][tool_order][2297]") {
    auto hw = changer_with({"T0", "T1"});
    hw.parse_configured_tool_numbers(configured({{"T0", 0}, {"T1", 1}}));

    // ASSIGN_TOOL moved the numbers: T1 answers to 0, T0 to 1, so Klipper lists T1 first.
    hw.order_tools_by_number({{"tool_numbers", {0, 1}}, {"tool_names", {"tool T1", "tool T0"}}});

    CHECK(names(hw) == std::vector<std::string>{"T0", "T1"});
    // The assigned numbers stay paired with their tool, for matching a mounted number.
    CHECK(hw.tool_numbers() == std::vector<int>{1, 0});
}

TEST_CASE("a tool parked on a spare number keeps its own slot (#2297)",
          "[toolchanger][tool_order][2297]") {
    auto hw = changer_with({"T0", "T1", "T2"});
    hw.parse_configured_tool_numbers(configured({{"T0", 0}, {"T1", 1}, {"T2", 2}}));

    hw.order_tools_by_number(
        {{"tool_numbers", {1, 2, 1000}}, {"tool_names", {"tool T1", "tool T2", "tool T0"}}});

    CHECK(names(hw) == std::vector<std::string>{"T0", "T1", "T2"});
}

TEST_CASE("a listing orders the tools it numbers, and the rest follow",
          "[toolchanger][tool_order]") {
    struct Row {
        const char* name;
        json status;
        std::vector<std::string> discovered, ordered;
    };
    const Row rows[] = {
        {"a spare number is no slot",
         {{"tool_numbers", {1000, 0}}, {"tool_names", {"tool A", "tool B"}}},
         {"A", "B"},
         {"B", "A"}},
        {"unnumbered tools go last",
         {{"tool_numbers", {0, 1}}, {"tool_names", {"tool C", "tool A"}}},
         {"A", "B", "C"},
         {"C", "A", "B"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto hw = changer_with(row.discovered);
        hw.order_tools_by_number(row.status);
        CHECK(names(hw) == row.ordered);
    }
}

TEST_CASE("discovery orders the tools by the numbers in Klipper's first status",
          "[toolchanger][tool_order]") {
    LVGLTestFixture fixture;
    helix::ScopedEnv ams("HELIX_MOCK_AMS", "toolchanger");

    helix::testing::ShutdownFirst<ReorderingClient> client(
        MoonrakerClientMock::PrinterType::VORON_24);
    client.set_klippy_state(MoonrakerClientMock::KlippyState::READY);
    client.tool_names = json::array({"tool T3", "tool T2", "tool T1", "tool T0"});
    ReorderingClient::seen_toolchanger = false;
    REQUIRE(client.discover_real());

    REQUIRE(client.subscribed.contains("toolchanger"));
    CHECK(client.subscribed["toolchanger"] ==
          json::array({"status", "tool_number", "tool_numbers", "tool_names"}));
    REQUIRE(ReorderingClient::seen_toolchanger);
    CHECK(client.hardware().tool_names() == std::vector<std::string>{"T3", "T2", "T1", "T0"});
}

// Dock sensors, not toolchanger.tool_number, say what is on the head.
//
// Irbis3D/MedusaHC ships Macros/toolchanger.cfg with `verify_tool_pickup: False`
// and `require_tool_present: False`, so klipper-toolchanger never checks what it
// picked up: `toolchanger.tool_number` is only ever "what SELECT_TOOL last set".
// The physical answer comes off dock sensors, via pin_watch.py, and the official
// controller treats it as authoritative (`_current_tool()` returns
// `pin_watch.current_tool`, and `sensor_error` is `current_tool == -2`).
//
// The controller's [medusahc] status carries operation / last_error /
// sensor_error / sensors.

// Which objects get subscribed

TEST_CASE("A MedusaHC subscribes both its sensor objects", "[toolchanger][toolsource]") {
    auto objects = toolchanger_addon::required_status_objects(medusahc_hw());
    REQUIRE(objects.size() == 2);
    CHECK(objects[0] == "medusahc");
    // The real section name, not a guess: [pin_watch io] is what upstream ships,
    // but the name is configurable, so it has to come from discovery.
    CHECK(objects[1] == "pin_watch io");
}

// Feeder macros

TEST_CASE("The feeder's OPEN and CLOSE commands follow the macro settings",
          "[toolchanger][toolsource][feeder][macro]") {
    struct Row {
        const char* name;
        bool official_macros;
        const char* open_setting;
        const char* close_setting;
        const char* open_gcode;
        const char* close_gcode;
        const char* open_choice;
    };
    // The controller's OPEN/CLOSE forward to its MHC_* commands and work on a
    // parked tool, and the stock config has only the plain names. A never-set
    // setting can read back empty.
    const Row rows[] = {
        {"stock build", false, "auto", "auto", "OPEN", "CLOSE", "auto"},
        {"official macros", true, "auto", "auto", "OPEN", "CLOSE", "auto"},
        {"never set", true, "", "", "OPEN", "CLOSE", "auto"},
        {"override", true, "CUSTOM_RELEASE", "CUSTOM_GRIP", "CUSTOM_RELEASE", "CUSTOM_GRIP",
         "CUSTOM_RELEASE"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto f = toolchanger_addon::resolve_feeder(medusahc_hw(row.official_macros),
                                                   row.open_setting, row.close_setting);
        REQUIRE(f.present);
        CHECK(f.open_gcode == row.open_gcode);
        CHECK(f.close_gcode == row.close_gcode);
        CHECK(f.open_choice == row.open_choice);
        // The detected default is kept so picking "auto" again restores it.
        CHECK(f.detected_open == "OPEN");
        CHECK(f.detected_close == "CLOSE");
        // The stock build has no macro worth offering, so it has no picker.
        if (row.official_macros) {
            REQUIRE_FALSE(f.macro_options.empty());
            CHECK(f.macro_options[0] == std::string(toolchanger_addon::kAutoMacro));
        }
    }
}

TEST_CASE("The macro picker offers only plausible macros", "[toolchanger][feeder][macro]") {
    PrinterDiscovery hw;
    hw.parse_objects(
        json::array({"toolchanger", "tool T0", "pin_watch io", "extruder", "gcode_macro MHC_OPEN",
                     "gcode_macro MHC_CLOSE", "gcode_macro OPEN", "gcode_macro CLOSE",
                     // Noise: a printer has hundreds of these.
                     "gcode_macro PRINT_START", "gcode_macro BED_MESH_CALIBRATE", "gcode_macro G32",
                     "gcode_macro LOAD_FILAMENT"}));

    auto candidates = toolchanger_addon::feeder_macro_candidates(hw);
    CHECK(std::find(candidates.begin(), candidates.end(), "MHC_OPEN") != candidates.end());
    CHECK(std::find(candidates.begin(), candidates.end(), "CLOSE") != candidates.end());
    CHECK(std::find(candidates.begin(), candidates.end(), "PRINT_START") == candidates.end());
    CHECK(std::find(candidates.begin(), candidates.end(), "G32") == candidates.end());

    // A changer with no feeder add-on offers no picker at all.
    PrinterDiscovery plain;
    plain.parse_objects(json::array({"toolchanger", "tool T0", "gcode_macro OPEN"}));
    CHECK(toolchanger_addon::feeder_macro_candidates(plain).empty());
    CHECK(toolchanger_addon::resolve_feeder(plain).macro_options.empty());
}

TEST_CASE("Each changer's swap commands come from the objects it publishes",
          "[toolchanger][toolsource][commands]") {
    struct Row {
        const char* name;
        json objects;
        const char* select_prefix; // empty: the backend keeps SELECT_TOOL/UNSELECT_TOOL
        const char* unselect;
        bool initialize;
    };
    const Row rows[] = {
        // klipper-toolchanger only mirrors the detected tool: the machine keeps its own T<n>
        // macros, and UNSELECT_TOOL there runs an empty dropoff_gcode.
        {"MedusaHC beside klipper-toolchanger",
         {"toolchanger", "tool T0", "tool T1", "pin_watch io", "extruder"},
         "T",
         "DROP_TOOL",
         true},
        {"plain klipper-toolchanger",
         {"toolchanger", "tool T0", "tool T1", "extruder"},
         "",
         "",
         false},
        // [ff_toolchange] publishes read-only toolchanger views; its SELECT_TOOL parses a tool
        // number and it has no INITIALIZE_TOOLCHANGER.
        {"SELECT_TOOL by tool number",
         {"toolchanger", "tool T0", "tool T1", "ff_tool 0", "ff_tool 1", "ff_toolchange",
          "ff_tool_offset", "extruder", "extruder1"},
         "SELECT_TOOL T=",
         "UNSELECT_TOOL",
         false},
        {"no klipper-toolchanger",
         {"pin_watch io", "medusahc", "gcode_macro T0", "gcode_macro T1", "gcode_macro DROP_TOOL",
          "extruder", "extruder1", "toolhead"},
         "T",
         "DROP_TOOL",
         false},
        {"MedusaHC with no DROP_TOOL macro",
         {"pin_watch io", "medusahc", "gcode_macro T0", "gcode_macro T1", "extruder", "extruder1",
          "toolhead"},
         "T",
         "MHC_DROP\nMHC_CLOSE",
         false},
        // Two hot ends and no changer module: only T<n> exists, and nothing names an unmount.
        {"no changer module", {"extruder", "extruder1", "toolhead"}, "T", "", false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrinterDiscovery hw;
        hw.parse_objects(row.objects);
        auto cmds = toolchanger_addon::resolve_tool_commands(hw);
        CHECK(cmds.present == (*row.select_prefix != '\0'));
        CHECK(cmds.select_prefix == row.select_prefix);
        CHECK(cmds.unselect == row.unselect);
        CHECK(cmds.initialize_available == row.initialize);
        // Every row but the last has a changer, whose own report names the tool.
        CHECK(toolchanger_addon::fixed_head_extruders(hw).empty() == (&row != std::end(rows) - 1));
    }

    // The read-only views already read toolchanger.tool_number off the dock
    // sensors, so there is no add-on sensor object to subscribe.
    PrinterDiscovery views;
    views.parse_objects(rows[2].objects);
    CHECK_FALSE(toolchanger_addon::resolve_tool_sensor(views).present);
    CHECK(toolchanger_addon::required_status_objects(views).empty());
}
