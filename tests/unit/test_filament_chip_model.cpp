// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "filament_chip_model.h"
#include "filament_motion.h"
#include "filament_path_geometry.h"
#include "settings_manager.h"
#include "test_helpers/zero_lane_numbering.h"

#include <cmath>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

AvailableSlot make_slot(int slot_index, uint32_t color, const std::string& material,
                        bool empty = false, int backend = 0, int unit = 0, int local = -1) {
    AvailableSlot s{slot_index, backend, color, material, empty, -1};
    s.unit_index = unit;
    s.local_slot_index = local < 0 ? slot_index : local;
    return s;
}

GcodeToolInfo make_tool(int index, uint32_t color, const std::string& material,
                        bool color_known = true) {
    return GcodeToolInfo{index, color, material, color_known};
}

ToolMapping mapped(int tool, int slot, int backend = 0) {
    ToolMapping m;
    m.tool_index = tool;
    m.mapped_slot = slot;
    m.mapped_backend = backend;
    return m;
}

} // namespace

TEST_CASE("chip and dropdown labels number the lane and name the unit", "[filament_chip]") {
    const std::string sep = helix::ui::kUnitSeparator;
    auto lane = [](int slot, int backend, int unit, int local, const char* unit_name = "") {
        auto s = make_slot(slot, 0, "PLA", false, backend, unit, local);
        s.unit_display_name = unit_name;
        return s;
    };
    const std::vector<AvailableSlot> one = {lane(0, 0, 0, 0), lane(1, 0, 0, 1), lane(2, 0, 0, 2)};
    const std::vector<AvailableSlot> units = {
        lane(0, 0, 0, 0, "Turtle 1"), lane(1, 0, 0, 1, "Turtle 1"), lane(4, 0, 1, 0, "Turtle 2")};
    // Two single-unit backends: no unit names, so the chip's unit number.
    const std::vector<AvailableSlot> backends = {lane(0, 0, 0, 0), lane(0, 1, 0, 0)};

    struct Row {
        const std::vector<AvailableSlot>* slots;
        size_t at;
        std::string chip, row;
    };
    const Row rows[] = {
        {&one, 2, "3", "Slot 3"},
        {&units, 1, "1" + sep + "2", "Turtle 1 " + sep + " Slot 2"},
        {&units, 2, "2" + sep + "1", "Turtle 2 " + sep + " Slot 1"},
        {&backends, 0, "1" + sep + "1", "1 " + sep + " Slot 1"},
        {&backends, 1, "2" + sep + "1", "2 " + sep + " Slot 1"},
    };
    for (const auto& r : rows) {
        INFO(r.row);
        CHECK(chip_slot_label((*r.slots)[r.at], *r.slots) == r.chip);
        CHECK(slot_row_label((*r.slots)[r.at], *r.slots) == r.row);
    }
    CHECK(chip_unit_number(backends[0], backends) == 1);
    CHECK(chip_unit_number(backends[1], backends) == 2);

    // Counting from zero renumbers the slot, not the unit.
    ScopedZeroLaneNumbering zero;
    CHECK(chip_slot_label(one[0], one) == "0");
    CHECK(chip_slot_label(units[2], units) == "2" + sep + "0");
}

TEST_CASE("rank_slots_for_tool: tiers keep input order and name the other tools",
          "[filament_chip]") {
    const std::vector<AvailableSlot> slots = {
        make_slot(0, 0xFF0000, "PLA", true), // empty
        make_slot(1, 0xFF0000, "PETG"),      // material differs
        make_slot(2, 0x0000FF, "PLA"),       // color differs
        make_slot(3, 0xFF0000, "PLA"),       // exact
        make_slot(4, 0x00FF00, "PLA"),       // color differs
        make_slot(5, 0xFE0000, "PLA"),       // exact
    };
    const auto t0 = make_tool(0, 0xFF0000, "PLA");
    const auto ranked = rank_slots_for_tool(
        t0, slots, {t0, make_tool(2, 0xFF0000, "PLA"), make_tool(3, 0xFF0000, "PLA")},
        {mapped(0, 3), mapped(2, 3), mapped(3, 5)});
    REQUIRE(ranked.size() == slots.size());

    std::vector<std::size_t> order;
    std::vector<SlotFit> fits;
    for (const auto& r : ranked) {
        order.push_back(r.slot_pos);
        fits.push_back(r.fit);
    }
    CHECK(order == std::vector<std::size_t>{3, 5, 2, 4, 1, 0});
    CHECK(fits == std::vector<SlotFit>{SlotFit::Exact, SlotFit::Exact, SlotFit::ColorDiffers,
                                       SlotFit::ColorDiffers, SlotFit::MaterialDiffers,
                                       SlotFit::Empty});
    CHECK(ranked[0].also_tools == std::vector<int>{2}); // never itself
    CHECK(ranked[1].also_tools == std::vector<int>{3});

    // A file color nobody stated never demotes a slot.
    const auto unknown = make_tool(0, 0x808080, "PLA", false);
    const auto any = rank_slots_for_tool(
        unknown, {make_slot(0, 0x0000FF, "PLA"), make_slot(1, 0xFF0000, "PLA")}, {unknown}, {});
    REQUIRE(any.size() == 2);
    CHECK(any[0].slot_pos == 0);
    CHECK(any[0].fit == SlotFit::Exact);
    CHECK(any[1].fit == SlotFit::Exact);
}

