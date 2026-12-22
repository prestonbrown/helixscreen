// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_offsets.cpp
 * @brief Tests for the per-tool offset abstraction.
 *
 * A tool changer carries X, Y and Z offsets per toolhead, independent of the
 * live gcode_move offset the rest of the UI tunes, and the firmwares disagree
 * on where they live, what writes them, which axes are editable at all, and
 * whether persisting restarts Klipper. helix::tool_offsets owns all of that. Generic code asks
 * these questions and never names a firmware, so these tests are also the guard on that boundary:
 * they exercise the capability API and reach a vendor only through a printer's
 * object list.
 */

#include "printer_discovery.h"
#include "tool_offsets.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Axis;
using helix::PrinterDiscovery;
using nlohmann::json;
namespace to_ = helix::tool_offsets;

namespace {

/// A plain single-toolhead printer.
PrinterDiscovery plain_printer() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"gcode_move", "toolhead", "extruder"}));
    return hw;
}

/// Objects for a klipper-toolchanger machine with @p tool_count toolheads.
json toolchanger_objects(int tool_count) {
    json objects = json::array({"gcode_move", "toolhead", "extruder", "toolchanger"});
    for (int i = 0; i < tool_count; ++i) {
        objects.push_back("tool T" + std::to_string(i));
    }
    return objects;
}

/// A stock klipper-toolchanger printer.
PrinterDiscovery toolchanger_printer(int tool_count = 4) {
    PrinterDiscovery hw;
    hw.parse_objects(toolchanger_objects(tool_count));
    return hw;
}

/// A single-toolhead printer that happens to define a TOOL_OFFSET macro.
PrinterDiscovery macro_but_one_tool() {
    json objects = json::array({"gcode_move", "toolhead", "extruder"});
    objects.push_back("gcode_macro TOOL_OFFSET");
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A MedusaHC-style machine running klipper-toolchanger beside its controller,
/// with the unprefixed TOOL_OFFSET macro an older config spells.
PrinterDiscovery tool_offset_macro_printer(int tool_count = 4) {
    json objects = toolchanger_objects(tool_count);
    objects.push_back("gcode_macro TOOL_OFFSET");
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// The same machine, but printer.cfg spells the section `[gcode_macro
/// Tool_Offset]`. Klipper accepts any casing and uppercases only the COMMAND
/// alias, so this is a legal config that behaves identically on the printer.
PrinterDiscovery mixed_case_macro_printer(int tool_count = 4) {
    json objects = toolchanger_objects(tool_count);
    objects.push_back("gcode_macro Tool_Offset");
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A stock MedusaHC: the controller and its dock sensors, `_TOOL_OFFSET`, one
/// extruder per hot end, and no klipper-toolchanger at all.
PrinterDiscovery stock_medusahc_printer(bool with_plain_macro_too = false) {
    json objects =
        json::array({"gcode_move", "toolhead", "extruder", "extruder1", "extruder2", "extruder3",
                     "pin_watch io", "medusahc", "save_variables", "gcode_macro _TOOL_OFFSET"});
    if (with_plain_macro_too) {
        objects.push_back("gcode_macro TOOL_OFFSET");
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A stock INDX printer: the host module plus its macro contract.
PrinterDiscovery indx_printer() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"indx", "save_variables", "extruder", "toolhead", "gcode_move",
                                  "gcode_macro TOOL_POSITIONS", "gcode_macro _TOOLCHANGE_VARS",
                                  "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL",
                                  "gcode_macro T0", "gcode_macro T1", "gcode_macro T2"}));
    return hw;
}

} // namespace

