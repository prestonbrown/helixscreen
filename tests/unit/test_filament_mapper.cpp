// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_mapper.cpp
 * @brief FilamentMapper: which lane each tool gets, what is sent, what is warned about.
 */

#include "filament_mapper.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

constexpr auto Unvouched = helix::printer::ToolMappingOrigin::Unvouched;
constexpr auto Deliberate = helix::printer::ToolMappingOrigin::Deliberate;

// The distance is luminance weighted, and a match is a distance within tolerance.
TEST_CASE("colors_match holds within the tolerance", "[filament_mapper][color]") {
    struct Row {
        uint32_t a, b;
        bool match;
    };
    const Row rows[] = {
        {0xFF0000, 0xFF0000, true},  {0x800000, 0x8F0000, true}, // red shift of 15: distance ~8
        {0xFF0000, 0xF00000, true},  {0x00FF00, 0x00F000, true},
        {0xFF0000, 0x00FF00, false}, {0x000000, 0xFFFFFF, false},
    };
    for (const auto& row : rows) {
        INFO(std::hex << row.a << " vs " << row.b);
        CHECK(FilamentMapper::colors_match(row.a, row.b) == row.match);
    }
    CHECK(FilamentMapper::color_distance(0x000000, 0x00FF00) >
          FilamentMapper::color_distance(0x000000, 0x0000FF));
}

TEST_CASE("materials_match compares base materials and their compatibility groups",
          "[filament_mapper][material]") {
    const std::string long_name(200, 'X');
    struct Row {
        std::string a, b;
        bool match;
    };
    const Row rows[] = {
        {"PLA", "PLA", true},
        // Case-insensitive.
        {"PLA", "pla", true},
        {"Pla", "pLA", true},
        {"PETG", "petg", true},
        // One compatibility group.
        {"PLA", "PLA+", true},
        {"PLA", "PLA-CF", true},
        {"ABS", "ASA", true},
        // A brand's product name over a known base material.
        {"PLA", "PLA SnapSpeed", true},
        {"PLA SnapSpeed", "PLA", true},
        {"PLA SnapSpeed", "PLA SnapSpeed", true},
        {"PETG", "PETG Pro", true},
        {"ABS", "ABS Premium", true},
        {"PLA SnapSpeed", "PETG", false},
        {"ABS Premium", "PLA", false},
        // Different bases.
        {"PLA", "PETG", false},
        {"PLA", "ASA", false},
        {"PLA", "ABS", false},
        {"ASA", "PETG", false},
        {"ASA", "PLA", false},
        {"PETG", "TPU", false},
        // Both unknown match; unknown against known does not.
        {"", "", true},
        {"", "PLA", false},
        {"PLA", "", false},
        {long_name, long_name, true},
        {long_name, long_name + "Y", true},
        // Surrounding whitespace is trimmed.
        {"PLA ", "PLA", true},
        {"PLA", " PLA", true},
        {"PLA ", "PLA ", true},
    };
    for (const auto& row : rows) {
        INFO("\"" << row.a << "\" vs \"" << row.b << "\"");
        CHECK(FilamentMapper::materials_match(row.a, row.b) == row.match);
    }
}