TEST_CASE("slot_fit_text: the reason, then the other tools sharing the slot", "[filament_chip]") {
    RankedSlot r;
    r.fit = SlotFit::MaterialDiffers;
    r.also_tools = {2};
    CHECK(slot_fit_text(r) == "material differs, also T2");

    r.fit = SlotFit::Exact;
    r.also_tools = {};
    CHECK(slot_fit_text(r) == "exact match");
    r.fit = SlotFit::ColorDiffers;
    CHECK(slot_fit_text(r) == "color differs");
    r.fit = SlotFit::Empty;
    r.also_tools = {1, 3};
    CHECK(slot_fit_text(r) == "empty, also T1, T3");
}

TEST_CASE("the file's material strings: split, deduplicated and filtered to the used tools",
          "[filament_chip]") {
    struct Row {
        const char* types;
        std::vector<std::string> split;
        const char* text;
    };
    const Row rows[] = {
        {"PLA;PLA;PETG", {"PLA", "PLA", "PETG"}, "PLA, PETG"},
        {" PLA ; ;PETG", {"PLA", "", "PETG"}, "PLA, PETG"},
        {"PLA", {"PLA"}, "PLA"},
        {"ABS;ABS;", {"ABS", "ABS"}, "ABS"},
        {";;PETG; ;", {"", "", "PETG", ""}, "PETG"},
        {"", {}, ""},
        {";;", {"", ""}, ""},
    };
    for (const auto& row : rows) {
        INFO("'" << row.types << "'");
        CHECK(split_filament_types(row.types) == row.split);
        CHECK(filament_type_text(row.types) == row.text);
    }

    const std::vector<std::string> mats = {"ABS", "ABS", "ABS", "ABS", "ABS-GF"};
    CHECK(used_materials_text(mats, std::set<int>{4}) == "ABS-GF");
    CHECK(used_materials_text(mats, std::set<int>{0, 4}) == "ABS, ABS-GF");
    CHECK(used_materials_text(mats, std::nullopt) == "ABS, ABS-GF");
    CHECK(used_materials_text({}, std::nullopt).empty());
    CHECK(used_materials_text({}, std::set<int>{0}).empty());
}

TEST_CASE("the external spool chip and row name it, not a lane", "[filament_chip][2295]") {
    AvailableSlot ext{helix::ui::kExternalSpoolSlot, 0, 0x0000FF, "PLA", false, -1};
    ext.unit_index = -1;
    const std::vector<AvailableSlot> slots = {make_slot(0, 0xFF0000, "PLA"),
                                              make_slot(1, 0x00FF00, "PLA"), ext};
    CHECK(chip_slot_label(ext, slots).empty());
    CHECK(slot_row_label(ext, slots) == "External Spool");
    // It is no unit: the lanes of the one box keep their bare numbers.
    CHECK(chip_unit_number(slots[0], slots) == 0);
    CHECK(chip_slot_label(slots[1], slots) == helix::ui::lane_number_text(1));
}

// Chevron geometry shared by the AMS path canvas and the filament panel's
// motion glyph, and the manual-move duration that times the glyph.

using namespace helix::ui::pathgeo;
using Catch::Approx;

namespace {

FilamentPath vertical(float y0, float y1) {
    FilamentPath p;
    p.add_line(10.0f, y0, 10.0f, y1);
    return p;
}

} // namespace

TEST_CASE("chevrons_along keeps whole chevrons inside the path", "[filament-chevrons]") {
    const FilamentPath p = vertical(0.0f, 41.0f);
    const ChevronSize s{3.0f, 4.0f, 1.0f, 20.0f};
    Chevron out[16];
    // Phase 0: the centers at 0 and 40 would trail above the start or pass 41.
    REQUIRE(chevrons_along(p, s, 0.0f, false, out, 16) == 1);
    CHECK(out[0].tip.y == Approx(22.0f));
    // A phase past one spacing wraps, and a negative one wraps forward.
    CHECK(chevrons_along(p, s, 20.0f, false, out, 16) == 1);
    CHECK(chevrons_along(p, s, -15.0f, false, out, 16) == 2);                   // centers 5, 25
    CHECK(chevrons_along(vertical(0.0f, 400.0f), s, 5.0f, false, out, 3) == 3); // capped

    const ChevronSize no_spacing{3.0f, 4.0f, 1.0f, 0.0f};
    CHECK(chevrons_along(FilamentPath{}, s, 0.0f, false, out, 16) == 0);
    CHECK(chevrons_along(vertical(0.0f, 2.0f), s, 0.0f, false, out, 16) == 0);
    CHECK(chevrons_along(vertical(0.0f, 100.0f), s, 0.0f, false, nullptr, 16) == 0);
    CHECK(chevrons_along(vertical(0.0f, 100.0f), no_spacing, 0.0f, false, out, 16) == 0);
}

TEST_CASE("manual_motion_duration_ms times a move by its length and speed", "[filament-chevrons]") {
    CHECK(helix::manual_motion_duration_ms(10, 5) == 2000u);
    CHECK(helix::manual_motion_duration_ms(25, 10) == 2500u);
    CHECK(helix::manual_motion_duration_ms(1, 50) == helix::kMinManualMotionMs);
    CHECK(helix::manual_motion_duration_ms(10, 0) == helix::kMinManualMotionMs);
    CHECK(helix::manual_motion_duration_ms(0, 5) == helix::kMinManualMotionMs);
    CHECK(helix::manual_motion_duration_ms(100000, 1) == helix::kMaxManualMotionMs);
}
