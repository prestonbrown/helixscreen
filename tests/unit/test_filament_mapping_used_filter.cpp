// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_mapping_used_filter.cpp
 * @brief The used-tools filter and the mapping card's chips: the card shows one chip per tool the
 *        G-code uses, and a "+N" pill past what the row or the subject cap holds.
 */

#include "ui_filament_mapping_card.h"
#include "ui_swatch.h"

#include "../mapping_card_render_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_bypass.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_chip_model.h"
#include "filament_mapping_plan.h"
#include "lvgl.h"
#include "print_start_checks.h"
#include "print_start_inputs.h"
#include "settings_manager.h"
#include "system_settings_manager.h"
#include "theme_manager.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::GcodeToolInfo;
using helix::ToolMapping;
using helix::ui::FilamentMappingCard;

namespace {

// A 4-entry palette, lane 100+i for tool i.
std::vector<GcodeToolInfo> make_tool_info() {
    std::vector<GcodeToolInfo> ti;
    for (int i = 0; i < 4; ++i) {
        GcodeToolInfo t;
        t.tool_index = i;
        t.color_rgb = 0x100000u * static_cast<uint32_t>(i + 1);
        t.material = "PLA";
        ti.push_back(t);
    }
    return ti;
}

std::vector<ToolMapping> make_mappings() {
    std::vector<ToolMapping> m;
    for (int i = 0; i < 4; ++i) {
        ToolMapping tm;
        tm.tool_index = i;
        tm.mapped_slot = 100 + i;
        m.push_back(tm);
    }
    return m;
}

} // namespace

TEST_CASE("apply_used_tools_filter keeps the used tools, found by their real number",
          "[filament][mapping][filament_mapping][used_filter]") {
    struct Row {
        std::optional<std::set<int>> used;
        std::vector<int> kept;
    };
    const Row rows[] = {
        {std::set<int>{2, 3}, {2, 3}},   {std::set<int>{2}, {2}},
        {std::set<int>{1, 9}, {1}},      // no entry is made for a tool the palette lacks
        {std::nullopt, {0, 1, 2, 3}},    // no filter
        {std::set<int>{}, {0, 1, 2, 3}}, // empty shows all, never blanks the card
    };
    for (const auto& row : rows) {
        INFO("kept " << row.kept.size() << " from tool " << row.kept.front());
        auto ti = make_tool_info();
        auto m = make_mappings();
        helix::filament_mapping::apply_used_tools_filter(ti, m, row.used);

        REQUIRE(ti.size() == row.kept.size());
        REQUIRE(m.size() == row.kept.size());
        for (size_t i = 0; i < ti.size(); ++i) {
            CHECK(ti[i].tool_index == row.kept[i]);
            CHECK(m[i].tool_index == row.kept[i]);
            CHECK(m[i].mapped_slot == 100 + row.kept[i]);
        }
        // Position no longer equals tool number once compacted.
        for (int tool : {0, 1, 2, 3, 99}) {
            INFO("lookup " << tool);
            const auto* t = helix::filament_mapping::find_by_tool_index(ti, tool);
            const bool kept = std::count(row.kept.begin(), row.kept.end(), tool) != 0;
            REQUIRE((t != nullptr) == kept);
            if (t)
                CHECK(t->color_rgb == 0x100000u * static_cast<uint32_t>(tool + 1));
        }
    }
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "FilamentMappingCard holds what compute_mapping answers for the file",
                 "[filament_mapping][compute_mapping]") {
    const std::vector<std::string> colors = {"#FF0000", "#00FF00", "#0000FF"};
    const std::vector<std::string> materials = {"PLA", "PETG", "PLA"};
    const std::optional<std::set<int>> used = std::set<int>{0, 2};

    const auto m = helix::filament_mapping::compute_mapping(colors, materials, used);
    REQUIRE(m.shows);
    CHECK(m.palette_colour_count == 3);
    CHECK(m.palette_tool_count == 3);
    // Seeded from the whole palette, then narrowed to the used tools.
    REQUIRE(m.tool_info.size() == 2);
    CHECK(m.tool_info[1].tool_index == 2);
    REQUIRE(m.mappings.size() == 2);
    CHECK(m.mappings[1].tool_index == 2);
    CHECK_FALSE(m.slots.empty());

    // The used set arriving before the palette, or after it: the same answer.
    SECTION("used tools first") {
        card.set_used_tools(used);
        card.update(colors, materials);
    }
    SECTION("palette first") {
        card.update(colors, materials);
        card.set_used_tools(used);
    }
    REQUIRE(card.should_show());
    const auto tools = card.get_tool_info();
    const auto mappings = card.get_mappings();
    REQUIRE(tools.size() == m.tool_info.size());
    REQUIRE(mappings.size() == m.mappings.size());
    for (size_t i = 0; i < tools.size(); ++i) {
        CHECK(tools[i].tool_index == m.tool_info[i].tool_index);
        CHECK(mappings[i].tool_index == m.mappings[i].tool_index);
        CHECK(mappings[i].mapped_slot == m.mappings[i].mapped_slot);
    }
    CHECK(card.get_available_slots().size() == m.slots.size());
    process_lvgl(100);
}

