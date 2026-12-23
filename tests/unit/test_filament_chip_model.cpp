// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_chip_model.cpp
 * @brief What a FILAMENTS-card chip says: severity, slot label, dropdown ranking and reasons,
 *        the details row's material text, and the no-filament-system loaded comparison.
 *
 * Run with: ./build/bin/helix-tests "[filament_chip]"
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "filament_chip_model.h"
#include "settings_manager.h"
#include "test_helpers/zero_lane_numbering.h"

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

TEST_CASE("chip_severity: a bad lane blocks, a stated color that differs warns",
          "[filament_chip]") {
    REQUIRE(FilamentMapper::color_distance(0xFF0000, 0x0000FF) >
            FilamentMapper::kColorMatchTolerance);
    struct Row {
        const char* name;
        std::optional<AvailableSlot> slot;
        bool color_known;
        ChipSeverity severity;
    };
    const Row rows[] = {
        {"no lane", std::nullopt, true, ChipSeverity::Block},
        {"empty lane", make_slot(0, 0xFF0000, "PLA", true), true, ChipSeverity::Block},
        {"other material", make_slot(0, 0xFF0000, "PETG"), true, ChipSeverity::Block},
        {"other color", make_slot(0, 0x0000FF, "PLA"), true, ChipSeverity::Warn},
        {"other color, file states none", make_slot(0, 0x0000FF, "PLA"), false, ChipSeverity::Ok},
        {"exact, any case", make_slot(0, 0xFF0000, "pla"), true, ChipSeverity::Ok},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto tool = make_tool(0, 0xFF0000, "PLA", row.color_known);
        CHECK(chip_severity(tool, row.slot ? &*row.slot : nullptr) == row.severity);
    }
    // Auto: the caller resolves where the firmware will feed from, then asks.
    const std::vector<AvailableSlot> slots = {make_slot(0, 0x00FF00, "PETG"),
                                              make_slot(1, 0xFF0000, "PLA")};
    const auto* resolved = FilamentMapper::resolve_mapped_slot(mapped(0, 1), slots);
    REQUIRE(resolved == &slots[1]);
    CHECK(chip_severity(make_tool(0, 0xFF0000, "PLA"), resolved) == ChipSeverity::Ok);
}

TEST_CASE("Auto prints from the lane the routing sends the tool to",
          "[filament_chip][filament_mapper]") {
    std::vector<AvailableSlot> slots = {make_slot(0, 0x00FF00, "PETG"),
                                        make_slot(1, 0xFF0000, "PLA")};
    ToolMapping automatic;
    automatic.tool_index = 1;
    automatic.is_auto = true;
    CHECK(FilamentMapper::resolve_printing_slot(automatic, slots, FirmwareRouting::identity()) ==
          &slots[1]);
    // A fixed-head table sending T1 to head 0.
    FirmwareRouting to_head_0;
    to_head_0.head_for_tool = {0, 0};
    CHECK(FilamentMapper::resolve_printing_slot(automatic, slots, to_head_0) == &slots[0]);
    // A tool the routing gives no head, and a head that is not among the slots.
    FirmwareRouting none;
    none.head_for_tool = {0, -1};
    CHECK(FilamentMapper::resolve_printing_slot(automatic, slots, none) == nullptr);
    automatic.tool_index = 5;
    CHECK(FilamentMapper::resolve_printing_slot(automatic, slots, FirmwareRouting::identity()) ==
          nullptr);
    // A pick resolves to the picked lane, whatever the routing says.
    CHECK(FilamentMapper::resolve_printing_slot(mapped(1, 0), slots, to_head_0) == &slots[0]);
}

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