TEST_CASE("tool offsets: the printer's objects pick the provider",
          "[tool_offsets][medusahc][reforge]") {
    // A MedusaHC also carries [toolchanger], so it matches two providers; the macro it prints
    // with has to win. Klipper publishes and addresses a macro as printer.cfg spells it.
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        const char* provider;
        bool supports;
        const char* subscribed; ///< "" for no extra status object
        const char* macro;      ///< macro a write names, "" for none
    };
    PrinterDiscovery bare_ff;
    bare_ff.parse_objects(json::array({"gcode_move", "toolhead", "extruder", "ff_toolchange"}));
    const Row rows[] = {
        {"one toolhead", plain_printer(), "", false, "", ""},
        {"tool changer", toolchanger_printer(), "klipper-toolchanger", true, "", ""},
        {"INDX", indx_printer(), "INDX save_variables", false, "", ""},
        {"macro beside a tool changer", tool_offset_macro_printer(), "TOOL_OFFSET macro", true,
         "gcode_macro TOOL_OFFSET", "MACRO=TOOL_OFFSET "},
        {"mixed-case macro", mixed_case_macro_printer(), "TOOL_OFFSET macro", true,
         "gcode_macro Tool_Offset", "MACRO=Tool_Offset "},
        {"macro on one tool", macro_but_one_tool(), "", false, "", ""},
        {"stock MedusaHC", stock_medusahc_printer(), "TOOL_OFFSET macro", true,
         "gcode_macro _TOOL_OFFSET", "MACRO=_TOOL_OFFSET "},
        {"MedusaHC with both macros", stock_medusahc_printer(true), "TOOL_OFFSET macro", true,
         "gcode_macro _TOOL_OFFSET", "MACRO=_TOOL_OFFSET "},
        {"ff_toolchange without a tool changer", bare_ff, "", false, "", ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(to_::provider_name(row.hw) == row.provider);
        CHECK(to_::supports_per_tool_offsets(row.hw) == row.supports);
        const std::string subscribed = row.subscribed;
        CHECK(to_::required_status_objects(row.hw) == (subscribed.empty()
                                                           ? std::vector<std::string>{}
                                                           : std::vector<std::string>{subscribed}));
        CHECK(to_::resolve_reader(row.hw).store_object == subscribed);
        if (*row.macro) {
            CHECK(to_::set_tool_offset_gcode(row.hw, Axis::Z, 1, -50).find(row.macro) !=
                  std::string::npos);
            CHECK(to_::save_tool_offset_gcode(row.hw, Axis::Z, 1, -50).find(row.macro) !=
                  std::string::npos);
        }
    }
    CHECK_FALSE(to_::firmware_stages_axis(bare_ff, Axis::Z));
}