namespace {

/// Load lane @p index; the card judges each (tool, lane) pair from this.
void load_lane(helix::AmsBackendMock* mock, int index, uint32_t rgb, const char* material) {
    auto slot = mock->get_slot_info(index);
    slot.color_rgb = rgb;
    slot.material = material;
    helix::test::apply_edit(*mock, index, slot);
}

// One explicit mapping per tool (-1: none), so what a chip shows is a pure
// function of the lane chosen here rather than of the seeding heuristic.
std::vector<ToolMapping> mappings_to_slots(const std::vector<int>& slots) {
    std::vector<ToolMapping> m;
    m.reserve(slots.size());
    for (size_t i = 0; i < slots.size(); ++i) {
        ToolMapping tm;
        tm.tool_index = static_cast<int>(i);
        tm.mapped_slot = slots[i];
        tm.mapped_backend = slots[i] < 0 ? -1 : 0;
        tm.is_auto = false;
        tm.reason = ToolMapping::MatchReason::FIRMWARE_MAPPING;
        m.push_back(tm);
    }
    return m;
}

/// Give `rows` room for exactly @p n chips at this breakpoint's chip width.
void size_rows_for(lv_obj_t* rows, int n) {
    const int32_t gap = theme_manager_get_spacing("space_xs");
    const int32_t chip = theme_manager_get_spacing("filament_chip_width");
    REQUIRE(chip > 0);
    lv_obj_set_style_pad_all(rows, 0, 0);
    lv_obj_set_style_border_width(rows, 0, 0);
    lv_obj_set_width(rows, n * chip + (n - 1) * gap);
    lv_obj_update_layout(rows);
    REQUIRE(FilamentMappingCard::chips_that_fit(lv_obj_get_content_width(rows), gap, chip) ==
            static_cast<size_t>(n));
}

/// The auto-color setting switched on for one case.
struct AutoColorOn {
    bool prev;
    AutoColorOn() {
        helix::SettingsManager::instance().init_subjects();
        prev = helix::SettingsManager::instance().get_auto_color_map();
        helix::SettingsManager::instance().set_auto_color_map(true);
    }
    ~AutoColorOn() {
        helix::SettingsManager::instance().set_auto_color_map(prev);
    }
};

} // namespace

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "Each chip shows its tool's file filament, lane and severity",
                 "[filament_mapping][chip]") {
    load_lane(mock, 0, 0xFF0000, "PLA");
    load_lane(mock, 1, 0x0000FF, "PETG");
    mock->force_slot_status(3, helix::SlotStatus::EMPTY);
    size_rows_for(rows, 4);
    card.update({"#FF0000", "#00FF00", "", "#FF0000"}, {"PLA", "PETG", "", "PLA"});
    card.set_mappings(mappings_to_slots({0, 1, -1, 3}));
    REQUIRE(chip_count() == 4);
    auto color_of = [&](int i, const char* name) {
        return lv_color_to_u32(lv_subject_get_color(chip_subject(i, name))) & 0xFFFFFF;
    };
    auto hidden = [&](int i, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(chip(i), name);
        REQUIRE(obj != nullptr);
        return lv_obj_is_hidden(obj);
    };

    CHECK(chip_string(0, "_material") == "PLA");
    CHECK(color_of(0, "_file_color") == 0xFF0000u);
    CHECK(color_of(0, "_slot_color") == 0xFF0000u);

    // Match, wrong color, no lane, empty lane.
    const struct {
        std::string slot;
        int state, severity;
        const char* outline;
    } expect[] = {
        {helix::ui::lane_number_text(0), 1, 0, "text_muted"},
        {helix::ui::lane_number_text(1), 1, 1, "warning"},
        {"", 0, 2, "danger"},
        {helix::ui::lane_number_text(3), 2, 2, "danger"},
    };
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(chip_string(i, "_slot") == expect[i].slot);
        CHECK(chip_int(i, "_slot_state") == expect[i].state);
        CHECK(chip_int(i, "_severity") == expect[i].severity);
        CHECK(lv_color_eq(lv_obj_get_style_border_color(chip(i), LV_PART_MAIN),
                          theme_manager_get_color(expect[i].outline)));
    }

    // No lane: the empty-spool icon stands in, and no word sits in the body.
    CHECK(hidden(0, "chip_pick"));
    CHECK_FALSE(hidden(2, "chip_pick"));
    CHECK(hidden(2, "chip_slot"));
    CHECK(hidden(2, "chip_spool"));
    CHECK_FALSE(hidden(0, "chip_spool"));
    CHECK_FALSE(hidden(1, "chip_slot"));
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(chip(1), "chip_slot"))) ==
          helix::ui::lane_number_text(1));
    CHECK(hidden(3, "chip_spool"));
    CHECK_FALSE(hidden(3, "chip_empty_ring"));

    // No material in the file, so the header names the tool; an unknown color draws no fill,
    // since a stand-in would read as "this file prints in gray".
    CHECK(chip_string(2, "_material") == "T2");
    CHECK(chip_int(2, "_file_color_known") == 0);
    CHECK(chip_int(2, "_ink") == 0);
    CHECK(hidden(2, "chip_header_fill"));
    CHECK(chip_int(0, "_file_color_known") == 1);
    CHECK(chip_int(0, "_ink") != 0);
    CHECK_FALSE(hidden(0, "chip_header_fill"));

    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "A chip's severity and spool follow a spool swap rather than being decided once",
                 "[filament_mapping][chip]") {
    // refresh_slot_data() replaces available_slots_ and keeps mappings_, so a
    // verdict cached on the mapping would outlive the lane it judged. T1 is the
    // control: its lane matches throughout.
    load_lane(mock, 0, 0x0000FF, "PLA"); // blue lane, red file
    load_lane(mock, 1, 0x00FF00, "PLA"); // green lane, green file
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    card.set_mappings(mappings_to_slots({0, 1}));
    REQUIRE(chip_int(0, "_severity") == 1);
    REQUIRE(chip_int(1, "_severity") == 0);

    load_lane(mock, 0, 0xFF0000, "PLA");
    helix::ui::UpdateQueue::instance().drain();
    card.refresh_slot_data();
    CHECK(chip_int(0, "_severity") == 0);
    CHECK((lv_color_to_u32(lv_subject_get_color(chip_subject(0, "_slot_color"))) & 0xFFFFFF) ==
          0xFF0000u);
    CHECK(chip_int(1, "_severity") == 0);

    // And back, so the fix cannot be "severity only ever clears".
    load_lane(mock, 0, 0x0000FF, "PLA");
    helix::ui::UpdateQueue::instance().drain();
    card.refresh_slot_data();
    CHECK(chip_int(0, "_severity") == 1);
    CHECK((lv_color_to_u32(lv_subject_get_color(chip_subject(0, "_slot_color"))) & 0xFFFFFF) ==
          0x0000FFu);

    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "The chip's spool paints the slot's split, finish and translucency",
                 "[filament_mapping][chip][translucent]") {
    auto silk = mock->get_slot_info(0);
    silk.color_rgb = 0xFF0000;
    silk.multi_color_hexes = "#FF0000,#00FF00,#0000FF";
    silk.material = "PLA";
    silk.product_name = "Silk Rainbow";
    helix::test::apply_edit(*mock, 0, silk);
    auto clear = mock->get_slot_info(1);
    clear.color_rgb = 0xE8E8FF;
    clear.multi_color_hexes.clear();
    clear.material = "PLA";
    clear.translucent = true;
    helix::test::apply_edit(*mock, 1, clear);
    card.update({"#FF0000", "#E8E8FF"}, {"PLA", "PLA"});
    card.set_mappings(mappings_to_slots({0, 1}));
    REQUIRE(chip_count() == 2);

    lv_obj_t* const split = lv_obj_find_by_name(chip(0), "chip_spool");
    lv_obj_t* const translucent = lv_obj_find_by_name(chip(1), "chip_spool");
    REQUIRE(split != nullptr);
    REQUIRE(translucent != nullptr);
    CHECK(helix::ui::swatch_paint_colors(split).size() == 3);
    CHECK(helix::ui::swatch_paint_finish(split) == helix::ui::SwatchFinish::Silk);
    CHECK_FALSE(helix::ui::swatch_paint_translucent(split));
    CHECK(helix::ui::swatch_paint_translucent(translucent));

    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "Republishing the same file keeps the chips",
                 "[filament_mapping][idempotent]") {
    // The late AMS resync after the panel opens republishes identical data; the
    // chips must not be torn down and rebuilt for it.
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    REQUIRE(chip_count() == 2);
    lv_obj_t* const first = chip(0);
    REQUIRE(first != nullptr);
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    CHECK(chip_count() == 2);
    CHECK(chip(0) == first);
    process_lvgl(100);
}