TEST_CASE("find_closest_color_slot takes the closest loaded lane within tolerance",
          "[filament_mapper][slot]") {
    struct Row {
        const char* name;
        std::vector<AvailableSlot> slots;
        SlotKey want;
    };
    const Row rows[] = {
        {"no slots", {}, {-1, -1}},
        // An empty lane's stale colour never attracts a match, even exact.
        {"an empty exact lane and a far loaded one",
         {{0, 0, 0xFF0000, "PLA", true, -1}, {1, 0, 0x00FF00, "PLA", false, -1}},
         {-1, -1}},
        {"a loaded lane over an empty one of the same colour",
         {{0, 0, 0xFF0000, "PLA", true, -1}, {1, 0, 0xFF0000, "PLA", false, -1}},
         {1, 0}},
        {"the closest of several",
         {{0, 0, 0xFF0000, "PLA", false, -1},
          {1, 0, 0xF00000, "PLA", false, -1},
          {2, 0, 0x00FF00, "PLA", false, -1}},
         {0, 0}},
        {"nothing within tolerance",
         {{0, 0, 0x00FF00, "PLA", false, -1}, {1, 0, 0x0000FF, "PLA", false, -1}},
         {-1, -1}},
        {"the first of two backends' equal lanes",
         {{0, 0, 0xFF0000, "PLA", false, -1}, {0, 1, 0xFF0000, "PLA", false, -1}},
         {0, 0}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(FilamentMapper::find_closest_color_slot(0xFF0000, "", row.slots) == row.want);
    }
}

// compute_defaults
// A tool takes, in order: the lane firmware maps to it, the closest colour
// within tolerance among lanes of a compatible material, its own positional
// lane, then any unclaimed lane not known to be incompatible. An empty lane
// prints nothing, so no step takes one; a tool nothing fits stays AUTO. Lanes
// may be shared, and material_mismatch flags a mapped lane whose known material
// differs from the tool's.

TEST_CASE("compute_defaults maps each tool to a lane", "[filament_mapper][compute]") {
    using R = ToolMapping::MatchReason;
    struct Want {
        int slot;
        std::optional<R> reason = std::nullopt;
        std::optional<bool> mismatch = std::nullopt;
        int backend = -1; // checked when >= 0
    };
    struct Row {
        const char* name;
        std::vector<GcodeToolInfo> tools;
        std::vector<AvailableSlot> slots;
        std::vector<Want> want; // one per tool, in tool order
    };
    const Row rows[] = {
        {"no tools, no slots", {}, {}, {}},
        {"no tools but slots", {}, {{0, 0, 0xFF0000, "PLA", false, -1}}, {}},
        {"tools but no slots", {{0, 0xFF0000, "PLA"}}, {}, {{-1, R::AUTO}}},
        {"one tool, one matching slot",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, -1}},
         {{0, R::COLOR_MATCH, false, 0}}},
        {"firmware mapping beats a colour match",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, -1}, {1, 0, 0x00FF00, "PLA", false, 0}},
         {{1, R::FIRMWARE_MAPPING}}},
        {"firmware mapping onto the wrong material",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PETG", false, 0}},
         {{0, R::FIRMWARE_MAPPING, true}}},
        {"an empty firmware-mapped lane",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", true, 0}},
         {{-1, R::AUTO}}},
        {"two lanes firmware-mapped to one tool: the first",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, 0}, {1, 0, 0x00FF00, "PLA", false, 0}},
         {{0, R::FIRMWARE_MAPPING}}},
        {"wrong material skips the colour match for the positional lane",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PETG", false, -1}},
         {{0, std::nullopt, true}}},
        {"the free-lane fallback refuses a known-incompatible lane",
         {{0, 0xFF0000, "PLA"}},
         {{3, 0, 0xFF0000, "PETG", false, -1}},
         {{-1, R::AUTO}}},
        {"the free-lane fallback routes around to a compatible lane",
         {{0, 0xFF0000, "PLA"}},
         {{3, 0, 0xFF0000, "PETG", false, -1}, {4, 0, 0x0000FF, "PLA", false, -1}},
         {{4, std::nullopt, false}}},
        // A lane with no reported material cannot be proven incompatible.
        {"the free-lane fallback fills an unknown-material lane",
         {{0, 0xFF0000, "PLA"}},
         {{3, 0, 0x00FF00, "", false, -1}},
         {{3}}},
        {"no colour match falls to the positional lane",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0x00FF00, "PLA", false, -1}},
         {{0}}},
        {"two same-colour tools share the only close lane",
         {{0, 0xFF0000, "PLA"}, {1, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, -1}, {1, 0, 0x00FF00, "PLA", false, -1}},
         {{0}, {0}}},
        // Empty lanes report stale colours.
        {"empty lanes match nothing",
         {{0, 0xFF0000, "PLA"}, {1, 0x00FF00, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", true, -1}, {1, 0, 0x00FF00, "PLA", true, -1}},
         {{-1}, {-1}}},
        {"firmware, colour and positional in one print",
         {{0, 0xFF0000, "PLA"}, {1, 0x00FF00, "PLA"}, {2, 0x0000FF, "PETG"}},
         {{0, 0, 0xFF0000, "PLA", false, 0},
          {1, 0, 0x00FF00, "PLA", false, -1},
          {2, 0, 0xFFFF00, "ABS", false, -1}},
         {{0, R::FIRMWARE_MAPPING}, {1, R::COLOR_MATCH}, {2, std::nullopt, true}}},
        {"an unknown tool material flags nothing",
         {{0, 0xFF0000, ""}},
         {{0, 0, 0xFF0000, "ASA", false, -1}},
         {{0, std::nullopt, false}}},
        {"an unknown lane material flags nothing",
         {{0, 0xFFFFFF, "PETG"}},
         {{0, 0, 0xFFFFFF, "", false, -1}},
         {{0, std::nullopt, false}}},
        {"the lane's backend is reported",
         {{0, 0xFF0000, "PLA"}},
         {{0, 2, 0xFF0000, "PLA", false, -1}},
         {{0, std::nullopt, std::nullopt, 2}}},
        {"two backends' slot 0: both tools take the first",
         {{0, 0xFF0000, "PLA"}, {1, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, -1}, {0, 1, 0xFF0000, "PLA", false, -1}},
         {{0, std::nullopt, std::nullopt, 0}, {0, std::nullopt, std::nullopt, 0}}},
        {"a firmware mapping names its own backend",
         {{0, 0xFF0000, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, -1}, {0, 1, 0x00FF00, "PLA", false, 0}},
         {{0, R::FIRMWARE_MAPPING, std::nullopt, 1}}},
        {"a colour match onto the wrong material",
         {{0, 0xFF0000, "PLA"}, {1, 0x0000FF, "PLA"}},
         {{0, 0, 0xFF0000, "PLA", false, -1}, {1, 0, 0x0000FF, "ASA", false, -1}},
         {{0, std::nullopt, false}, {1, std::nullopt, true}}},
        {"firmware onto the wrong material beside a clean colour match",
         {{0, 0xFF0000, "PLA"}, {1, 0x00FF00, "PETG"}},
         {{0, 0, 0xFF0000, "ASA", false, 0}, {1, 0, 0x00FF00, "PETG", false, -1}},
         {{0, R::FIRMWARE_MAPPING, true}, {1, R::COLOR_MATCH, false}}},
        // ASA sits in ABS's compatibility group.
        {"per-tool mismatches across firmware mappings",
         {{0, 0xFF0000, "ABS"}, {1, 0x00FF00, "ABS"}, {2, 0x0000FF, "ABS"}},
         {{0, 0, 0xFF0000, "PLA", false, 0},
          {1, 0, 0x00FF00, "ASA", false, 1},
          {2, 0, 0x0000FF, "PETG", false, 2}},
         {{0, std::nullopt, true}, {1, std::nullopt, false}, {2, std::nullopt, true}}},
        // With lanes of one material loaded, matching a stand-in colour is a
        // coin toss, so an unknown colour takes the positional lane (0) and not
        // the exact grey (1).
        {"an unknown colour never takes a colour match",
         {{0, 0x808080, "ASA", /*color_known=*/false}},
         {{0, 0, 0x111111, "ASA", false, -1}, {1, 0, 0x808080, "ASA", false, -1}},
         {{0}}},
        {"a known colour takes the colour match",
         {{0, 0x808080, "ASA"}},
         {{0, 0, 0x111111, "ASA", false, -1}, {1, 0, 0x808080, "ASA", false, -1}},
         {{1, R::COLOR_MATCH}}},
        {"a firmware mapping wins for an unknown colour",
         {{0, 0x808080, "ASA", /*color_known=*/false}},
         {{0, 0, 0x111111, "ASA", false, -1}, {1, 0, 0x222222, "ASA", false, 0}},
         {{1, R::FIRMWARE_MAPPING}}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto result = FilamentMapper::compute_defaults(row.tools, row.slots);
        REQUIRE(result.size() == row.want.size());
        for (size_t i = 0; i < result.size(); ++i) {
            INFO("tool " << i);
            const auto& got = result[i];
            const auto& want = row.want[i];
            CHECK(got.tool_index == row.tools[i].tool_index);
            CHECK(got.mapped_slot == want.slot);
            CHECK(got.is_auto == (want.slot < 0));
            if (want.reason)
                CHECK(got.reason == *want.reason);
            if (want.mismatch)
                CHECK(got.material_mismatch == *want.mismatch);
            if (want.backend >= 0)
                CHECK(got.mapped_backend == want.backend);
        }
    }
}

// A seed is positional: each tool keeps its own head, as the backend's routing numbers heads. So
// the rows vary tool sparsity and tool numbers above 3, where list position, tool index and
// default head differ. A positional seed must filter to an empty remap.
TEST_CASE("FilamentMapper use_current_assignments seeds each tool on its own head",
          "[filament_mapper][current_assignments][matrix][routing]") {
    struct Case {
        const char* name;
        std::vector<int> tools;  // tool indices the file uses
        int lane_count;          // lanes the AMS or toolchanger reports
        std::vector<int> expect; // mapped_slot per tool, -1 = AUTO
        helix::FirmwareRouting routing;
    };

    const auto lane_per_tool = helix::FirmwareRouting::identity();
    const auto four_head = helix::FirmwareRouting::fixed_heads(4, 0);

    const std::vector<Case> cases = {
        {"dense tools", {0, 1, 2}, 4, {0, 1, 2}, lane_per_tool},
        {"sparse skipping T1", {0, 2}, 4, {0, 2}, lane_per_tool},
        {"sparse skipping T1 and T2", {0, 3}, 4, {0, 3}, lane_per_tool},
        {"lane-per-tool, sparse high tool", {0, 5}, 8, {0, 5}, lane_per_tool},
        {"lane-per-tool, all eight lanes",
         {0, 1, 2, 3, 4, 5, 6, 7},
         8,
         {0, 1, 2, 3, 4, 5, 6, 7},
         lane_per_tool},
        {"four-head: extended tool falls to head 0", {5}, 4, {0}, four_head},
        {"four-head: T5 among eight lanes", {0, 5}, 8, {0, 0}, four_head},
        {"four-head: tools 0-3 are their own heads", {0, 2}, 4, {0, 2}, four_head},
        {"tool beyond the lane count", {0, 1, 2}, 2, {0, 1, -1}, lane_per_tool},
    };

    for (const auto& c : cases) {
        CAPTURE(c.name);
        std::vector<GcodeToolInfo> tools;
        for (int t : c.tools) {
            tools.push_back({t, 0xFF0000, "PLA"});
        }
        std::vector<AvailableSlot> slots;
        for (int i = 0; i < c.lane_count; ++i) {
            slots.push_back({i, 0, 0x111111u * static_cast<uint32_t>(i + 1), "PLA", false, -1});
        }

        auto mappings = FilamentMapper::use_current_assignments(tools, slots, c.routing);
        REQUIRE(mappings.size() == c.tools.size());
        for (size_t i = 0; i < c.tools.size(); ++i) {
            CAPTURE(c.tools[i]);
            CHECK(mappings[i].tool_index == c.tools[i]);
            CHECK(mappings[i].mapped_slot == c.expect[i]);
            CHECK(mappings[i].is_auto == (c.expect[i] < 0));
            if (c.expect[i] < 0)
                CHECK(mappings[i].reason == ToolMapping::MatchReason::AUTO);
            else
                CHECK(mappings[i].mapped_backend == 0);
        }
        CHECK(FilamentMapper::identity_filtered_remap(mappings, c.routing).empty());
    }

    // The wrong material is flagged, and an empty lane is still the tool's own.
    const auto seeded = FilamentMapper::use_current_assignments(
        {{0, 0xFF0000, "PLA"}, {1, 0x00FF00, "PETG"}},
        {{0, 0, 0xFF0000, "PETG", false, 0}, {1, 0, 0x000000, "", true, -1}});
    REQUIRE(seeded.size() == 2);
    CHECK(seeded[0].material_mismatch);
    CHECK(seeded[1].mapped_slot == 1);
    CHECK_FALSE(seeded[1].is_auto);

    // A hand-placed T5 on lane 5 is a real remap where T5 defaults to head 0.
    std::vector<ToolMapping> hand(2);
    hand[0].tool_index = 0;
    hand[0].mapped_slot = 0;
    hand[1].tool_index = 5;
    hand[1].mapped_slot = 5;
    CHECK(FilamentMapper::identity_filtered_remap(hand, four_head) == std::map<int, int>{{5, 5}});
}

TEST_CASE("identity_filtered_remap sends only the primary backend's slots",
          "[filament_mapper][remap][multi_backend]") {
    // The remap goes out against backend 0's routing, where slot 2 is backend 0's
    // own lane 3. A pick of backend 1's slot 2 names a different lane.
    std::vector<ToolMapping> m(3);
    m[0].tool_index = 0;
    m[0].mapped_slot = 1;
    m[0].mapped_backend = 0;
    m[1].tool_index = 1;
    m[1].mapped_slot = 2;
    m[1].mapped_backend = 1;
    m[2].tool_index = 2;
    m[2].mapped_slot = 3;
    m[2].mapped_backend = -1; // primary
    const std::map<int, int> expected = {{0, 1}, {2, 3}};
    CHECK(FilamentMapper::identity_filtered_remap(m, helix::FirmwareRouting::identity()) ==
          expected);
}

TEST_CASE("find_unresolved_tools names the tools that are auto with reason AUTO",
          "[filament_mapper]") {
    using R = ToolMapping::MatchReason;
    const std::vector<ToolMapping> mappings = {
        {0, -1, -1, false, true, R::AUTO},      {1, 1, 0, false, false, R::COLOR_MATCH},
        {2, -1, -1, false, true, R::AUTO},      {3, 3, 0, false, false, R::FIRMWARE_MAPPING},
        {4, 0, 0, false, true, R::COLOR_MATCH},
    };
    CHECK(FilamentMapper::find_unresolved_tools(mappings) == std::vector<int>{0, 2});
    CHECK(FilamentMapper::find_unresolved_tools({}).empty());
}

TEST_CASE("FilamentMapper format_slot_label", "[filament_mapper]") {
    struct Row {
        const char* unit; ///< empty for a single-unit backend
        int slot, local;
        const char* material;
        bool empty;
        const char* label;
    };
    const Row rows[] = {
        {"", 2, 2, "PLA", false, "Slot 3: PLA"},
        {"", 0, 0, "", false, "Slot 1"},
        {"", 1, 1, "", true, "Slot 2: Empty"},
        {"Turtle 1", 4, 0, "PETG", false, "Turtle 1 \xc2\xb7 Slot 1: PETG"},
        {"Turtle 2", 7, 3, "", false, "Turtle 2 \xc2\xb7 Slot 4"},
        {"Turtle 3", 9, 1, "", true, "Turtle 3 \xc2\xb7 Slot 2: Empty"},
    };
    for (const auto& row : rows) {
        INFO(row.label);
        AvailableSlot slot{row.slot, 0, 0, row.material, row.empty, -1};
        slot.local_slot_index = row.local;
        slot.unit_display_name = row.unit;
        CHECK(FilamentMapper::format_slot_label(slot) == row.label);
    }
}

TEST_CASE("classify_mismatches warns only on a real difference",
          "[filament][mapping][mapper][colour_mismatch]") {
    struct Row {
        const char* name;
        uint32_t tool_rgb; ///< against a red lane
        bool color_known;
        const char* tool_material;
        const char* lane_material;
        bool lane_empty;
        bool color, material;
    };
    const Row rows[] = {
        {"within tolerance", 0xFE0101, true, "PLA", "PLA", false, false, false},
        {"different color", 0x0000FF, true, "PLA", "PLA", false, true, false},
        {"color not stated", 0x0000FF, false, "PLA", "PLA", false, false, false},
        {"empty lane", 0x0000FF, true, "PLA", "PLA", true, false, false},
        {"different material", 0xFF0000, true, "PETG", "PLA", false, false, true},
        {"compatible material", 0xFF0000, true, "PLA+", "PLA", false, false, false},
        {"lane names none", 0xFF0000, true, "PETG", "", false, false, false},
        {"file names none", 0xFF0000, true, "", "PLA", false, false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const AvailableSlot lane{0, 0, 0xFF0000, row.lane_material, row.lane_empty, -1};
        const GcodeToolInfo tool{0, row.tool_rgb, row.tool_material, row.color_known};
        const auto flags = FilamentMapper::classify_mismatches(tool, lane);
        CHECK(flags.color_mismatch == row.color);
        CHECK(flags.material_mismatch == row.material);
    }
}

TEST_CASE("colour mismatch reaches the mapping on every seeding path",
          "[filament][mapping][mapper][colour_mismatch]") {
    const std::vector<AvailableSlot> red_green = {{0, 0, 0xFF0000, "PLA", false, -1},
                                                  {1, 0, 0x00FF00, "PLA", false, -1}};
    const std::vector<AvailableSlot> routed_to_green = {{0, 0, 0xFF0000, "PLA", false, -1},
                                                        {1, 0, 0x00FF00, "PLA", false, 0}};
    const std::vector<AvailableSlot> routed_to_empty = {{0, 0, 0xFF0000, "", true, 0}};
    struct Row {
        const char* name;
        std::vector<AvailableSlot> slots;
        GcodeToolInfo tool;
        bool current; ///< use_current_assignments, else compute_defaults
        int slot;
        bool warns;
    };
    const Row rows[] = {
        {"firmware mapping", routed_to_green, {0, 0xFF0000, "PLA"}, false, 1, true},
        {"color match", red_green, {0, 0x00FF00, "PLA"}, false, 1, false},
        {"positional fallback", red_green, {0, 0x0000FF, "PLA"}, false, 0, true},
        {"last-resort unclaimed lane", red_green, {3, 0x0000FF, "PLA"}, false, 0, true},
        {"current assignments", red_green, {0, 0x00FF00, "PLA"}, true, 0, true},
        {"no lanes: unresolved", {}, {0, 0x0000FF, "PLA"}, false, -1, false},
        // The empty lane's reported color is stale, and its own marker already warns.
        {"empty lane", routed_to_empty, {0, 0x0000FF, "PLA"}, true, 0, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto result = row.current
                                ? FilamentMapper::use_current_assignments({row.tool}, row.slots)
                                : FilamentMapper::compute_defaults({row.tool}, row.slots);
        REQUIRE(result.size() == 1);
        CHECK(result[0].mapped_slot == row.slot);
        CHECK(result[0].is_auto == (row.slot < 0));
        CHECK(result[0].color_mismatch == row.warns);
    }
}

namespace {
GcodeToolInfo tool(int idx, uint32_t rgb) {
    GcodeToolInfo t;
    t.tool_index = idx;
    t.color_rgb = rgb;
    return t;
}
AvailableSlot slot(int slot_idx, int backend, uint32_t rgb) {
    AvailableSlot s;
    s.slot_index = slot_idx;
    s.backend_index = backend;
    s.color_rgb = rgb;
    s.is_empty = false;
    return s;
}
ToolMapping mapped(int tool_idx, int slot_idx, int backend) {
    ToolMapping m;
    m.tool_index = tool_idx;
    m.mapped_slot = slot_idx;
    m.mapped_backend = backend;
    m.is_auto = false;
    return m;
}
ToolMapping unresolved(int tool_idx) {
    ToolMapping m;
    m.tool_index = tool_idx;
    m.mapped_slot = -1;
    m.mapped_backend = -1;
    m.is_auto = true;
    return m;
}
} // namespace

TEST_CASE("resolve_display_colors shows a mapped tool's lane colour, else the slicer's",
          "[filament]") {
    const std::vector<GcodeToolInfo> tools = {tool(0, 0xFFFF00)}; // slicer yellow
    struct Row {
        const char* name;
        ToolMapping mapping;
        std::vector<AvailableSlot> slots;
        uint32_t want;
    };
    const Row rows[] = {
        {"mapped to a loaded blue lane", mapped(0, 3, 0), {slot(3, 0, 0x0000FF)}, 0x0000FF},
        {"the same lane reloaded green", mapped(0, 3, 0), {slot(3, 0, 0x00FF00)}, 0x00FF00},
        {"unmapped", unresolved(0), {slot(3, 0, 0x0000FF)}, 0xFFFF00},
        {"another lane recoloured",
         mapped(0, 2, 0),
         {slot(0, 0, 0x123456), slot(2, 0, 0x00FF00)},
         0x00FF00},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto colors = FilamentMapper::resolve_display_colors(tools, {row.mapping}, row.slots);
        REQUIRE(colors.size() == 1);
        CHECK(colors[0] == row.want);
    }
}

// Automatic mapping ignores the firmware's table for a color match. A tool of unstated color
// gives the matcher nothing, so it stays where the printer routes it, as a FIRMWARE_MAPPING that
// print start does not send.
TEST_CASE("effective_mappings picks the lane by the toggle, the color and the routing",
          "[filament_mapper][effective][routing]") {
    const std::vector<AvailableSlot> red_green = {{0, 0, 0xFF0000, "PLA", false, 0},
                                                  {1, 0, 0x00FF00, "PLA", false, -1}};
    const std::vector<AvailableSlot> four = {{0, 0, 0xFF0000, "PLA", false, 0},
                                             {1, 0, 0x00FF00, "PLA", false, 3},
                                             {2, 0, 0x0000FF, "PLA", false, 2},
                                             {3, 0, 0xFFFF00, "PLA", false, 1}};
    const GcodeToolInfo green{0, 0x00FF00, "PLA"};
    const GcodeToolInfo unstated{1, 0x808080, "PLA", /*color_known=*/false};
    struct Row {
        const char* name;
        GcodeToolInfo tool;
        std::vector<AvailableSlot> slots;
        bool auto_map;
        std::vector<int> head_for_tool; ///< empty: identity
        int slot;
    };
    const Row rows[] = {
        {"automatic: the color match", green, red_green, true, {}, 1},
        {"manual: the first lane", green, red_green, false, {}, 0},
        {"unstated color: the routed lane", unstated, four, true, {0, 3, 2, 1}, 3},
        {"unstated color, unrouted: a free lane", unstated, four, true, {0, -1, 2, 3}, 0},
        {"unstated color, identity: its own lane", unstated, four, true, {}, 1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        FirmwareRouting routing;
        routing.head_for_tool = row.head_for_tool;
        const auto mappings =
            FilamentMapper::effective_mappings({row.tool}, row.slots, row.auto_map, routing);
        REQUIRE(mappings.size() == 1);
        CHECK(mappings[0].mapped_slot == row.slot);
        if (row.head_for_tool == std::vector<int>{0, 3, 2, 1})
            CHECK(mappings[0].reason == ToolMapping::MatchReason::FIRMWARE_MAPPING);
    }
}

TEST_CASE("apply_picks lays only the user's picks over the current mappings",
          "[filament_mapper][routing]") {
    // The remap modal returns the mappings as they stood when it opened. Only
    // the rows the user changed are news; the rest may have followed the
    // printer since, and the snapshot must not drag them back.
    std::vector<ToolMapping> current(2);
    current[0].tool_index = 0;
    current[0].mapped_slot = 3; // followed the printer while the modal was open
    current[1].tool_index = 1;
    current[1].mapped_slot = 1;

    std::vector<ToolMapping> from_modal(2);
    from_modal[0].tool_index = 0;
    from_modal[0].mapped_slot = 0; // the stale snapshot
    from_modal[1].tool_index = 1;
    from_modal[1].mapped_slot = 2;
    from_modal[1].user_picked = true;

    FilamentMapper::apply_picks(current, from_modal);
    CHECK(current[0].mapped_slot == 3);
    CHECK_FALSE(current[0].user_picked);
    CHECK(current[1].mapped_slot == 2);
    CHECK(current[1].user_picked);
}

// The G-code viewer indexes its colour overrides by tool number, so a print
// using T0 and T2 gets a three-entry vector with T1 neutral. Most printers have
// no filament system: their tools keep the slicer's colour, and the 0x808080
// placeholder appears only where the slicer gave none.
TEST_CASE("effective_tool_colors lays each tool's colour at its tool number",
          "[filament_mapper][effective]") {
    struct Row {
        const char* name;
        std::vector<GcodeToolInfo> tools;
        std::vector<AvailableSlot> slots;
        bool auto_map;
        std::vector<uint32_t> want;
    };
    const Row rows[] = {
        {"no tools", {}, {{0, 0, 0xAA0000, "PLA", false, -1}}, true, {}},
        {"T0 and T2 matched to lanes",
         {{0, 0xAA0000, "PLA"}, {2, 0x0000BB, "PLA"}},
         {{0, 0, 0xAA0000, "PLA", false, -1},
          {1, 0, 0x123456, "PLA", false, -1},
          {2, 0, 0x0000BB, "PLA", false, -1}},
         true,
         {0xAA0000, 0x808080, 0x0000BB}},
        {"no lanes: the slicer colour", {{0, 0x00A899, ""}}, {}, false, {0x00A899}},
        {"no lanes and the slicer's default", {{0, 0x808080, ""}}, {}, false, {0x808080}},
        {"no lanes, T0 and T2",
         {{0, 0xED1C24, ""}, {2, 0x00C502, ""}},
         {},
         false,
         {0xED1C24, 0x808080, 0x00C502}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(FilamentMapper::effective_tool_colors(row.tools, row.slots, row.auto_map) ==
              row.want);
    }
}

// routed_tool_colors() overrides the preview's slicer palette, and empty leaves the palette. A
// table nobody chose that sends several tools to one head says nothing per tool, so it stands
// aside; a deliberate share is the answer. Equal colors on distinct heads are a true answer.
TEST_CASE("routed_tool_colors answers only when the routing says something",
          "[filament_mapper][routing][1422]") {
    const std::vector<AvailableSlot> one_loaded = {{0, 0, 0xA03CF7, "PLA", false, -1}};
    const std::vector<AvailableSlot> empty_lane = {{0, 0, 0xA03CF7, "PLA", true, -1}};
    const std::vector<AvailableSlot> two_white = {{0, 0, 0xFFFFFF, "PLA", false, -1},
                                                  {1, 0, 0xFFFFFF, "PLA", false, -1}};
    const std::vector<AvailableSlot> four = {{0, 0, 0x080A0D, "PLA", false, -1},
                                             {1, 0, 0xE2DEDB, "PLA", false, -1},
                                             {2, 0, 0xE72F1D, "PLA", false, -1},
                                             {3, 0, 0xF4C032, "PLA", false, -1}};
    struct Row {
        const char* name;
        std::vector<int> routing;
        std::vector<AvailableSlot> slots;
        helix::printer::ToolMappingOrigin origin;
        std::vector<uint32_t> colors;
    };
    const Row rows[] = {
        {"all on one head", {0, 0, 0, 0}, one_loaded, Unvouched, {}},
        {"one tool", {0}, one_loaded, Unvouched, {0xA03CF7}},
        {"one head among unrouted", {-1, 0, -1, 0}, one_loaded, Unvouched, {}},
        {"same spools on two heads", {0, 1}, two_white, Unvouched, {0xFFFFFF, 0xFFFFFF}},
        {"four heads", {0, 1, 2, 3}, four, Unvouched, {0x080A0D, 0xE2DEDB, 0xE72F1D, 0xF4C032}},
        {"one tool unrouted",
         {0, -1, 1, 2},
         four,
         Unvouched,
         {0x080A0D, 0x808080, 0xE2DEDB, 0xE72F1D}},
        {"deliberate share",
         {0, 0, 0, 0},
         one_loaded,
         Deliberate,
         {0xA03CF7, 0xA03CF7, 0xA03CF7, 0xA03CF7}},
        {"deliberate share among unrouted",
         {-1, 0, -1, 0},
         one_loaded,
         Deliberate,
         {0x808080, 0xA03CF7, 0x808080, 0xA03CF7}},
        {"deliberate, empty lane", {0, 0}, empty_lane, Deliberate, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(FilamentMapper::routed_tool_colors(row.routing, row.slots, row.origin) == row.colors);
    }
}

TEST_CASE("mapped_lane_display_number names the mapped lane within its unit",
          "[filament_mapper][lane_number]") {
    const auto lane = [](int slot, int backend, int local, bool empty = false, int unit = 0) {
        AvailableSlot s{slot, backend, 0xFF0000, "PLA", empty, -1};
        s.local_slot_index = local;
        s.unit_index = unit;
        return s;
    };
    const auto to = [](int slot, int backend, bool is_auto = false) {
        ToolMapping m;
        m.mapped_slot = slot;
        m.mapped_backend = backend;
        m.is_auto = is_auto;
        return m;
    };
    struct Row {
        const char* name;
        std::vector<AvailableSlot> slots;
        ToolMapping mapping;
        int want;
    };
    const Row rows[] = {
        // 1-based, as format_slot_label and the slot badges show it. Two lanes
        // of one colour are told apart only by this number.
        {"the second of two same-colour lanes", {lane(0, 0, 0), lane(1, 0, 1)}, to(1, 0), 2},
        {"the first of two same-colour lanes", {lane(0, 0, 0), lane(1, 0, 1)}, to(0, 0), 1},
        // The second unit's first bay is its slot 1, not slot 5.
        {"a lane of the second unit", {lane(4, 0, 0, false, 1)}, to(4, 0), 1},
        // Slot indices repeat across backends.
        {"slot 0 of the second backend", {lane(0, 0, 0), lane(0, 1, 3)}, to(0, 1), 4},
        // An empty lane is the one the user must go and load.
        {"an empty lane", {lane(0, 0, 2, true)}, to(0, 0), 3},
        // Auto is the firmware choosing at print time.
        {"an auto tool", {lane(0, 0, 0)}, to(0, 0, true), -1},
        {"an unmapped tool", {lane(0, 0, 0)}, to(-1, -1), -1},
        // A lane unplugged since the mapping was made.
        {"a lane no longer listed", {lane(0, 0, 0)}, to(7, 0), -1},
        {"no lanes at all", {}, to(7, 0), -1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(FilamentMapper::mapped_lane_display_number(row.mapping, row.slots) == row.want);
    }
}

// The free-lane fallback is a guess, labeled as one (#1862). Refused, the tool stays on its
// routed lane even when that lane is claimed or empty, so preflight sees what it will print from.
TEST_CASE("compute_defaults makes a free-lane guess only when allowed",
          "[filament_mapper][compute][fallback]") {
    using R = ToolMapping::MatchReason;
    // T1 (red) color-matches lane 0, T0's routed lane, and is seeded first; T0 states no color.
    const std::vector<GcodeToolInfo> claimed = {{1, 0xFF0000, "PLA"},
                                                {0, 0x808080, "PLA", /*color_known=*/false}};
    const std::vector<AvailableSlot> red_green = {{0, 0, 0xFF0000, "PLA", false, -1},
                                                  {1, 0, 0x00FF00, "PLA", false, -1}};
    const std::vector<AvailableSlot> routed_empty = {{0, 0, 0xFF0000, "PLA", true, -1},
                                                     {1, 0, 0x00FF00, "PLA", false, -1}};
    struct Want {
        int tool, slot;
        R reason;
    };
    struct Row {
        const char* name;
        std::vector<GcodeToolInfo> tools;
        std::vector<AvailableSlot> slots;
        FreeLaneGuess guess;
        std::vector<Want> want;
    };
    constexpr auto kAllowed = FreeLaneGuess::Allowed;
    constexpr auto kRefused = FreeLaneGuess::Refused;
    const Row rows[] = {
        {"claimed route, allowed",
         claimed,
         red_green,
         kAllowed,
         {{1, 0, R::COLOR_MATCH}, {0, 1, R::FREE_LANE_FALLBACK}}},
        {"claimed route, refused",
         claimed,
         red_green,
         kRefused,
         {{1, 0, R::COLOR_MATCH}, {0, 0, R::FIRMWARE_MAPPING}}},
        {"empty route, allowed",
         {{0, 0x0000FF, "PLA"}},
         routed_empty,
         kAllowed,
         {{0, 1, R::FREE_LANE_FALLBACK}}},
        {"empty route, refused",
         {{0, 0x0000FF, "PLA"}},
         routed_empty,
         kRefused,
         {{0, 0, R::FIRMWARE_MAPPING}}},
        {"no routed lane, refused",
         {{3, 0x0000FF, "PLA"}},
         red_green,
         kRefused,
         {{3, -1, R::AUTO}}},
        {"color match, refused",
         {{0, 0x00FF00, "PLA"}},
         red_green,
         kRefused,
         {{0, 1, R::COLOR_MATCH}}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto result = FilamentMapper::compute_defaults(row.tools, row.slots, {}, row.guess);
        REQUIRE(result.size() == row.want.size());
        for (size_t i = 0; i < result.size(); ++i) {
            INFO("entry " << i);
            CHECK(result[i].tool_index == row.want[i].tool);
            CHECK(result[i].mapped_slot == row.want[i].slot);
            CHECK(result[i].reason == row.want[i].reason);
            CHECK(result[i].is_auto == (row.want[i].slot < 0));
        }
    }
}

TEST_CASE("pick_slot: a picked lane is marked user_picked and re-classified",
          "[filament_mapper][pick_slot]") {
    const GcodeToolInfo tool{0, 0xFF0000, "PLA"};
    const std::vector<AvailableSlot> slots = {
        {0, 0, 0xFF0000, "PLA", false, -1},
        {1, 0, 0xFF0000, "PETG", false, -1},
    };
    ToolMapping m;
    m.tool_index = 0;

    FilamentMapper::pick_slot(m, tool, slots, 1, 0, false);
    CHECK(m.user_picked);
    CHECK(m.mapped_slot == 1);
    CHECK(m.mapped_backend == 0);
    CHECK_FALSE(m.is_auto);
    CHECK(m.material_mismatch);

    FilamentMapper::pick_slot(m, tool, slots, 0, 0, false);
    CHECK_FALSE(m.material_mismatch);
}

TEST_CASE("pick_slot: Auto, or a lane no longer present, leaves no warnings",
          "[filament_mapper][pick_slot]") {
    const GcodeToolInfo tool{0, 0xFF0000, "PLA"};
    const std::vector<AvailableSlot> slots = {
        {0, 0, 0x0000FF, "PETG", false, -1},
    };

    ToolMapping a;
    a.material_mismatch = true;
    a.color_mismatch = true;
    a.reason = ToolMapping::MatchReason::COLOR_MATCH;
    FilamentMapper::pick_slot(a, tool, slots, -1, -1, true);
    CHECK(a.is_auto);
    CHECK(a.user_picked);
    CHECK(a.reason == ToolMapping::MatchReason::AUTO);
    CHECK_FALSE(a.material_mismatch);
    CHECK_FALSE(a.color_mismatch);

    ToolMapping gone;
    gone.material_mismatch = true;
    gone.color_mismatch = true;
    FilamentMapper::pick_slot(gone, tool, slots, 7, 0, false);
    CHECK(gone.user_picked);
    CHECK(gone.mapped_slot == 7);
    CHECK_FALSE(gone.material_mismatch);
    CHECK_FALSE(gone.color_mismatch);
}

// The external spool as a pick (#2295)

namespace {

AvailableSlot external_spool(uint32_t rgb, const std::string& material, bool empty = false) {
    AvailableSlot s{helix::ui::kExternalSpoolSlot, 0, rgb, material, empty, -1};
    s.unit_index = -1;
    return s;
}

AvailableSlot lane(int index, uint32_t rgb, const std::string& material) {
    AvailableSlot s{index, 0, rgb, material, false, -1};
    s.local_slot_index = index;
    return s;
}

ToolMapping picked(int tool, int slot) {
    ToolMapping m;
    m.tool_index = tool;
    m.mapped_slot = slot;
    m.mapped_backend = 0;
    m.user_picked = true;
    return m;
}

} // namespace

TEST_CASE("the external spool names a source but not a lane", "[filament_mapper][2295]") {
    CHECK(slot_names_source(0));
    CHECK(slot_names_source(helix::ui::kExternalSpoolSlot));
    CHECK_FALSE(slot_names_source(-1));
    CHECK_FALSE(slot_names_source(-3));
    const ToolMapping m = picked(0, helix::ui::kExternalSpoolSlot);
    CHECK(m.names_source());
    CHECK_FALSE(m.names_lane());
}

TEST_CASE("a pick of the external spool resolves, shows and is sent", "[filament_mapper][2295]") {
    const std::vector<AvailableSlot> slots = {lane(0, 0xFF0000, "PLA"), lane(1, 0x00FF00, "PLA"),
                                              external_spool(0x0000FF, "PETG")};
    const std::vector<ToolMapping> mappings = {picked(0, 0),
                                               picked(1, helix::ui::kExternalSpoolSlot)};

    const AvailableSlot* resolved = FilamentMapper::resolve_mapped_slot(mappings[1], slots);
    REQUIRE(resolved != nullptr);
    CHECK(resolved->is_external_spool());
    // The chip prints no lane number for it.
    CHECK(FilamentMapper::mapped_lane_display_number(mappings[1], slots) == -1);
    CHECK(FilamentMapper::slot_name(*resolved) == "External Spool");

    // The file asks for another blue: the colour shown is the spool's.
    const std::vector<GcodeToolInfo> tools = {{0, 0xFF0000, "PLA"}, {1, 0x123456, "PETG"}};
    const auto colors = FilamentMapper::resolve_display_colors(tools, mappings, slots);
    REQUIRE(colors.size() == 2);
    CHECK(colors[1] == 0x0000FF);

    const auto remap =
        FilamentMapper::identity_filtered_remap(mappings, FirmwareRouting::identity());
    CHECK(remap == std::map<int, int>{{1, helix::ui::kExternalSpoolSlot}});
}

TEST_CASE("a seed never puts a tool on the external spool", "[filament_mapper][2295]") {
    // The external spool is the only exact colour, and the only free filament.
    const std::vector<AvailableSlot> slots = {lane(0, 0xFF0000, "PLA"),
                                              external_spool(0x0000FF, "PLA")};
    const std::vector<GcodeToolInfo> tools = {{0, 0xFF0000, "PLA"}, {1, 0x0000FF, "PLA"}};
    const auto mappings = FilamentMapper::compute_defaults(
        tools, slots, FirmwareRouting::identity(), FreeLaneGuess::Allowed);
    REQUIRE(mappings.size() == 2);
    for (const auto& m : mappings) {
        CHECK(m.mapped_slot != helix::ui::kExternalSpoolSlot);
    }
    CHECK(FilamentMapper::find_closest_color_slot(0x0000FF, "PLA", slots).first !=
          helix::ui::kExternalSpoolSlot);
}