TEST_CASE("tool offsets: a status frame reads from the provider's own store", "[tool_offsets]") {
    // Moonraker republishes only what changed, per field: a missing value is no news, never zero.
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        const char* frame;
        Axis axis;
        int tool;
        const char* tool_name;
        std::optional<int> microns;
    };
    const auto changer = toolchanger_printer();
    const auto macro = tool_offset_macro_printer();
    const auto mixed = mixed_case_macro_printer();
    const char* t2 =
        R"({"tool T2":{"gcode_x_offset":0.125,"gcode_y_offset":-0.05,"gcode_z_offset":-0.15}})";
    const char* x_only = R"({"tool T0":{"gcode_x_offset":0.125}})";
    const char* t_macro =
        R"({"gcode_macro TOOL_OFFSET":{"t0_off_z":0.1,"t1_off_x":0.12,"t1_off_y":-0.045,
            "t1_off_z":-0.2,"t2_off_z":0.0}})";
    const char* both = R"({"gcode_macro TOOL_OFFSET":{"t1_off_z":-0.2},
        "tool T1":{"gcode_x_offset":0.12,"gcode_z_offset":-0.05},
        "tool T0":{"gcode_x_offset":0.125,"gcode_z_offset":-0.05}})";
    const Row rows[] = {
        {"changer X", changer, t2, Axis::X, 2, "T2", 125},
        {"changer Y", changer, t2, Axis::Y, 2, "T2", -50},
        {"changer Z", changer, t2, Axis::Z, 2, "T2", -150},
        {"float just short rounds", changer, R"({"tool T0":{"gcode_z_offset":-0.1499999}})",
         Axis::Z, 0, "T0", -150},
        {"zero is a value", changer, R"({"tool T0":{"gcode_z_offset":0.0}})", Axis::Z, 0, "T0", 0},
        {"delta carries X", changer, x_only, Axis::X, 0, "T0", 125},
        {"delta says nothing about Y", changer, x_only, Axis::Y, 0, "T0", std::nullopt},
        {"delta says nothing about Z", changer, x_only, Axis::Z, 0, "T0", std::nullopt},
        {"other tool state only", changer, R"({"tool T0":{"mounted":true}})", Axis::Z, 0, "T0",
         std::nullopt},
        {"string Z", changer, R"({"tool T0":{"gcode_z_offset":"oops"}})", Axis::Z, 0, "T0",
         std::nullopt},
        {"string X", changer, R"({"tool T0":{"gcode_x_offset":"oops"}})", Axis::X, 0, "T0",
         std::nullopt},
        {"null X", changer, R"({"tool T0":{"gcode_x_offset":null}})", Axis::X, 0, "T0",
         std::nullopt},
        {"empty object", changer, "{}", Axis::Z, 0, "T0", std::nullopt},
        {"array", changer, "[]", Axis::Z, 0, "T0", std::nullopt},
        {"null", changer, "null", Axis::Z, 0, "T0", std::nullopt},
        {"no tool name", changer, R"({"tool T0":{"gcode_z_offset":-0.1}})", Axis::Z, 0, "",
         std::nullopt},
        {"macro tool 0", macro, t_macro, Axis::Z, 0, "T0", 100},
        {"macro X", macro, t_macro, Axis::X, 1, "T1", 120},
        {"macro Y", macro, t_macro, Axis::Y, 1, "T1", -45},
        {"macro Z", macro, t_macro, Axis::Z, 1, "T1", -200},
        {"macro zero", macro, t_macro, Axis::Z, 2, "T2", 0},
        {"macro lacks the tool", macro, t_macro, Axis::Z, 3, "T3", std::nullopt},
        {"macro outranks the tool object", macro, both, Axis::Z, 1, "T1", -200},
        {"macro lacks X, tool object has it", macro, both, Axis::X, 1, "T1", std::nullopt},
        {"macro lacks tool 0, tool object has it", macro, both, Axis::Z, 0, "T0", std::nullopt},
        {"delta of the tool object only", macro, R"({"tool T0":{"gcode_z_offset":-0.05}})", Axis::Z,
         0, "T0", std::nullopt},
        {"same delta on a stock changer", changer, R"({"tool T0":{"gcode_z_offset":-0.05}})",
         Axis::Z, 0, "T0", -50},
        {"mixed-case macro", mixed, R"({"gcode_macro Tool_Offset":{"t2_off_z":-0.15}})", Axis::Z, 2,
         "T2", -150},
        {"mixed-case macro owns the frame", mixed,
         R"({"gcode_macro Tool_Offset":{"t1_off_z":-0.2},"tool T0":{"gcode_z_offset":-0.05}})",
         Axis::Z, 0, "T0", std::nullopt},
        {"stock MedusaHC", stock_medusahc_printer(),
         R"({"gcode_macro _TOOL_OFFSET":{"t2_off_y":0.2}})", Axis::Y, 2, "T2", 200},
        {"no per-tool offsets", plain_printer(), R"({"tool T0":{"gcode_z_offset":-0.05}})", Axis::Z,
         0, "T0", std::nullopt},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const json frame = json::parse(row.frame, nullptr, false);
        REQUIRE_FALSE(frame.is_discarded());
        CHECK(to_::read_tool_offset_microns(to_::resolve_reader(row.hw), frame, row.axis, row.tool,
                                            row.tool_name) == row.microns);
    }
    CHECK_FALSE(to_::read_tool_offset_microns(to_::OffsetReader{}, json::parse(t2, nullptr, false),
                                              Axis::Z, 2, "T2")
                    .has_value());
}