TEST_CASE("chips_that_fit: capacity is what the row can actually hold",
          "[filament][filament_mapping][mapping][overflow]") {
    constexpr int32_t gap = 2;
    // filament_mapping_rows is 181px at 480x272, where a chip is 52px: three
    // chips and two gaps need 160, a fourth would need 214.
    CHECK(FilamentMappingCard::chips_that_fit(181, gap, 52) == 3);
    CHECK(FilamentMappingCard::chips_that_fit(160, gap, 52) == 3);
    CHECK(FilamentMappingCard::chips_that_fit(159, gap, 52) == 2);
    // 274px at 800x480 with 64px chips and a 5px gap: four need 271.
    CHECK(FilamentMappingCard::chips_that_fit(274, 5, 64) == 4);

    // A row too narrow for one chip still gets a slot: that slot carries the
    // "+N" pill, which is the whole point of not silently dropping tools.
    CHECK(FilamentMappingCard::chips_that_fit(10, gap, 52) == 1);

    // Layout has not settled: fall back to the floor, never to "everything".
    CHECK(FilamentMappingCard::chips_that_fit(0, gap, 52) == FilamentMappingCard::kMinVisibleChips);
    CHECK(FilamentMappingCard::chips_that_fit(-1, gap, 52) ==
          FilamentMappingCard::kMinVisibleChips);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "Chips past what the row holds sit behind a +N pill",
                 "[filament_mapping][overflow]") {
    const int cap = static_cast<int>(FilamentMappingCard::kMaxFilamentChips);
    const int floor = static_cast<int>(FilamentMappingCard::kMinVisibleChips);
    struct Step {
        int room;  ///< chips the row is wide enough for; 0: not laid out yet
        int chips; ///< chips drawn, the pill taking one chip's place
    };
    struct Row {
        const char* name;
        int tools;
        std::vector<Step> steps; ///< the same file published again after each resize
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"wider than the row", 6, {{3, 2}}},
        {"fits, so no pill", 3, {{4, 3}}},
        {"corrected once layout settles", 6, {{0, floor - 1}, {6, 6}}},
        {"stops at the subject cap", 20, {{24, cap - 1}}},
    }));
    CAPTURE(row.name);
    const std::vector<std::string> colors(row.tools, "#FF0000");
    const std::vector<std::string> materials(row.tools, "PLA");

    for (const Step& step : row.steps) {
        CAPTURE(step.room);
        if (step.room) {
            size_rows_for(rows, step.room);
        } else {
            lv_obj_set_style_pad_all(rows, 0, 0);
            lv_obj_set_style_border_width(rows, 0, 0);
            lv_obj_set_width(rows, 0);
            lv_obj_update_layout(rows);
            REQUIRE(lv_obj_get_content_width(rows) <= 0);
        }
        card.update(colors, materials);
        REQUIRE(card.should_show());

        const int more = row.tools - step.chips;
        CHECK(chip_count() == step.chips);
        CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_chip_more_count")) == more);
        lv_obj_t* const pill = lv_obj_find_by_name(rows, "filament_chip_more");
        REQUIRE(pill != nullptr);
        CHECK(lv_obj_is_hidden(pill) == (more == 0));
        if (more) {
            CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(pill, "count_label"))) ==
                  "+" + std::to_string(more));
        }
    }
    // No subject exists past the cap, so none can have been written.
    CHECK(chip_subject(cap - 1, "_material") != nullptr);
    CHECK(chip_subject(cap, "_material") == nullptr);

    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "A mapping the user never picked follows the printer; a picked one stays",
                 "[filament_mapping][routing]") {
    // The card seeds once, when the file opens. Lanes that change while it is
    // open (a table that arrives late, a spool moved on the printer) must move
    // every tool the user left alone, or print start sends the stale seed as
    // remaps. A lane the user chose is theirs and stays put.
    AutoColorOn auto_color_on;

    load_lane(mock, 0, 0x0000FF, "PLA");
    load_lane(mock, 1, 0x00FF00, "PLA");
    load_lane(mock, 2, 0xFF0000, "PLA");
    helix::ui::UpdateQueue::instance().drain();
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    auto seeded = card.get_mappings();
    REQUIRE(seeded.size() == 2);
    REQUIRE(seeded[0].mapped_slot == 2); // red
    REQUIRE(seeded[1].mapped_slot == 1); // green

    // The user puts T1 on lane 0; T0 is left to the seed.
    seeded[1].mapped_slot = 0;
    seeded[1].user_picked = true;
    card.set_mappings(seeded);

    // Red moves from lane 2 to lane 1, where green was.
    load_lane(mock, 2, 0xFFFFFF, "PLA");
    load_lane(mock, 1, 0xFF0000, "PLA");
    helix::ui::UpdateQueue::instance().drain();
    card.refresh_slot_data();

    const auto after = card.get_mappings();
    REQUIRE(after.size() == 2);
    CHECK(after[0].mapped_slot == 1);
    CHECK_FALSE(after[0].user_picked);
    CHECK(after[1].mapped_slot == 0);
    CHECK(after[1].user_picked);

    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "A card hidden after it showed keeps no mappings",
                 "[filament_mapping][routing][bypass]") {
    // Hidden means print start must find nothing here to send, whichever path hid the card.
    enum class Hides { NextFileWithoutPalette, BypassOnRefresh, UsedToolsUnderBypass };
    const Hides hides = GENERATE(Hides::NextFileWithoutPalette, Hides::BypassOnRefresh,
                                 Hides::UsedToolsUnderBypass);
    CAPTURE(static_cast<int>(hides));
    auto engage_bypass = [&] {
        REQUIRE(helix::test::unload_for_bypass(*mock));
        REQUIRE(mock->enable_bypass().success());
        helix::ui::UpdateQueue::instance().drain();
    };
    if (hides == Hides::UsedToolsUnderBypass)
        engage_bypass();

    // Under bypass only a single-tool print hides the card.
    if (hides == Hides::BypassOnRefresh)
        card.update({"#FF0000"}, {"PLA"});
    else
        card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    REQUIRE(card.should_show());
    auto picked = card.get_mappings();
    REQUIRE_FALSE(picked.empty());
    picked[0].mapped_slot = 2;
    picked[0].user_picked = true;
    card.set_mappings(picked);

    if (hides == Hides::NextFileWithoutPalette) {
        card.update({}, {});
    } else if (hides == Hides::BypassOnRefresh) {
        engage_bypass();
        card.refresh_slot_data();
    } else {
        card.set_used_tools(std::set<int>{0});
    }
    REQUIRE_FALSE(card.should_show());
    CHECK(card.get_mappings().empty());
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "A palette arriving late for the same file keeps the user's picks",
                 "[filament_mapping][routing]") {
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    auto picked = card.get_mappings();
    REQUIRE(picked.size() == 2);
    picked[1].mapped_slot = 3;
    picked[1].user_picked = true;
    card.set_mappings(picked);

    // The same file's palette re-read (footer or parse backfill).
    card.refresh_palette({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    auto kept = card.get_mappings();
    REQUIRE(kept.size() == 2);
    CHECK(kept[1].mapped_slot == 3);
    CHECK(kept[1].user_picked);

    // A different file starts from its own seed.
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    auto fresh = card.get_mappings();
    REQUIRE(fresh.size() == 2);
    CHECK_FALSE(fresh[1].user_picked);
    process_lvgl(100);
}

namespace {

lv_obj_t* on_screen(const char* name) {
    return lv_obj_find_by_name(lv_screen_active(), name);
}

std::string picker_string(const char* name) {
    return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
}

void tap(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(MappingCardRenderFixture, "A chip tap opens that tool's ranked slot dropdown",
                 "[filament_mapping][chip_tap]") {
    load_lane(mock, 0, 0xFF0000, "PLA");
    load_lane(mock, 1, 0x00FF00, "PETG");
    load_lane(mock, 2, 0x0000FF, "PETG");
    load_lane(mock, 3, 0x00FF00, "PLA");
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    card.set_mappings(mappings_to_slots({0, 2}));
    REQUIRE(chip_count() == 2);

    // No gate installed on the card: a tap goes straight to the dropdown.
    tap(chip(1));
    REQUIRE(card.slot_picker().is_visible());

    CHECK(picker_string("filament_picker_title") == "T1 · PETG");
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_picker_offer_auto")) == 1);
    CHECK(picker_string("filament_picker_extra_text") == "More options…");

    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_picker_row_count")) == 4);

    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "Picking a row records it once, the way the modal does",
                 "[filament_mapping][chip_tap]") {
    load_lane(mock, 0, 0xFF0000, "PLA");
    load_lane(mock, 1, 0x00FF00, "PETG");
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    card.set_mappings(mappings_to_slots({0, 3}));
    int changed = 0;
    card.set_on_mappings_changed([&changed] { ++changed; });

    card.open_slot_picker(1, chip(1));
    REQUIRE(card.slot_picker().is_visible());
    // Row 0 is the best fit: lane 2, exactly T1's green PETG.
    tap(on_screen("filament_picker_row_0"));

    CHECK_FALSE(card.slot_picker().is_visible());
    CHECK(changed == 1);
    const auto mappings = card.get_mappings();
    REQUIRE(mappings.size() == 2);
    CHECK(mappings[1].mapped_slot == 1);
    CHECK(mappings[1].user_picked);
    CHECK_FALSE(mappings[1].is_auto);
    CHECK(mappings[0].mapped_slot == 0); // the other tool is untouched
    CHECK(chip_string(1, "_slot") == helix::ui::lane_number_text(1));
    CHECK(chip_int(1, "_severity") == 0);
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "More options opens the full mapping",
                 "[filament_mapping][chip_tap]") {
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    const auto before = card.get_mappings();
    int full = 0;
    card.set_on_tap([&full] { ++full; });
    int changed = 0;
    card.set_on_mappings_changed([&changed] { ++changed; });

    card.open_slot_picker(0, chip(0));
    REQUIRE(card.slot_picker().is_visible());
    tap(on_screen("extra_choice"));

    CHECK(full == 1);
    CHECK(changed == 0);
    CHECK_FALSE(card.slot_picker().is_visible());
    CHECK(card.get_mappings().size() == before.size());
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "Fresh slot data closes an open dropdown",
                 "[filament_mapping][chip_tap]") {
    load_lane(mock, 0, 0xFF0000, "PLA");
    load_lane(mock, 1, 0x00FF00, "PETG");
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    card.open_slot_picker(0, chip(0));
    REQUIRE(card.slot_picker().is_visible());

    // Nothing moved: the dropdown stays.
    card.refresh_slot_data();
    REQUIRE(card.slot_picker().is_visible());

    load_lane(mock, 1, 0x0000FF, "PETG");
    card.refresh_slot_data();
    CHECK_FALSE(card.slot_picker().is_visible());
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "A pick the gate refuses is not recorded",
                 "[filament_mapping][chip_tap]") {
    load_lane(mock, 0, 0xFF0000, "PLA");
    load_lane(mock, 1, 0x00FF00, "PETG");
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    const auto before = card.get_mappings();
    int changed = 0;
    card.set_on_mappings_changed([&changed] { ++changed; });
    bool allowed = true;
    card.set_pick_gate([&allowed] { return allowed; });

    card.open_slot_picker(1, chip(1));
    REQUIRE(card.slot_picker().is_visible());
    allowed = false; // the remap went away while the dropdown was open
    tap(on_screen("filament_picker_row_0"));

    CHECK_FALSE(card.slot_picker().is_visible());
    CHECK(changed == 0);
    const auto after = card.get_mappings();
    REQUIRE(after.size() == before.size());
    CHECK_FALSE(after[1].user_picked);
    CHECK(after[1].mapped_slot == before[1].mapped_slot);
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "Picking Auto shows the lane the tool routes to",
                 "[filament_mapping][chip_tap]") {
    load_lane(mock, 0, 0xFF0000, "PLA");
    load_lane(mock, 1, 0x00FF00, "PETG");
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    card.set_mappings(mappings_to_slots({0, 0}));
    REQUIRE(chip_int(1, "_severity") == 2); // T1's PETG on lane 1's PLA

    card.open_slot_picker(1, chip(1));
    REQUIRE(card.slot_picker().is_visible());
    tap(on_screen("auto_choice"));

    REQUIRE(card.get_mappings()[1].is_auto);
    // The mock routes lane-per-tool: T1 prints from lane 2, its own PETG.
    CHECK(chip_int(1, "_severity") != 2);
    CHECK(chip_int(1, "_severity") == 0);
    CHECK(chip_string(1, "_slot") == helix::ui::lane_number_text(1));
    CHECK(chip_int(1, "_slot_state") == 1);
    // The print-start gate judges the same lane and lets it print.
    CHECK_FALSE(
        helix::file_preflight(card.get_tool_info(), card.get_mappings(), false).has_block());
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "An Auto that routes to no lane is red with the no-slot body, as the gate blocks",
                 "[filament_mapping][chip_tap][preflight]") {
    // T5 on four lanes: identity routing gives it head 5, which no lane is.
    card.set_used_tools(std::set<int>{0, 5});
    card.update({"#FF0000", "#00FF00", "#0000FF", "#FFFFFF", "#000000", "#00FFFF"},
                {"PLA", "PLA", "PLA", "PLA", "PLA", "PLA"});
    auto mappings = card.get_mappings();
    REQUIRE(mappings.size() == 2);
    REQUIRE(mappings[1].tool_index == 5);
    helix::FilamentMapper::pick_slot(mappings[1], card.get_tool_info()[1],
                                     card.get_available_slots(), -1, -1, true);
    card.set_mappings(mappings);
    REQUIRE(chip_count() == 2);
    CHECK(chip_int(1, "_severity") == 2);
    CHECK(chip_int(1, "_slot_state") == 0);
    // The print-start gate reads the same mapping and blocks it.
    CHECK(helix::file_preflight(card.get_tool_info(), card.get_mappings(), false).has_block());
    process_lvgl(100);
}

TEST_CASE_METHOD(
    MappingCardRenderFixture,
    "Where Print carries out no stored pick, the card seeds each tool on its routed head",
    "[filament_mapping][chip][preflight]") {
    // GcodeRewrite: the Print button prints the file as sliced, so T0 prints
    // from the head it routes to even though another lane holds its colour.
    AutoColorOn auto_color_on;

    mock->set_remap_strategy(helix::AmsBackend::RemapStrategy::GcodeRewrite);
    mock->force_slot_status(0, helix::SlotStatus::EMPTY);
    load_lane(mock, 1, 0x00FF00, "PLA");
    load_lane(mock, 2, 0xFF0000, "PLA");
    helix::ui::UpdateQueue::instance().drain();
    // Colour matching is on, so a seed that colour-matched would pick lane 3.
    REQUIRE(helix::AmsState::instance().effective_auto_match());

    card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    const auto seeded = card.get_mappings();
    REQUIRE(seeded.size() == 2);
    CHECK(seeded[0].mapped_slot == 0);
    CHECK(seeded[1].mapped_slot == 1);

    const auto preflight = helix::file_preflight(card.get_tool_info(), seeded, false);
    REQUIRE(preflight.checks.size() == 2);
    CHECK(preflight.checks[0].severity == helix::ToolCheck::Severity::EmptySlot);
    CHECK(preflight.has_block());

    REQUIRE(chip_count() == 2);
    CHECK(chip_int(0, "_severity") == 2);
    CHECK(chip_int(0, "_slot_state") == 2);

    // The rewrite modal still suggests the colour match: its apply rewrites the
    // job, so the suggestion prints as shown.
    const auto suggested = helix::remap_modal_mappings(seeded, card.get_tool_info());
    REQUIRE(suggested.size() == 2);
    CHECK(suggested[0].mapped_slot == 2);
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture,
                 "Where the firmware picks lanes at print time, the card claims no lane",
                 "[filament_mapping][chip][preflight]") {
    mock->set_remap_strategy(helix::AmsBackend::RemapStrategy::None);
    mock->set_firmware_picks_lanes_at_print(true);
    mock->force_slot_status(0, helix::SlotStatus::EMPTY);
    load_lane(mock, 1, 0x00FF00, "PETG");
    helix::ui::UpdateQueue::instance().drain();

    card.update({"#FF0000", "#00FF00"}, {"PLA", "PLA"});
    const auto seeded = card.get_mappings();
    REQUIRE(seeded.size() == 2);
    for (const auto& m : seeded) {
        CHECK(m.is_auto);
        CHECK(m.mapped_slot == -1);
    }

    // The file's filament over the unknown body, in a grey outline.
    REQUIRE(chip_count() == 2);
    for (int i = 0; i < 2; ++i) {
        CHECK(chip_int(i, "_severity") == 0);
        CHECK(chip_int(i, "_slot_state") == 4);
        CHECK(chip_string(i, "_slot").empty());
    }

    // The tap gate offers no dropdown.
    CHECK(helix::printer::remap_block(*mock, helix::GcodeRewriteBlock::None, 2) ==
          helix::printer::RemapBlock::NoStrategy);

    // Neither the empty lane 1 nor the PETG in lane 2 is held against a tool.
    const auto preflight = helix::file_preflight(card.get_tool_info(), seeded, false);
    CHECK(preflight.checks.empty());
    CHECK_FALSE(preflight.has_block());
    CHECK_FALSE(preflight.has_advisory());

    helix::PrintStartContext ctx;
    ctx.filament_color_count = 2;
    ctx.mappings = seeded;
    ctx.lanes_picked_at_print =
        helix::AmsState::instance().collect_firmware_routing().chosen_at_print;
    CHECK(ctx.lanes_picked_at_print);
    CHECK(helix::unresolved_tools_in(ctx).empty());
    process_lvgl(100);
}
