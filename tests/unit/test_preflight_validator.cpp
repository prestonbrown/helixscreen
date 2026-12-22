// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_mapper.h"
#include "preflight_validator.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AvailableSlot;
using helix::GcodeToolInfo;
using helix::PreflightValidator;
using helix::ToolMapping;
using Severity = helix::ToolCheck::Severity;

namespace {

constexpr uint32_t kRed = 0xED1C24;
constexpr uint32_t kCyan = 0x00C1AE;

AvailableSlot loaded(int index, uint32_t color, const char* material) {
    return {index, 0, color, material, false, -1, 0, 0, ""};
}
AvailableSlot empty(int index) {
    return {index, 0, 0x000000, "", true, -1, 0, 0, ""};
}
/// A seated slot the printer will not print from until its material is set.
AvailableSlot material_required_slot(int index, uint32_t color) {
    AvailableSlot s{index, 0, color, "", false, -1, 0, 0, ""};
    s.material_required = true;
    return s;
}
ToolMapping maps(int tool, int slot) {
    return {tool, slot, 0, false, false, ToolMapping::MatchReason::AUTO};
}

struct Verdict {
    int slot;                         ///< mapped slot, -1 for none
    std::optional<Severity> severity; ///< nullopt: anything that does not block
};

} // namespace