TEST_CASE("tool offsets: the set and save commands per provider and axis", "[tool_offsets]") {
    // klipper-toolchanger evaluates VALUE= as a Python literal, and its save stores whatever the
    // tool holds, so the set leads. A macro save writes the durable variable and the live one.
    // Tool -1 is "no active tool".
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        Axis axis;
        int tool;
        int microns;
        const char* set;
        const char* save;
    };
    const auto changer = toolchanger_printer();
    const auto macro = tool_offset_macro_printer();
    const Row rows[] = {
        {"changer Z down", changer, Axis::Z, 1, -50,
         "SET_TOOL_PARAMETER T=1 PARAMETER=gcode_z_offset VALUE=-0.050",
         "SET_TOOL_PARAMETER T=1 PARAMETER=gcode_z_offset VALUE=-0.050\n"
         "SAVE_TOOL_PARAMETER T=1 PARAMETER=gcode_z_offset"},
        {"changer Z up", changer, Axis::Z, 0, 125,
         "SET_TOOL_PARAMETER T=0 PARAMETER=gcode_z_offset VALUE=0.125",
         "SET_TOOL_PARAMETER T=0 PARAMETER=gcode_z_offset VALUE=0.125\n"
         "SAVE_TOOL_PARAMETER T=0 PARAMETER=gcode_z_offset"},
        {"changer X", changer, Axis::X, 1, 125,
         "SET_TOOL_PARAMETER T=1 PARAMETER=gcode_x_offset VALUE=0.125",
         "SET_TOOL_PARAMETER T=1 PARAMETER=gcode_x_offset VALUE=0.125\n"
         "SAVE_TOOL_PARAMETER T=1 PARAMETER=gcode_x_offset"},
        {"changer Y zero", changer, Axis::Y, 3, 0,
         "SET_TOOL_PARAMETER T=3 PARAMETER=gcode_y_offset VALUE=0.000",
         "SET_TOOL_PARAMETER T=3 PARAMETER=gcode_y_offset VALUE=0.000\n"
         "SAVE_TOOL_PARAMETER T=3 PARAMETER=gcode_y_offset"},
        {"macro Z", macro, Axis::Z, 2, -75,
         "SET_GCODE_VARIABLE MACRO=TOOL_OFFSET VARIABLE=t2_off_z VALUE=-0.075",
         "SAVE_VARIABLE VARIABLE=t2_gcode_z_offset VALUE=-0.075\n"
         "SET_GCODE_VARIABLE MACRO=TOOL_OFFSET VARIABLE=t2_off_z VALUE=-0.075"},
        {"macro X", macro, Axis::X, 1, -50,
         "SET_GCODE_VARIABLE MACRO=TOOL_OFFSET VARIABLE=t1_off_x VALUE=-0.050",
         "SAVE_VARIABLE VARIABLE=t1_gcode_x_offset VALUE=-0.050\n"
         "SET_GCODE_VARIABLE MACRO=TOOL_OFFSET VARIABLE=t1_off_x VALUE=-0.050"},
        {"macro Y", macro, Axis::Y, 3, 10,
         "SET_GCODE_VARIABLE MACRO=TOOL_OFFSET VARIABLE=t3_off_y VALUE=0.010",
         "SAVE_VARIABLE VARIABLE=t3_gcode_y_offset VALUE=0.010\n"
         "SET_GCODE_VARIABLE MACRO=TOOL_OFFSET VARIABLE=t3_off_y VALUE=0.010"},
        {"no per-tool offsets", plain_printer(), Axis::Z, 0, -50, "", ""},
        {"changer no tool X", changer, Axis::X, -1, 50, "", ""},
        {"changer no tool Y", changer, Axis::Y, -1, 50, "", ""},
        {"changer no tool Z", changer, Axis::Z, -1, -50, "", ""},
        {"macro no tool", macro, Axis::Z, -1, -50, "", ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(to_::set_tool_offset_gcode(row.hw, row.axis, row.tool, row.microns) == row.set);
        CHECK(to_::save_tool_offset_gcode(row.hw, row.axis, row.tool, row.microns) == row.save);
    }
}