TEST_CASE_METHOD(LVGLTestFixture, "a tool changer's tools are picked by the name on the tool",
                 "[filament_chip][2297]") {
    // [tool T0] [tool T1] [tool T2]: the picker beside the file's "T2" must not
    // offer the tool named T0 as "1".
    std::vector<AvailableSlot> tools = {make_slot(0, 0, "PLA"), make_slot(1, 0, "PLA"),
                                        make_slot(2, 0, "PLA")};
    for (auto& t : tools) {
        t.noun = helix::ui::LaneNoun::Tool;
    }
    auto& settings = SettingsManager::instance();
    settings.init_subjects();
    settings.set_tool_number_style_setting(helix::ui::ToolNumberStyleSetting::Gcode);
    struct StyleReset {
        ~StyleReset() {
            SettingsManager::instance().set_tool_number_style_setting(
                helix::ui::ToolNumberStyleSetting::Auto);
        }
    } reset;

    CHECK(chip_slot_label(tools[0], tools) == "T0");
    CHECK(slot_row_label(tools[0], tools) == "T0");
    CHECK(FilamentMapper::slot_name(tools[0]) == "T0");

    // A lane of a filament system keeps its own numbering in either style.
    const auto lane = make_slot(0, 0, "PLA");
    CHECK(chip_slot_label(lane, {lane}) == "1");
    CHECK(slot_row_label(lane, {lane}) == "Slot 1");

    settings.set_tool_number_style_setting(helix::ui::ToolNumberStyleSetting::Physical);
    CHECK(chip_slot_label(tools[0], tools) == "1");
    CHECK(slot_row_label(tools[0], tools) == "Tool 1");
}

TEST_CASE_METHOD(LVGLTestFixture, "a tool changer numbered with gaps names each tool by its number",
                 "[filament_chip][2297]") {
    // [tool T0] [tool T2] [tool T3]: the second tool is T2, never "T1".
    AmsState::instance().init_subjects(true);
    auto backend = std::make_unique<AmsBackendToolChanger>(nullptr, nullptr);
    backend->set_discovered_tools({"T0", "T2", "T3"});
    backend->set_configured_tool_numbers({{"t0", 0}, {"t2", 2}, {"t3", 3}});
    const AmsBackendToolChanger& changer = *backend;
    AmsState::instance().set_backend(std::move(backend));
    struct BackendReset {
        ~BackendReset() {
            AmsState::instance().set_backend(nullptr);
            helix::ui::UpdateQueue::instance().drain();
            SettingsManager::instance().set_tool_number_style_setting(
                helix::ui::ToolNumberStyleSetting::Auto);
        }
    } reset;
    auto& settings = SettingsManager::instance();
    settings.init_subjects();
    settings.set_tool_number_style_setting(helix::ui::ToolNumberStyleSetting::Gcode);

    std::vector<AvailableSlot> tools = {make_slot(0, 0, "PLA"), make_slot(1, 0, "PLA"),
                                        make_slot(2, 0, "PLA")};
    for (auto& t : tools) {
        t.noun = helix::ui::LaneNoun::Tool;
    }
    CHECK(chip_slot_label(tools[1], tools) == "T2");
    CHECK(slot_row_label(tools[1], tools) == "T2");
    CHECK(FilamentMapper::slot_name(tools[2]) == "T3");
    CHECK(helix::ui::active_tool_lane_label(helix::ui::LaneNoun::Tool, 1) == "T2");
    // The backend's own load/unload toasts and step rows name it the same way.
    CHECK(ToolChangerTestAccess::head_label(changer, 1) == "T2");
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

TEST_CASE("loaded_severity: unknown and Swap are Ok; a Loaded material that differs blocks",
          "[filament_chip]") {
    const auto tool = make_tool(0, 0xFF0000, "PETG");

    LoadedFilament unknown;
    CHECK(loaded_severity(tool, unknown, LoadedRole::Loaded) == ChipSeverity::Ok);

    LoadedFilament pla;
    pla.known = true;
    pla.material = "PLA";
    pla.color_rgb = 0xFF0000;
    pla.color_known = true;
    CHECK(loaded_severity(tool, pla, LoadedRole::Swap) == ChipSeverity::Ok);
    CHECK(loaded_severity(tool, pla, LoadedRole::Loaded) == ChipSeverity::Block);

    LoadedFilament petg_blue = pla;
    petg_blue.material = "PETG";
    petg_blue.color_rgb = 0x0000FF;
    CHECK(loaded_severity(tool, petg_blue, LoadedRole::Loaded) == ChipSeverity::Warn);
    petg_blue.color_known = false;
    CHECK(loaded_severity(tool, petg_blue, LoadedRole::Loaded) == ChipSeverity::Ok);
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
