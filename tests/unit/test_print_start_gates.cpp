// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_print_start_gates.cpp
 * @brief Pure-rule tests for the print-start gate core (print_start_checks.h).
 *
 * Run with: ./build/bin/helix-tests "[print-start][gate-pipeline]"
 */

#include "../lvgl_test_fixture.h"
#include "ams_types.h"
#include "core/temperature_units.h"
#include "filament_mapper.h"
#include "lvgl.h"
#include "moonraker_types.h"
#include "print_start_checks.h"
#include "translation_loader.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
/// Minimal context with the field(s) a rule reads; everything else default.
PrintStartContext ctx_with(std::function<void(PrintStartContext&)> seed) {
    PrintStartContext ctx;
    seed(ctx);
    return ctx;
}

/// Look a gate up by name. Tests must not index the pipeline positionally:
/// inserting a gate renumbers every later one and silently retargets the test.
const PrintStartGate& gate_named(const char* name) {
    const auto& gates = default_print_start_gates();
    const auto it = std::find_if(gates.begin(), gates.end(), [&](const PrintStartGate& g) {
        return g.name == std::string(name);
    });
    REQUIRE(it != gates.end());
    return *it;
}
} // namespace

// unresolved_tools_in

TEST_CASE("unresolved_tools_in: which tools are reported", "[print-start][gate-pipeline]") {
    ToolMapping resolved;
    resolved.tool_index = 0;
    resolved.mapped_slot = 2;
    ToolMapping auto_t0;
    auto_t0.tool_index = 0;
    auto_t0.is_auto = true;
    ToolMapping auto_t1 = auto_t0;
    auto_t1.tool_index = 1;
    struct Row {
        const char* name;
        size_t colors;
        bool bypass;
        std::vector<ToolMapping> mappings;
        std::vector<int> unresolved;
    };
    const Row rows[] = {
        {"single color never warns", 1, false, {auto_t0}, {}},
        {"bypass suppresses", 3, true, {auto_t0}, {}},
        {"no mappings", 3, false, {}, {}},
        {"multi-color unresolved tool", 2, false, {resolved, auto_t1}, {1}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrintStartContext c;
        c.filament_color_count = row.colors;
        c.any_bypass_active = row.bypass;
        c.mappings = row.mappings;
        CHECK(unresolved_tools_in(c) == row.unresolved);
    }
}

// insufficient_spool_weight_in

TEST_CASE("insufficient_spool_weight_in: when the external spool is short",
          "[print-start][gate-pipeline][filament_diameter]") {
    // spool_g < 0 is no spool; needed_g 0 is silence.
    struct Row {
        const char* name;
        float spool_g;
        double total_g;
        double length_mm;
        float diameter_mm;
        bool ams;
        bool bypass;
        float needed_g;
    };
    const Row rows[] = {
        {"no spool", -1, 40, 0, 1.75f, false, false, 0},
        {"no metadata", 5, 0, 0, 1.75f, false, false, 0},
        {"spool weight unknown", 0, 100, 0, 1.75f, false, false, 0},
        {"enough", 50, 40, 0, 1.75f, false, false, 0},
        {"short", 30, 40, 0, 1.75f, false, false, 40},
        // 100 m of PLA is about 298 g at 1.75 mm and 791 g at 2.85 mm.
        {"length times density", 5, 0, 100000, 1.75f, false, false, 298},
        {"length, enough at 1.75", 500, 0, 100000, 1.75f, false, false, 0},
        {"length, short at 2.85", 500, 0, 100000, 2.85f, false, false, 791},
        // A lane-fed print never touches the external spool; a bypass-fed one does.
        {"lane-fed AMS print", 386, 1900, 0, 1.75f, true, false, 0},
        {"bypass is the feed", 386, 1900, 0, 1.75f, true, true, 1900},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrintStartContext c;
        if (row.spool_g >= 0) {
            SlotInfo spool;
            spool.remaining_weight_g = row.spool_g;
            spool.material = "PLA";
            c.external_spool = spool;
        }
        if (row.total_g > 0 || row.length_mm > 0) {
            FileMetadata md;
            md.filament_weight_total = row.total_g;
            md.filament_total = row.length_mm;
            c.metadata = md;
        }
        c.filament_diameter_mm = row.diameter_mm;
        c.ams_manages_filament = row.ams;
        c.has_active_backend = row.ams;
        c.any_bypass_active = row.bypass;

        const auto r = insufficient_spool_weight_in(c);
        REQUIRE(r.has_value() == (row.needed_g > 0));
        if (r) {
            CHECK(r->first == Catch::Approx(row.needed_g).epsilon(0.01));
            CHECK(r->second == row.spool_g);
        }
    }
}

// material_mismatches_in

namespace {
enum class Feed { Lane, External, Bypass };

/// A file sliced for @p file printing from a lane, the external spool, or the bypass past
/// a lane that matches, with @p loaded there. An empty @p file is a tool of unknown
/// material; @p grams below zero is a slicer that wrote no per-tool weights.
PrintStartContext loaded_ctx(Feed feed, const char* file, const char* loaded, double grams = -1) {
    PrintStartContext c;
    c.has_file_facts = true;
    c.ams_available = feed != Feed::External;
    if (feed == Feed::External) {
        c.filament_materials = {file};
    } else {
        const int tool = feed == Feed::Bypass ? 1 : 0;
        if (*file) {
            GcodeToolInfo t;
            t.tool_index = tool;
            t.material = file;
            c.tool_info = {t};
        }
        ToolMapping m;
        m.tool_index = tool;
        m.mapped_slot = tool;
        // The mapper flags a different polymer, never a different grade of one.
        m.material_mismatch = feed == Feed::Lane && std::string(file).rfind("PETG", 0) == 0;
        c.mappings = {m};
    }
    if (feed == Feed::Lane) {
        AvailableSlot s;
        s.slot_index = 0;
        s.backend_index = -1;
        s.material = loaded;
        c.available_slots = {s};
    } else {
        SlotInfo spool;
        spool.material = loaded;
        c.external_spool = spool;
    }
    if (feed == Feed::Bypass) {
        c.any_bypass_active = true;
        c.tools_used = {1};
        c.filament_color_count = 4; // full profile palette, one tool used
    }
    if (grams >= 0) {
        FileMetadata md;
        md.filament_weights = {grams};
        c.metadata = md;
    }
    return c;
}
} // namespace

TEST_CASE("material_mismatches_in: lane, external spool and bypass",
          "[print-start][gate-pipeline][grade]") {
    enum class Found { Nothing, Material, Grade };
    struct Row {
        Feed feed;
        const char* file;
        const char* loaded;
        double grams;
        Found found;
    };
    const Row rows[] = {
        {Feed::Lane, "PETG", "PLA", -1, Found::Material},
        {Feed::Lane, "PETG", "PLA", 0, Found::Nothing}, // the file never extrudes from it
        {Feed::Lane, "", "PLA", -1, Found::Nothing},
        {Feed::Lane, "PLA-CF", "PLA", 12, Found::Grade},
        {Feed::Lane, "PLA-CF", "PLA-CF", 12, Found::Nothing},
        {Feed::Lane, "PLA-CF", "PLA", 0, Found::Nothing},
        {Feed::External, "ABS", "PLA", -1, Found::Material},
        {Feed::External, "ASA-GF", "ASA", -1, Found::Grade},
        {Feed::External, "PLA+", "PLA", -1, Found::Nothing}, // marketing names are not grades
        {Feed::External, "Silk PLA", "PLA", -1, Found::Nothing},
        {Feed::Bypass, "ASA-GF", "PLA", -1, Found::Material},
        {Feed::Bypass, "ASA-GF", "asa-gf", -1, Found::Nothing},
        {Feed::Bypass, "ASA-GF", "ASA-GF+", -1, Found::Nothing},
        {Feed::Bypass, "ASA-GF", "ASA", -1, Found::Grade},
        {Feed::Bypass, "ASA-GF", "ASA-CF", -1, Found::Grade},
        {Feed::Bypass, "ASA-GF", "", -1, Found::Nothing},
    };
    for (const auto& row : rows) {
        INFO(static_cast<int>(row.feed)
             << ": " << row.file << " / " << row.loaded << " " << row.grams);
        const auto out =
            material_mismatches_in(loaded_ctx(row.feed, row.file, row.loaded, row.grams));
        REQUIRE(out.size() == (row.found == Found::Nothing ? 0u : 1u));
        if (!out.empty()) {
            CHECK(out[0].tool_index == (row.feed == Feed::Bypass ? 1 : 0));
            CHECK(out[0].expected_material == row.file);
            CHECK(out[0].loaded_material == row.loaded);
            CHECK(out[0].grade_only == (row.found == Found::Grade));
        }
    }
    CHECK(material_mismatches_in(PrintStartContext{}).empty()); // no file, no question
}

TEST_CASE("gate material_compatibility: the dialog names the tools, materials and grade direction",
          "[print-start][gate-pipeline][grade][numbering]") {
    const auto& gate = gate_named("material_compatibility");
    auto warned = [&gate](const PrintStartContext& c) {
        auto r = gate.evaluate(c);
        REQUIRE(r.verdict == CheckResult::Verdict::Warn);
        CHECK_FALSE(r.title.empty());
        CHECK_FALSE(r.proceed_label.empty());
        return r;
    };

    // Loaded spool is the filled one: the direction that costs a nozzle.
    const auto abrasive = warned(loaded_ctx(Feed::External, "ASA", "ASA-GF"));
    CHECK(abrasive.body.find("hardened") != std::string::npos);
    const auto benign = warned(loaded_ctx(Feed::External, "ASA-GF", "ASA"));
    CHECK(benign.body.find("hardened") == std::string::npos);
    CHECK(benign.body.find("ASA-GF") != std::string::npos);
    CHECK(warned(loaded_ctx(Feed::External, "PETG", "PLA")).title != abrasive.title);

    // T0 is the slicer's tool number, so tools are named 0-based, not by physical lane.
    PrintStartContext two;
    two.has_file_facts = true;
    two.ams_available = true;
    for (int tool = 0; tool < 2; ++tool) {
        GcodeToolInfo t;
        t.tool_index = tool;
        t.material = tool == 0 ? "PETG" : "ABS";
        two.tool_info.push_back(t);
        ToolMapping m;
        m.tool_index = tool;
        m.mapped_slot = tool;
        m.mapped_backend = 0;
        m.material_mismatch = true;
        two.mappings.push_back(m);
        AvailableSlot s;
        s.slot_index = tool;
        s.backend_index = 0;
        s.material = "PLA";
        two.available_slots.push_back(s);
    }
    const auto r = warned(two);
    CHECK(r.body.find("T0") != std::string::npos);
    CHECK(r.body.find("T1") != std::string::npos);
    CHECK(r.body.find("°C") != std::string::npos);

    // The per-test reset puts °C back.
    helix::units::set_display_temp_unit(helix::units::TempUnit::Fahrenheit);
    const std::string f = gate.evaluate(two).body;
    CHECK(f.find("°F") != std::string::npos);
    CHECK(f.find("°C") == std::string::npos);
}

// Grade mismatches: same polymer, different filler

TEST_CASE("material_mismatches_in: bypass falls back to palette materials",
          "[print-start][gate-pipeline]") {
    // No mapping-card tool_info (e.g. scan produced tools_used but the card
    // was never built); the file's palette still names the used tool's
    // material.
    auto ctx = ctx_with([](PrintStartContext& c) {
        c.has_file_facts = true;
        c.any_bypass_active = true;
        c.tools_used = {2};
        c.filament_materials = {"PLA", "PLA", "ASA-GF", "PLA"};
        SlotInfo spool;
        spool.material = "PETG";
        c.external_spool = spool;
    });
    auto out = material_mismatches_in(ctx);
    REQUIRE(out.size() == 1);
    CHECK(out[0].tool_index == 2);
    CHECK(out[0].expected_material == "ASA-GF");
    CHECK(out[0].loaded_material == "PETG");
}

// mixed_temperature_materials: materials the file uses that cannot share a print

TEST_CASE("materials_conflict_in_temperature: verdict per material pair",
          "[print-start][gate-pipeline][mixed-temp]") {
    struct Row {
        const char* a;
        const char* b;
        bool conflict;
    };
    const Row rows[] = {
        {"PLA", "ABS", true},
        {"PLA", "PETG", false},
        {"PETG", "ABS", false},
        {"PLA", "TPU", false},
        {"PLA", "PC", true},
        {"ABS", "PC", false},
        {"PLA", "PVA", false},
        {"PA-CF", "PLA", true},
        {"PLA+", "ABS", true},
        {"PLA", "PLA", false},
        // Names resolve through their base polymer; one nothing resolves never conflicts.
        {"PLA SnapSpeed", "ABS", true},
        {"Nylon", "PLA", true},
        {"Unobtainium", "PC", false},
        {"", "PC", false},
    };
    for (const auto& r : rows) {
        INFO(r.a << " + " << r.b);
        CHECK(materials_conflict_in_temperature(r.a, r.b) == r.conflict);
        CHECK(materials_conflict_in_temperature(r.b, r.a) == r.conflict);
    }
}

namespace {
/// A file whose palette is @p palette and which extrudes from @p used.
PrintStartContext mixed_file(std::vector<std::string> palette, std::set<int> used,
                             bool multiple_toolheads = false) {
    return ctx_with([&](PrintStartContext& c) {
        c.has_file_facts = true;
        c.filament_materials = std::move(palette);
        c.tools_used = std::move(used);
        c.multiple_toolheads = multiple_toolheads;
    });
}
} // namespace

TEST_CASE("gate mixed_temperature_materials: which materials a file prints, and the verdict",
          "[print-start][gate-pipeline][door][mixed-temp]") {
    struct Row {
        const char* name;
        std::vector<std::string> palette;
        std::set<int> used;
        std::vector<double> weights;
        std::vector<std::string> in_print;
        bool warns;
    };
    const Row rows[] = {
        {"one tool", {"PLA"}, {0}, {}, {"PLA"}, false},
        {"one material twice", {"PLA", "PLA"}, {0, 1}, {}, {"PLA"}, false},
        {"compatible pair", {"PLA", "PETG"}, {0, 1}, {}, {"PLA", "PETG"}, false},
        {"unknown name", {"Unobtainium", "ABS"}, {0, 1}, {}, {"Unobtainium", "ABS"}, false},
        {"conflicting pair", {"PLA", "ABS"}, {0, 1}, {}, {"PLA", "ABS"}, true},
        {"full palette, T0 alone", {"PLA", "ABS", "PC"}, {0}, {}, {"PLA"}, false},
        {"used tools deduplicated", {"PLA", "ABS", "PLA"}, {0, 2}, {}, {"PLA"}, false},
        {"no scan, several materials", {"PLA", "ABS"}, {}, {}, {}, false},
        {"no scan, one material", {"ABS"}, {}, {}, {"ABS"}, false},
        {"weights name both", {"PLA", "ABS"}, {}, {3.0, 4.0}, {"PLA", "ABS"}, true},
        {"weights name the first", {"PLA", "ABS"}, {}, {3.0, 0.0}, {"PLA"}, false},
        {"weights name the second", {"PLA", "ASA"}, {}, {0.0, 12.5}, {"ASA"}, false},
    };
    const auto& g = gate_named("mixed_temperature_materials");
    using V = CheckResult::Verdict;
    for (const auto& row : rows) {
        INFO(row.name);
        auto ctx = mixed_file(row.palette, row.used);
        if (!row.weights.empty()) {
            FileMetadata md;
            md.filament_weights = row.weights;
            ctx.metadata = md;
        }
        CHECK(materials_in_print(ctx) == row.in_print);
        CHECK(g.evaluate(ctx).verdict == (row.warns ? V::Warn : V::Pass));
    }

    // The mapping card's material for a tool wins over the palette's.
    auto carded = mixed_file({"PLA", "PLA"}, {0, 1});
    carded.tool_info = {GcodeToolInfo{1, 0, "PC"}};
    CHECK(g.evaluate(carded).verdict == V::Warn);

    auto no_file = mixed_file({"PLA", "ABS"}, {0, 1});
    no_file.has_file_facts = false;
    CHECK(materials_in_print(no_file).empty());
    CHECK(g.evaluate(no_file).verdict == V::Pass);

    // The message names the cooler material first and says where the two meet.
    const auto one = g.evaluate(mixed_file({"PLA", "ABS"}, {0, 1}));
    REQUIRE(one.verdict == V::Warn);
    CHECK_FALSE(one.title.empty());
    CHECK_FALSE(one.proceed_label.empty());
    CHECK(one.severity == GateSeverity::Warning);
    CHECK(g.evaluate(mixed_file({"ABS", "PLA"}, {0, 1})).body == one.body);
    CHECK(one.body.find("PLA and ABS") != std::string::npos);
    CHECK(one.body.find("one nozzle") != std::string::npos);
    const auto many = g.evaluate(mixed_file({"PLA", "ABS"}, {0, 1}, true));
    CHECK(many.body.find("one nozzle") == std::string::npos);
    CHECK(many.body.find("chamber") != std::string::npos);
}

// bypass_engaged_lane_print + unaccounted_toolhead_filament gates

TEST_CASE("gate bypass_engaged_lane_print: fires only on bypass with a multi-tool file",
          "[print-start][gate-pipeline][1904]") {
    struct Row {
        const char* name;
        bool ams;
        bool bypass;
        size_t colors;
        std::set<int> used;
        bool warns;
    };
    const Row rows[] = {
        {"no bypass", true, false, 4, {}, false},
        {"single color", true, true, 1, {}, false},
        {"multi color, no scan", true, true, 4, {}, true},
        {"full palette, one tool used", false, true, 4, {1}, false},
        {"two tools used", true, true, 4, {0, 2}, true},
        {"one spool path has no bypass to turn off", false, true, 4, {0, 2}, false},
    };
    const auto& g = gate_named("bypass_engaged_lane_print");
    for (const auto& row : rows) {
        INFO(row.name);
        PrintStartContext c;
        c.ams_available = row.ams;
        c.any_bypass_active = row.bypass;
        c.filament_color_count = row.colors;
        c.tools_used = row.used;
        const auto r = g.evaluate(c);
        REQUIRE((r.verdict == CheckResult::Verdict::Warn) == row.warns);
        if (row.warns) {
            CHECK_FALSE(r.title.empty());
            CHECK_FALSE(r.proceed_label.empty());
            CHECK(r.body.find("bypass") != std::string::npos);
        }
    }
}

// The advice follows the hardware: a backend with a lane-free retract clears the toolhead
// itself, any other needs a manual pull.
TEST_CASE("gate unaccounted_toolhead_filament: verdict and advice",
          "[print-start][gate-pipeline][toolhead]") {
    enum class Advice { None, Printer, Manual };
    struct Row {
        const char* name;
        bool bypass;
        std::vector<std::optional<bool>> unaccounted;
        std::vector<bool> clearable;
        Advice advice;
    };
    const Row rows[] = {
        {"cannot determine", false, {}, {}, Advice::None},
        {"accounted for", false, {false}, {true}, Advice::None},
        {"bypass accounts for it", true, {true}, {true}, Advice::None},
        {"the printer can clear it", false, {true}, {true}, Advice::Printer},
        {"the printer cannot", false, {true}, {false}, Advice::Manual},
        {"no capability entry", false, {true}, {}, Advice::Manual},
    };
    const auto& g = gate_named("unaccounted_toolhead_filament");
    for (const auto& row : rows) {
        INFO(row.name);
        PrintStartContext c;
        c.any_bypass_active = row.bypass;
        c.toolhead_unaccounted = row.unaccounted;
        c.toolhead_clearable = row.clearable;
        const auto r = g.evaluate(c);
        REQUIRE((r.verdict == CheckResult::Verdict::Warn) == (row.advice != Advice::None));
        if (row.advice != Advice::None) {
            CHECK_FALSE(r.title.empty());
            CHECK_FALSE(r.proceed_label.empty());
            CHECK((r.body.find("Pull it out manually") != std::string::npos) ==
                  (row.advice == Advice::Manual));
            CHECK((r.body.find("refuse to load a slot") != std::string::npos) ==
                  (row.advice == Advice::Printer));
        }
    }
}

namespace {
/// An AMS printer with an active backend and @p lanes required but empty (tool, slot).
PrintStartContext lanes_ctx(std::vector<std::pair<int, int>> lanes) {
    PrintStartContext c;
    c.ams_manages_filament = true;
    c.has_active_backend = true;
    c.empty_required_lanes = {lanes.begin(), lanes.end()};
    return c;
}
/// No lane system, and a runout sensor that reads empty.
PrintStartContext empty_runout_ctx() {
    PrintStartContext c;
    c.runout_enabled = true;
    c.runout_available = true;
    c.runout_detected = false;
    return c;
}
} // namespace

TEST_CASE("gate required_filament_present: warns on an empty source the print needs",
          "[print-start][gate-pipeline][1904]") {
    auto auto_unload = lanes_ctx({{0, 1}});
    auto_unload.any_auto_unload_backend = true; // e.g. AD5X IFS post-print retract

    // Slot 5 of two units is the second unit's lane 2.
    auto multi_unit = lanes_ctx({{0, 5}});
    AvailableSlot slot{};
    slot.slot_index = 5;
    slot.backend_index = 0;
    slot.local_slot_index = 1;
    slot.unit_display_name = "Turtle_2";
    slot.noun = helix::ui::LaneNoun::Lane;
    slot.is_empty = true;
    multi_unit.available_slots = {slot};

    // A single-tool bypass print feeds from the external spool; a multi-tool one needs lanes.
    auto bypass_one = lanes_ctx({{1, 2}});
    bypass_one.ams_available = true;
    bypass_one.any_bypass_active = true;
    bypass_one.tools_used = {1};
    auto bypass_two = lanes_ctx({{2, 3}});
    bypass_two.ams_available = true;
    bypass_two.any_bypass_active = true;
    bypass_two.tools_used = {0, 2};

    auto no_sensor = empty_runout_ctx();
    no_sensor.runout_available = false;

    // An always-on bypass on a one-path printer proves nothing about the toolhead.
    auto one_path = empty_runout_ctx();
    one_path.any_bypass_active = true;
    one_path.has_active_backend = true;
    one_path.tools_used = {0};
    auto engaged_bypass = one_path;
    engaged_bypass.ams_available = true;

    struct Row {
        const char* name;
        PrintStartContext ctx;
        bool warns;
        std::vector<std::string> says;
        const char* never;
    };
    const Row rows[] = {
        {"auto-unload backend", auto_unload, false, {}, nullptr},
        // The gcode tool spells as "T0"; the lane is a 1-based label.
        {"two empty lanes", lanes_ctx({{0, 0}, {2, 3}}), true, {"T0", "Slot 1"}, "Tool 0"},
        {"one empty lane", lanes_ctx({{3, 4}}), true, {"T3", "Slot 5"}, "Tool 3"},
        {"multi-unit lane", multi_unit, true, {"Turtle_2", "Lane 2"}, "Lane 6"},
        {"every lane fed", lanes_ctx({}), false, {}, nullptr},
        {"single-tool bypass", bypass_one, false, {}, nullptr},
        {"multi-tool bypass", bypass_two, true, {}, nullptr},
        {"runout reads empty", empty_runout_ctx(), true, {}, nullptr},
        {"runout off", PrintStartContext{}, false, {}, nullptr},
        {"no runout sensor", no_sensor, false, {}, nullptr},
        {"one spool path", one_path, true, {}, nullptr},
        {"engaged AMS bypass", engaged_bypass, false, {}, nullptr},
    };
    const auto& g = gate_named("required_filament_present");
    for (const auto& row : rows) {
        INFO(row.name);
        const auto r = g.evaluate(row.ctx);
        REQUIRE((r.verdict == CheckResult::Verdict::Warn) == row.warns);
        if (row.warns) {
            CHECK_FALSE(r.title.empty());
            CHECK_FALSE(r.proceed_label.empty());
        }
        for (const auto& text : row.says) {
            CHECK(r.body.find(text) != std::string::npos);
        }
        if (row.never) {
            CHECK(r.body.find(row.never) == std::string::npos);
        }
    }
    CHECK(g.evaluate(lanes_ctx({{3, 4}})).alert == helix::alerts::Alert::EmptySlotBlock);
}

// unresolved_tools + material gates: verdict shape only (rules covered above)

TEST_CASE("gate unresolved_tools: warns with Start Anyway and verbatim title",
          "[print-start][gate-pipeline]") {
    auto ctx = ctx_with([](PrintStartContext& c) {
        c.filament_color_count = 2;
        ToolMapping unresolved;
        unresolved.tool_index = 1;
        unresolved.is_auto = true;
        c.mappings = {unresolved};
        GcodeToolInfo t;
        t.tool_index = 1;
        t.color_rgb = 0xFF0000;
        t.material = "PLA";
        c.tool_info = {t};
    });
    auto r = gate_named("unresolved_tools").evaluate(ctx);
    REQUIRE(r.verdict == CheckResult::Verdict::Warn);
    CHECK(r.title == "Color Mismatch");
    CHECK(r.proceed_label == "Start Anyway");
    CHECK(r.alert == helix::alerts::Alert::ColorMismatch);
}

// Runner mechanics (toy gates, no printer state needed)

#include "ui_modal.h"
#include "ui_print_start_controller.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_start_controller_test_access.h"
#include "../ui_test_utils.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

namespace {

using namespace helix::ui;

CheckResult warn_result(const char* title, const char* proceed_label = "Start Anyway") {
    CheckResult r;
    r.verdict = CheckResult::Verdict::Warn;
    r.title = title;
    r.body = "body";
    r.severity = GateSeverity::Warning;
    r.proceed_label = proceed_label;
    return r;
}
/// Fixture with a controller wired to counting callbacks. LVGLUITestFixture
/// (not bare LVGLTestFixture): modal_confirm builds XML components.
class GateRunnerFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    PrintStartController controller{state, nullptr};
    int button_updates = 0;
    int cancelled = 0;
    bool gate_b_ran = false;

    GateRunnerFixture() {
        state.init_subjects(false);
        // The app registers the modal callbacks at startup.
        helix::ui::modal_init_subjects();
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        controller.set_api(api.get());
        controller.set_update_print_button([this]() { ++button_updates; });
        controller.set_on_print_cancelled([this]() { ++cancelled; });
    }
    ~GateRunnerFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

// The next gate's dialog captures what is on screen for its blurred backdrop, so the dialog
// just answered must be gone before the next gate runs.
namespace {
lv_obj_t* g_top_dialog_when_second_gate_ran = nullptr;
bool g_second_gate_ran = false;
} // namespace

TEST_CASE("gate runner: chained warnings are answered one at a time, then the start runs once",
          "[print-start][gate-pipeline]") {
    GateRunnerFixture fx;
    g_top_dialog_when_second_gate_ran = nullptr;
    g_second_gate_ran = false;
    std::vector<PrintStartGate> gates;
    gates.push_back({"toy_warn_a",
                     +[](const PrintStartContext&) { return warn_result("Toy A", "Proceed A"); }});
    gates.push_back({"toy_warn_b", +[](const PrintStartContext&) {
                         g_second_gate_ran = true;
                         g_top_dialog_when_second_gate_ran = ModalStack::instance().top_dialog();
                         return warn_result("Toy B", "Proceed B");
                     }});
    PrintStartControllerTestAccess::set_gates(fx.controller, std::move(gates));
    auto answer = [&fx]() {
        lv_obj_t* modal = PrintStartControllerTestAccess::print_gate_modal(fx.controller);
        REQUIRE(modal != nullptr);
        lv_obj_t* proceed = lv_obj_find_by_name(modal, "btn_primary");
        REQUIRE(proceed != nullptr);
        lv_obj_send_event(proceed, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    };

    PrintStartControllerTestAccess::run_gates(fx.controller);
    CHECK(PrintStartControllerTestAccess::gate_resume_index(fx.controller) == 0);
    CHECK(fx.button_updates == 0); // parked on the dialog

    answer();
    REQUIRE(g_second_gate_ran);
    CHECK(g_top_dialog_when_second_gate_ran == nullptr);
    CHECK(PrintStartControllerTestAccess::gate_resume_index(fx.controller) == 1);
    // Captions are copied into the dialog, so they outlive the first gate's frame.
    CHECK(UITest::button_text(PrintStartControllerTestAccess::print_gate_modal(fx.controller),
                              "btn_primary") == "Proceed B");

    answer();
    // Past the last gate, execute_print_start() fails on the missing prep manager: the button
    // comes back and the start ends, each exactly once.
    CHECK(PrintStartControllerTestAccess::print_gate_modal(fx.controller) == nullptr);
    CHECK(fx.button_updates == 1);
    CHECK(fx.cancelled == 1);
}

TEST_CASE("gate runner: a cancelled warning and a block never start the print",
          "[print-start][gate-pipeline][printer_stop]") {
    for (const auto verdict : {CheckResult::Verdict::Warn, CheckResult::Verdict::Block}) {
        INFO((verdict == CheckResult::Verdict::Warn ? "warn" : "block"));
        GateRunnerFixture fx;
        std::vector<PrintStartGate> gates;
        gates.push_back(
            {"toy_stop", verdict == CheckResult::Verdict::Warn
                             ? +[](const PrintStartContext&) { return warn_result("Toy"); }
                             : +[](const PrintStartContext&) {
                                   auto r = warn_result("Stops", "");
                                   r.verdict = CheckResult::Verdict::Block;
                                   r.severity = GateSeverity::Error;
                                   return r;
                               }});
        gates.push_back({"toy_after", +[](const PrintStartContext&) { return CheckResult{}; }});
        PrintStartControllerTestAccess::set_gates(fx.controller, std::move(gates));

        PrintStartControllerTestAccess::run_gates(fx.controller);
        REQUIRE(PrintStartControllerTestAccess::print_gate_modal(fx.controller) != nullptr);
        CHECK(PrintStartControllerTestAccess::gate_resume_index(fx.controller) == 0);
        CHECK(fx.button_updates == 0);

        PrintStartControllerTestAccess::gate_cancel(fx.controller);
        CHECK(PrintStartControllerTestAccess::print_gate_modal(fx.controller) == nullptr);
        CHECK(fx.button_updates == 1);
        CHECK(fx.cancelled == 1);
    }
}

// insufficient_lane_weights_in - the lane-fed counterpart
//
// Modeled on a K2 Plus case: an OrcaSlicer 2.4.2 file whose footer reads
//   ; filament used [g] = 0.00, 863.07, 0.00, 0.00, 0.00
// i.e. tool 1 needs 863 g. Lane 2 (slot index 1) held a Spoolman spool with
// 65 g left; lane 3 (slot index 2) held 1000 g. The user remapped from the
// first to the second. A whole-file-vs-external-spool check cannot tell the
// difference, because neither of its inputs mentions a tool.

namespace {

helix::AvailableSlot lane(int slot_index, int backend_index, float remaining_g) {
    helix::AvailableSlot s{};
    s.slot_index = slot_index;
    s.backend_index = backend_index;
    s.is_empty = false;
    s.remaining_weight_g = remaining_g;
    // Matches AmsState::collect_available_slots() for a single-unit backend:
    // local_slot_index is the unit's own slot_index, which equals the global
    // index when there is only one unit.
    s.local_slot_index = slot_index;
    return s;
}

helix::ToolMapping map_tool(int tool, int slot, int backend = 0) {
    helix::ToolMapping m{};
    m.tool_index = tool;
    m.mapped_slot = slot;
    m.mapped_backend = backend;
    return m;
}

/// The motivating file: tool 1 uses 863.07 g, every other tool 0.
PrintStartContext orca_ctx(int mapped_slot, float lane_remaining_g) {
    return ctx_with([mapped_slot, lane_remaining_g](PrintStartContext& c) {
        FileMetadata md;
        md.filament_weight_total = 863.07;
        c.metadata = md;
        c.tool_grams = {0.0, 863.07, 0.0, 0.0, 0.0};
        c.tools_used = {1};
        c.mappings = {map_tool(1, mapped_slot)};
        c.available_slots = {lane(mapped_slot, 0, lane_remaining_g)};
    });
}

} // namespace

TEST_CASE("insufficient_lane_weights_in: which lane is short, and how the dialog names it",
          "[print-start][gate-pipeline][2295]") {
    const auto with_total = [](std::vector<double> tool_grams, std::set<int> tools_used,
                               std::vector<helix::ToolMapping> mappings,
                               std::vector<helix::AvailableSlot> slots) {
        return ctx_with([&](PrintStartContext& c) {
            FileMetadata md;
            md.filament_weight_total = 863.07;
            c.metadata = md;
            c.tool_grams = tool_grams;
            c.tools_used = tools_used;
            c.mappings = mappings;
            c.available_slots = slots;
        });
    };
    auto bypassed = orca_ctx(/*slot=*/1, /*remaining=*/65.0f);
    bypassed.any_bypass_active = true;
    // Two units of 4 lanes: global slot 5 is the second unit's local lane 1.
    auto unit_lane = lane(5, 0, /*remaining=*/65.0f);
    unit_lane.local_slot_index = 1;
    unit_lane.unit_display_name = "Turtle_2";
    unit_lane.noun = helix::ui::LaneNoun::Lane;

    struct Row {
        const char* name;
        PrintStartContext ctx;
        std::vector<const char*> says; ///< empty: no shortfall
        const char* never;
    };
    // The tool spells as "T1", and the slot label is 1-indexed to match the picker.
    const Row rows[] = {
        {"mapped lane is short",
         orca_ctx(/*slot=*/1, /*remaining=*/65.0f),
         {"Slot 2", "65", "863", "T1"},
         "tool 1"},
        // No per-tool line and one tool used: the file total is that tool's.
        {"single tool takes the file total",
         with_total({}, {1}, {map_tool(1, 1)}, {lane(1, 0, 65.0f)}),
         {"65", "863"},
         "tool 1"},
        {"multi-unit lane",
         with_total({0.0, 863.07}, {1}, {map_tool(1, 5)}, {unit_lane}),
         {"Turtle_2", "Lane 2"},
         "Lane 6"},
        {"external spool",
         orca_ctx(helix::ui::kExternalSpoolSlot, /*remaining=*/65.0f),
         {"External Spool"},
         "Slot"},
        {"remapped to a full lane", orca_ctx(/*slot=*/2, /*remaining=*/1000.0f), {}, ""},
        // -1 is the "no figure on record" sentinel, not 0 g.
        {"unknown lane weight", orca_ctx(/*slot=*/3, /*remaining=*/-1.0f), {}, ""},
        // slot_index is unique only within a backend.
        {"resolves on the (slot, backend) pair",
         with_total({0.0, 863.07}, {1}, {map_tool(1, /*slot=*/0, /*backend=*/1)},
                    {lane(0, 0, 10.0f), lane(0, 1, 1000.0f)}),
         {},
         ""},
        // Dividing the total across tools would fabricate a split.
        {"multi-tool with no breakdown",
         with_total({}, {0, 1}, {map_tool(0, 0), map_tool(1, 1)},
                    {lane(0, 0, 10.0f), lane(1, 0, 10.0f)}),
         {},
         ""},
        {"mapping to no known lane",
         with_total({0.0, 863.07}, {1}, {map_tool(1, /*slot=*/4)},
                    {lane(0, 0, 1000.0f), lane(1, 0, 1000.0f)}),
         {},
         ""},
        {"unused tool on an empty lane",
         with_total({0.0, 863.07}, {1}, {map_tool(0, 0), map_tool(1, 2)},
                    {lane(0, 0, 0.0f), lane(2, 0, 1000.0f)}),
         {},
         ""},
        {"bypass defers to the spool check", bypassed, {}, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto shortfalls = insufficient_lane_weights_in(row.ctx);
        REQUIRE(shortfalls.size() == (row.says.empty() ? 0 : 1));
        if (row.says.empty()) {
            continue;
        }
        CHECK(shortfalls[0].tool_index == 1);
        CHECK(shortfalls[0].mapped_slot == row.ctx.mappings[0].mapped_slot);
        CHECK(shortfalls[0].remaining_g == 65.0f);
        CHECK(shortfalls[0].needed_g > 860.0f);
        const auto result = gate_named("insufficient_lane_weight").evaluate(row.ctx);
        REQUIRE(result.verdict == CheckResult::Verdict::Warn);
        CHECK_FALSE(result.proceed_label.empty());
        for (const char* text : row.says) {
            CAPTURE(text);
            CHECK(result.body.find(text) != std::string::npos);
        }
        CHECK(result.body.find(row.never) == std::string::npos);
    }
}

// printer_stopping_command - a file that calls a command this printer turns
// into an emergency stop

namespace {
PrinterStopCheck stops_at(size_t line, const char* command, const char* message) {
    PrinterStopCheck check;
    check.state = PrinterStopCheck::State::Stops;
    check.line_number = line;
    check.command = command;
    check.stop_message = message;
    return check;
}
} // namespace

TEST_CASE("gate printer_stopping_command: runs first and blocks only a file that calls one",
          "[print-start][gate-pipeline][printer_stop]") {
    REQUIRE_FALSE(default_print_start_gates().empty());
    CHECK(default_print_start_gates().front().name == std::string("printer_stopping_command"));
    const auto& gate = gate_named("printer_stopping_command");

    const auto with_message = gate.evaluate(ctx_with([](PrintStartContext& c) {
        c.printer_stop = stops_at(12, "m729", "M729 is not supported");
    }));
    REQUIRE(with_message.verdict == CheckResult::Verdict::Block);
    CHECK(with_message.severity == GateSeverity::Error);
    CHECK(with_message.title == "File Will Stop the Printer");
    CHECK(with_message.body ==
          "Line 12 calls m729, which this printer treats as an emergency stop. "
          "Re-slice the file with a profile made for this printer.\n\n"
          "Printer message: M729 is not supported");
    CHECK(with_message.proceed_label.empty());

    const auto bare = gate.evaluate(
        ctx_with([](PrintStartContext& c) { c.printer_stop = stops_at(3, "M8213", ""); }));
    REQUIRE(bare.verdict == CheckResult::Verdict::Block);
    CHECK(bare.body == "Line 3 calls M8213, which this printer treats as an emergency stop. "
                       "Re-slice the file with a profile made for this printer.");

    auto clean = ctx_with(
        [](PrintStartContext& c) { c.printer_stop.state = PrinterStopCheck::State::Clean; });
    CHECK(gate.evaluate(clean).verdict == CheckResult::Verdict::Pass);
    auto unchecked = ctx_with([](PrintStartContext& c) {
        c.printer_stop.state = PrinterStopCheck::State::NotRun;
        c.printer_stop.not_run_reason = "the file could not be read";
    });
    CHECK(gate.evaluate(unchecked).verdict == CheckResult::Verdict::Pass);
}

// door_open: an open door only matters to a material that needs a warm enclosure

namespace {
PrintStartContext door_file(std::vector<std::string> palette, std::vector<std::string> doors) {
    std::set<int> used;
    for (size_t i = 0; i < palette.size(); ++i) {
        used.insert(static_cast<int>(i));
    }
    auto ctx = mixed_file(std::move(palette), std::move(used));
    ctx.door_check_enabled = true;
    ctx.open_doors = std::move(doors);
    return ctx;
}
} // namespace

TEST_CASE("gate door_open: an open door warns only for a material that needs a warm enclosure",
          "[print-start][gate-pipeline][door]") {
    // Which materials need one comes from the filament database.
    REQUIRE_FALSE(filament::find_material("PLA")->needs_enclosure());
    REQUIRE_FALSE(filament::find_material("PETG")->needs_enclosure());
    REQUIRE(filament::find_material("ABS")->needs_enclosure());
    REQUIRE(filament::find_material("ASA")->needs_enclosure());

    struct Row {
        std::vector<std::string> materials;
        const char* wants_enclosure; ///< nullptr: none does
        bool door_open, check_on;
    };
    const Row rows[] = {
        {{"PLA"}, nullptr, true, true},
        {{"PETG"}, nullptr, true, true},
        {{"ABS"}, "ABS", true, true},
        {{"PLA", "ASA"}, "ASA", true, true},
        {{"Unobtainium"}, nullptr, true, true},
        {{}, nullptr, true, true},
        // A slicer's long name resolves through its base polymer, and keeps its own name.
        {{"ABS Generic"}, "ABS Generic", true, true},
        {{"ABS"}, "ABS", false, true},
        {{"ABS"}, "ABS", true, false},
    };
    const auto& gate = gate_named("door_open");
    for (const auto& row : rows) {
        CAPTURE(row.materials, row.door_open, row.check_on);
        const bool warns = row.wants_enclosure && row.door_open && row.check_on;
        std::optional<std::string> expected;
        if (row.wants_enclosure) {
            expected = row.wants_enclosure;
        }
        CHECK(enclosure_material_in(row.materials) == expected);
        CHECK(door_warning_material(row.check_on, row.door_open, row.materials) ==
              (warns ? expected : std::nullopt));
        auto ctx = door_file(row.materials, row.door_open ? std::vector<std::string>{"frontDoor"}
                                                          : std::vector<std::string>{});
        ctx.door_check_enabled = row.check_on;
        const auto r = gate.evaluate(ctx);
        CHECK(r.verdict == (warns ? CheckResult::Verdict::Warn : CheckResult::Verdict::Pass));
        if (warns) {
            CHECK(r.alert == helix::alerts::Alert::DoorOpenBeforePrint);
        }
    }
    auto no_facts = door_file({"ABS"}, {"frontDoor"});
    no_facts.has_file_facts = false;
    CHECK(gate.evaluate(no_facts).verdict == CheckResult::Verdict::Pass);

    // The material named is the one wanting the warmest chamber.
    const auto abs = filament::find_material("ABS");
    const auto pc = filament::find_material("PC");
    REQUIRE(pc.has_value());
    REQUIRE(pc->needs_enclosure());
    if (pc->chamber_temp_c != abs->chamber_temp_c) {
        const std::string warmer = pc->chamber_temp_c > abs->chamber_temp_c ? "PC" : "ABS";
        CHECK(enclosure_material_in({"ABS", "PC"}) == std::optional<std::string>(warmer));
        CHECK(enclosure_material_in({"PC", "ABS"}) == std::optional<std::string>(warmer));
    }
}

TEST_CASE("gate door_open: names the doors and the material, singular or plural",
          "[print-start][gate-pipeline][door]") {
    const auto& gate = gate_named("door_open");
    const auto one = gate.evaluate(door_file({"PLA", "ASA"}, {"frontDoor"}));
    CHECK(one.verdict == CheckResult::Verdict::Warn);
    CHECK(one.severity == GateSeverity::Warning);
    CHECK_FALSE(one.proceed_label.empty());
    CHECK_FALSE(one.title.empty());
    CHECK(one.body.rfind("frontDoor is open. ASA prints best in a warm, closed enclosure", 0) == 0);
    CHECK(one.body.find("Close it,") != std::string::npos);

    const auto two = gate.evaluate(door_file({"ABS"}, {"frontDoor", "topDoor"}));
    CHECK(two.body.rfind("frontDoor and topDoor are open. ABS prints best", 0) == 0);
    CHECK(two.body.find("Close them,") != std::string::npos);

    const auto three = gate.evaluate(door_file({"ABS"}, {"frontDoor", "topDoor", "lid"}));
    CHECK(three.body.rfind("frontDoor, topDoor and lid are open.", 0) == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "gate door_open: a locale's own list separator joins the doors",
                 "[print-start][gate-pipeline][door][i18n]") {
    struct RestoreLanguage {
        ~RestoreLanguage() {
            lv_translation_set_language(helix::ui::kIdentityLocale);
        }
    } restore;
    helix::ui::ensure_translation_loaded("ja");
    lv_translation_set_language("ja");

    const auto body =
        gate_named("door_open").evaluate(door_file({"ABS"}, {"frontDoor", "topDoor", "lid"})).body;
    INFO(body);
    CHECK(body.rfind("frontDoor\xe3\x80\x81topDoor\xe3\x81\xa8lid", 0) == 0); // 、 and と
}