TEST_CASE("tool offsets: only klipper-toolchanger's save restarts Klipper", "[tool_offsets]") {
    // SAVE_TOOL_PARAMETER stages a config change that SAVE_CONFIG commits, and
    // that restarts Klipper. SAVE_VARIABLE lands immediately. A UI that gets
    // this backwards either leaves the value uncommitted or sits waiting out a
    // restart that never comes.
    CHECK(to_::persist_requires_save_config(toolchanger_printer()));
    CHECK_FALSE(to_::persist_requires_save_config(tool_offset_macro_printer()));
    CHECK_FALSE(to_::persist_requires_save_config(plain_printer()));
}

TEST_CASE("tool offsets: the mounted tool's write is applied with MHC_TOOL_OFFSET",
          "[tool_offsets][medusahc]") {
    // The controller applies a tool's offsets only on a swap; MOVE=0 shifts
    // the coordinates without moving the head over the print.
    PrinterDiscovery hw = stock_medusahc_printer();

    CHECK(to_::activate_mounted_offset_gcode(hw, 2, 2) == "MHC_TOOL_OFFSET T=2 MOVE=0");
    // Another tool's offset applied now would shift the head by the wrong
    // correction.
    CHECK(to_::activate_mounted_offset_gcode(hw, 1, 2).empty());
    CHECK(to_::activate_mounted_offset_gcode(hw, 1, -1).empty());
    CHECK(to_::activate_mounted_offset_gcode(hw, -1, -1).empty());
}

TEST_CASE("tool offsets: models that apply a write on the next move need no activation",
          "[tool_offsets][medusahc]") {
    // klipper-toolchanger's transform reads the parameter per move; a
    // TOOL_OFFSET macro without the [medusahc] controller has no command.
    CHECK(to_::activate_mounted_offset_gcode(toolchanger_printer(), 1, 1).empty());
    CHECK(to_::activate_mounted_offset_gcode(tool_offset_macro_printer(), 1, 1).empty());
    CHECK(to_::activate_mounted_offset_gcode(plain_printer(), 0, 0).empty());
}

// Read-only models: offsets the printer measures and keeps itself

namespace {

json indx_frame() {
    return json{{"save_variables",
                 {{"variables",
                   {{"t1_offset_x", 0.12},
                    {"t1_offset_y", -0.045},
                    {"t1_offset_z", 0.03},
                    {"global_z_offset", -0.05}}}}}};
}

} // namespace

TEST_CASE("tool offsets: INDX offsets are read-only", "[tool_offsets]") {
    auto hw = indx_printer();
    CHECK(to_::reads_axis(hw, Axis::X));
    CHECK(to_::reads_axis(hw, Axis::Y));
    CHECK(to_::reads_axis(hw, Axis::Z));
    CHECK_FALSE(to_::supports_axis(hw, Axis::Z));
    CHECK_FALSE(to_::supports_axis(hw, Axis::X));
    CHECK_FALSE(to_::supports_per_tool_offsets(hw));
    CHECK(to_::set_tool_offset_gcode(hw, Axis::Z, 1, 50).empty());
    CHECK(to_::save_tool_offset_gcode(hw, Axis::Z, 1, 50).empty());
    CHECK(to_::required_status_objects(hw).empty());
    CHECK_FALSE(to_::persist_requires_save_config(hw));

    CHECK_FALSE(to_::reads_axis(plain_printer(), Axis::Z));
    CHECK(to_::reads_axis(toolchanger_printer(), Axis::X));
}