TEST_CASE("preflight judges each tool against the slot it is mapped to", "[preflight_validator]") {
    struct Row {
        const char* name;
        std::vector<GcodeToolInfo> tools;
        std::vector<AvailableSlot> slots;
        std::vector<ToolMapping> mapping;
        bool bypass;
        bool material_needed;
        std::vector<Verdict> checks;
        bool blocks;
        bool advises;
    };
    const Row rows[] = {
        {"exact match",
         {{0, kRed, "PLA"}},
         {loaded(0, kRed, "PLA")},
         {maps(0, 0)},
         false,
         false,
         {{0, Severity::Ok}},
         false,
         false},
        {"material mismatch is advisory",
         {{0, kRed, "PLA"}},
         {loaded(0, kRed, "PETG")},
         {maps(0, 0)},
         false,
         false,
         {{0, Severity::MaterialMismatch}},
         false,
         true},
        {"color mismatch is display only",
         {{0, kCyan, "PLA"}},
         {loaded(0, 0x2233FF, "PLA")},
         {maps(0, 0)},
         false,
         false,
         {{0, Severity::ColorMismatch}},
         false,
         false},
        {"a required slot is empty",
         {{0, kRed, "PLA"}, {2, kCyan, "PLA"}},
         {loaded(0, kRed, "PLA"), empty(1), loaded(2, kCyan, "PLA")},
         {maps(0, 0), maps(2, 1)},
         false,
         false,
         {{0, Severity::Ok}, {1, Severity::EmptySlot}},
         true,
         false},
        // Snapmaker U1: an unused head may sit empty.
        {"an unused head is empty",
         {{0, kRed, "PLA"}, {2, kCyan, "PLA"}},
         {loaded(0, kRed, "PLA"), empty(1), loaded(2, kCyan, "PLA")},
         {maps(0, 0), maps(2, 2)},
         false,
         false,
         {{0, Severity::Ok}, {2, Severity::Ok}},
         false,
         false},
        {"a tool with no mapping",
         {{3, 0xFFFFFF, "PLA"}},
         {loaded(0, 0xFFFFFF, "PLA")},
         {},
         false,
         false,
         {{-1, Severity::EmptySlot}},
         true,
         false},
        {"no tools", {}, {}, {}, false, false, {}, false, false},
        // Under bypass the filament comes from no slot (AFC deactivates toolchanges).
        {"bypass, tool unmapped",
         {{0, kRed, "PLA"}},
         {empty(0)},
         {},
         true,
         false,
         {},
         false,
         false},
        {"bypass, mismatched lane",
         {{0, kRed, "PLA"}},
         {loaded(1, kCyan, "PETG")},
         {maps(0, 1)},
         true,
         true,
         {},
         false,
         false},
        // Seated but unidentified: the print would heat, home and probe, then fail.
        {"no material identity",
         {{2, 0x1A1A1A, "ASA"}},
         {material_required_slot(2, 0xFFFFFF)},
         {maps(2, 2)},
         false,
         true,
         {{2, Severity::UnknownMaterial}},
         true,
         false},
        {"no identity, and nothing needs it",
         {{2, 0x1A1A1A, "ASA"}},
         {material_required_slot(2, 0xFFFFFF)},
         {maps(2, 2)},
         false,
         false,
         {{2, std::nullopt}},
         false,
         false},
        {"a backend that reports no material",
         {{0, kRed, "PLA"}},
         {loaded(0, kRed, "")},
         {maps(0, 0)},
         false,
         true,
         {{0, std::nullopt}},
         false,
         false},
        {"unidentified slot the job never uses",
         {{0, kRed, "PLA"}},
         {loaded(0, kRed, "PLA"), material_required_slot(2, 0xFFFFFF)},
         {maps(0, 0)},
         false,
         true,
         {{0, Severity::Ok}},
         false,
         false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto r = PreflightValidator::validate(row.tools, row.slots, row.mapping,
                                                    helix::FirmwareRouting::identity(), row.bypass,
                                                    row.material_needed);
        CHECK(r.has_block() == row.blocks);
        // An unreported material still draws the mismatch advisory.
        if (row.checks.empty() || row.checks[0].severity) {
            CHECK(r.has_advisory() == row.advises);
        }
        REQUIRE(r.checks.size() == row.checks.size());
        for (size_t i = 0; i < r.checks.size(); ++i) {
            const helix::ToolCheck& c = r.checks[i];
            CHECK(c.tool_index == row.tools[i].tool_index);
            CHECK(c.mapped_slot == row.checks[i].slot);
            if (!row.checks[i].severity) {
                CHECK(c.severity != Severity::UnknownMaterial);
                continue;
            }
            const Severity want = *row.checks[i].severity;
            CHECK(c.severity == want);
            CHECK(c.slot_present == (want != Severity::EmptySlot));
            if (want == Severity::ColorMismatch) {
                CHECK_FALSE(c.color_ok);
            }
            if (want == Severity::MaterialMismatch) {
                CHECK_FALSE(c.material_ok);
            }
        }
    }
}

// An empty slot list means no AMS hardware at all: filament presence is the
// runout sensor's job there.
TEST_CASE("no AMS system (empty slots) does not block", "[preflight_validator]") {
    const std::vector<GcodeToolInfo> tools = {{0, 0x2233FF, "PLA"}};
    const auto mapping = helix::FilamentMapper::compute_defaults(tools, {}); // slot -1 for T0
    const auto r = PreflightValidator::validate(tools, {}, mapping,
                                                helix::FirmwareRouting::identity(), false, false);
    CHECK_FALSE(r.has_block());
    CHECK_FALSE(r.has_advisory());
}

TEST_CASE("material_fix names the first unset slot the file gives a material",
          "[preflight_validator][material_fix]") {
    auto check = [](int tool, int slot, const char* material, Severity sev) {
        helix::ToolCheck c;
        c.tool_index = tool;
        c.mapped_slot = slot;
        c.intended_material = material;
        c.severity = sev;
        return c;
    };
    helix::PreflightResult r;
    CHECK_FALSE(r.material_fix().has_value());

    r.checks = {check(0, 0, "PLA", Severity::EmptySlot), check(1, 2, "", Severity::UnknownMaterial),
                check(2, 3, "PETG", Severity::UnknownMaterial),
                check(3, 1, "ASA", Severity::UnknownMaterial)};
    const auto fix = r.material_fix();
    REQUIRE(fix.has_value());
    CHECK(fix->tool_index == 2);
    CHECK(fix->slot == 3);
    CHECK(fix->material == "PETG");

    // A tool mapped to no slot has nowhere to write.
    r.checks = {check(0, -1, "PLA", Severity::UnknownMaterial)};
    CHECK_FALSE(r.material_fix().has_value());

    // A secondary backend's slot is not one the edit path can write.
    r.checks = {check(0, 2, "PLA", Severity::UnknownMaterial)};
    r.checks[0].mapped_backend = 1;
    CHECK_FALSE(r.material_fix().has_value());
}

TEST_CASE("an Auto mapping is judged against the lane its tool routes to",
          "[preflight_validator][preflight]") {
    std::vector<GcodeToolInfo> tools = {{1, 0xED1C24, "PLA"}};
    std::vector<AvailableSlot> slots = {
        {0, 0, 0xED1C24, "PLA", false, -1, 0, 0, ""},
        {1, 0, 0x000000, "", true, -1, 0, 0, ""},
    };
    ToolMapping automatic;
    automatic.tool_index = 1;
    automatic.is_auto = true;

    SECTION("routed to a loaded lane: prints") {
        helix::FirmwareRouting to_head_0;
        to_head_0.head_for_tool = {0, 0};
        auto r = PreflightValidator::validate(tools, slots, {automatic}, to_head_0, false, false);
        REQUIRE(r.checks.size() == 1);
        CHECK(r.checks[0].severity == Severity::Ok);
        CHECK(r.checks[0].mapped_slot == 0);
        CHECK_FALSE(r.has_block());
    }
    SECTION("routed to no lane: blocks") {
        helix::FirmwareRouting none;
        none.head_for_tool = {0, -1};
        auto r = PreflightValidator::validate(tools, slots, {automatic}, none, false, false);
        REQUIRE(r.checks.size() == 1);
        CHECK(r.checks[0].severity == Severity::EmptySlot);
        CHECK(r.has_block());
    }
    SECTION("routed to an empty lane: blocks") {
        auto r = PreflightValidator::validate(tools, slots, {automatic},
                                              helix::FirmwareRouting::identity(), false, false);
        CHECK(r.has_block());
    }
}

TEST_CASE("a tool picked onto the external spool is judged against that spool",
          "[preflight_validator][2295]") {
    std::vector<GcodeToolInfo> tools = {{0, 0xED1C24, "PLA"}};
    AvailableSlot ext{helix::ui::kExternalSpoolSlot, 0, 0xED1C24, "PLA", false, -1};
    std::vector<AvailableSlot> slots = {{0, 0, 0x000000, "", true, -1, 0, 0, ""}, ext};
    ToolMapping m{0,     helix::ui::kExternalSpoolSlot, 0, false,
                  false, ToolMapping::MatchReason::AUTO};
    auto r = PreflightValidator::validate(tools, slots, {m}, helix::FirmwareRouting::identity(),
                                          false, false);
    CHECK(r.checks[0].severity == Severity::Ok);

    slots[1].is_empty = true;
    r = PreflightValidator::validate(tools, slots, {m}, helix::FirmwareRouting::identity(), false,
                                     false);
    CHECK(r.checks[0].severity == Severity::EmptySlot);
}