TEST_CASE("tool offsets: INDX reads save_variables", "[tool_offsets]") {
    auto reader = to_::resolve_reader(indx_printer());
    const json frame = indx_frame();
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::X, 1, "T1") == 120);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Y, 1, "T1") == -45);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 1, "T1") == 30);
    CHECK(to_::read_global_z_offset_microns(reader, frame) == -50);
    CHECK_FALSE(to_::read_tool_offset_microns(reader, frame, Axis::Z, 2, "T2").has_value());

    const json other = {{"extruder", {{"temperature", 200.0}}}};
    CHECK_FALSE(to_::read_tool_offset_microns(reader, other, Axis::Z, 1, "T1").has_value());
    CHECK_FALSE(to_::read_global_z_offset_microns(reader, other).has_value());

    const json text = {
        {"save_variables", {{"variables", {{"t1_offset_x", "0.1"}, {"global_z_offset", "0.1"}}}}}};
    CHECK_FALSE(to_::read_tool_offset_microns(reader, text, Axis::X, 1, "T1").has_value());
    CHECK_FALSE(to_::read_global_z_offset_microns(reader, text).has_value());
}

TEST_CASE("tool offsets: the INDX Suite's screen copy is read first", "[tool_offsets][indx]") {
    auto reader = to_::resolve_reader(indx_printer());
    const json offsets = json::array({{{"x", 0.0}, {"y", 0.0}, {"z", 0.0}},
                                      {{"x", 0.2}, {"y", nullptr}, {"z", -0.01}},
                                      nullptr});
    const json frame = {
        {"indx_api", {{"screen", {{"offsets", offsets}, {"global_z_offset", 0.07}}}}},
        {"save_variables",
         {{"variables", {{"t1_offset_x", 0.12}, {"t1_offset_y", -0.045}, {"t2_offset_z", 0.3}}}}}};
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::X, 1, "T1") == 200);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 1, "T1") == -10);
    CHECK(to_::read_global_z_offset_microns(reader, frame) == 70);
    // A saved zero is a reading.
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 0, "T0") == 0);
    // Null on the screen is never saved, not zero: save_variables answers, or nothing does.
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Y, 1, "T1") == -45);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 2, "T2") == 300);
    const json screen_only = {{"indx_api", {{"screen", {{"offsets", offsets}}}}}};
    CHECK_FALSE(to_::read_tool_offset_microns(reader, screen_only, Axis::Y, 1, "T1").has_value());
    CHECK_FALSE(to_::read_tool_offset_microns(reader, screen_only, Axis::X, 2, "T2").has_value());
    CHECK_FALSE(to_::read_tool_offset_microns(reader, screen_only, Axis::X, 5, "T5").has_value());
    CHECK_FALSE(to_::read_global_z_offset_microns(reader, screen_only).has_value());
}

TEST_CASE("tool offsets: models without a global Z read none", "[tool_offsets]") {
    auto reader = to_::resolve_reader(toolchanger_printer());
    CHECK_FALSE(to_::read_global_z_offset_microns(reader, indx_frame()).has_value());
    CHECK_FALSE(to_::read_global_z_offset_microns(to_::OffsetReader{}, indx_frame()).has_value());
}

TEST_CASE("tool offsets: only klipper-toolchanger's probe offset belongs to T0",
          "[tool_offsets][reference_tool]") {
    // Every move adds the mounted tool's own gcode offsets, measured against T0.
    CHECK(to_::probe_reference_tool(toolchanger_printer()) == std::optional<int>(0));
    // A shared probe may still read right with a remapped or per-tool probe: asked, not refused.
    CHECK_FALSE(to_::probe_needs_reference_mounted(toolchanger_printer()));
    CHECK_FALSE(to_::probe_reference_tool(plain_printer()).has_value());
    CHECK_FALSE(to_::probe_reference_tool(tool_offset_macro_printer()).has_value());
    CHECK_FALSE(to_::probe_reference_tool(stock_medusahc_printer()).has_value());
}

// Reforge (ff_toolchange): read like klipper-toolchanger, saved by SAVE_CONFIG

namespace {

/// A Creator 5 Pro on Reforge: klipper-toolchanger's objects plus ff_toolchange.
PrinterDiscovery reforge_printer() {
    json objects = toolchanger_objects(4);
    objects.push_back("ff_toolchange");
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

} // namespace

TEST_CASE("tool offsets: Reforge is followed and saved by SAVE_CONFIG, never written",
          "[tool_offsets][reforge]") {
    // Reforge registers neither SET_TOOL_PARAMETER nor SAVE_TOOL_PARAMETER,
    // and its offsets are derived from measured nozzle positions, so no axis
    // is editable here. Its calibration stages its own result, which makes
    // the save a bare SAVE_CONFIG: the axes are followed for Save.
    PrinterDiscovery hw = reforge_printer();

    CHECK(to_::provider_name(hw) == "Reforge ff_toolchange");
    CHECK_FALSE(to_::supports_per_tool_offsets(hw));
    CHECK(to_::persist_requires_save_config(hw));
    CHECK(to_::required_status_objects(hw).empty());
    CHECK(to_::probe_reference_tool(hw) == std::optional<int>(0));
    for (Axis axis : helix::kAllAxes) {
        CAPTURE(helix::axis_letter(axis));
        CHECK_FALSE(to_::supports_axis(hw, axis));
        CHECK(to_::reads_axis(hw, axis));
        CHECK(to_::firmware_stages_axis(hw, axis));
        CHECK(to_::set_tool_offset_gcode(hw, axis, 1, -50).empty());
        CHECK(to_::save_tool_offset_gcode(hw, axis, 1, -50).empty());
        CHECK(to_::activate_mounted_offset_gcode(hw, 1, 1).empty());
        CHECK(to_::stage_live_offset_gcode(hw, axis, 1) ==
              (axis == Axis::Z ? "TOOL_Z_ADJUST TOOL=1 ADJUST=0 SAVE=1" : ""));
    }
    CHECK(to_::stage_live_offset_gcode(hw, Axis::Z, -1).empty());

    // The derived offsets ride on `tool T<n>`, in klipper-toolchanger's names.
    auto reader = to_::resolve_reader(hw);
    const json frame = {
        {"tool T1",
         {{"gcode_x_offset", -0.1104}, {"gcode_y_offset", 0.0}, {"gcode_z_offset", 3.2}}}};
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::X, 1, "T1") == -110);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Y, 1, "T1") == 0);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 1, "T1") == 3200);
}

TEST_CASE("tool offsets: writable models keep all three axes and stage none", "[tool_offsets]") {
    // klipper-toolchanger's gcode_x/y/z_offset are three fields written by one
    // command, and MedusaHC's controller applies t<n>_off_x/y/z together, so a
    // caller may loop kAllAxes. Neither leaves a write to the firmware. INDX is
    // read-only and persists its own measurements: nothing staged for Save.
    for (Axis axis : helix::kAllAxes) {
        CAPTURE(helix::axis_letter(axis));
        CHECK(to_::supports_axis(toolchanger_printer(), axis));
        CHECK_FALSE(to_::firmware_stages_axis(toolchanger_printer(), axis));
        CHECK(to_::supports_axis(tool_offset_macro_printer(), axis));
        CHECK_FALSE(to_::firmware_stages_axis(tool_offset_macro_printer(), axis));
        CHECK_FALSE(to_::firmware_stages_axis(indx_printer(), axis));
        CHECK_FALSE(to_::supports_axis(plain_printer(), axis));
        CHECK_FALSE(to_::firmware_stages_axis(plain_printer(), axis));
        CHECK(to_::stage_live_offset_gcode(toolchanger_printer(), axis, 1).empty());
        CHECK(to_::stage_live_offset_gcode(tool_offset_macro_printer(), axis, 1).empty());
        CHECK(to_::stage_live_offset_gcode(indx_printer(), axis, 1).empty());
    }
}
