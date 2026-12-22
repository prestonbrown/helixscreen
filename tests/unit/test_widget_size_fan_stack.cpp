// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_fan_stack.cpp
 * @brief fan_stack picks fonts, names and arrangement from physical pixels, not colspan/rowspan.
 */

#include "ui_fonts.h"
#include "ui_icon_codepoints.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "panel_widget_size.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/fan_stack_widget.h"
#include "system_settings_manager.h"
#include "ui/fan_spin_animation.h"

#include <array>
#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::widget_size;

// Width alone picks the form: a one-row cell on Large and XLarge clears h_tall(), and full
// names do not fit that width.
TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack labels/names follow pixels, not spans",
                 "[widget_size][fan_stack]") {
    require_font_tokens_distinct();
    PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());

    struct Row {
        const char* name;
        int colspan, rowspan, width, height;
        bool words; // resolved names and the larger fonts
    };
    const Row rows[] = {
        // rowspan stays at one cell: the icon-above layout is span-gated on purpose.
        {"big span, small box", 4, 2, w_normal() - 1, h_tall() - 1, false},
        {"width alone", 1, 1, w_normal(), h_tall() - 1, true},
        {"large 1x1, height alone", 1, 1, 107, 141, false},
        {"xlarge 1x1", 1, 1, 134, 169, false},
        {"micro 1x2", 1, 2, 70, 131, false},
    };
    // No fans are discovered here, so a bigger row reads the fallback role words.
    const std::array<const char*, 3> fans{"part", "hotend", "aux"};
    const std::array<const char*, 3> letters{"P", "H", "A"};
    const std::array<const char*, 3> words{"Part", "Hotend", "Aux"};
    for (const Row& row : rows) {
        INFO(row.name);
        h.resize(row.colspan, row.rowspan, row.width, row.height);
        process_lvgl(30);
        for (size_t i = 0; i < fans.size(); ++i) {
            const std::string p = std::string("fan_stack_") + fans[i];
            CAPTURE(p);
            lv_obj_t* speed = h.child((p + "_speed").c_str());
            lv_obj_t* name = h.child((p + "_name").c_str());
            lv_obj_t* icon = h.child((p + "_icon").c_str());
            REQUIRE(speed != nullptr);
            REQUIRE(name != nullptr);
            REQUIRE(icon != nullptr);
            const lv_font_t* font = theme_manager_get_font(row.words ? "font_small" : "font_xs");
            CHECK(lv_obj_get_style_text_font(speed, LV_PART_MAIN) == font);
            CHECK(lv_obj_get_style_text_font(name, LV_PART_MAIN) == font);
            CHECK(std::string(lv_label_get_text(name)) == lv_tr(row.words ? words[i] : letters[i]));
            CHECK(lv_obj_get_style_text_font(icon, LV_PART_MAIN) ==
                  (row.words ? &mdi_icons_24 : &mdi_icons_16));
        }
        // Rows level to the widest and left-align within the block at both tiers.
        CHECK(lv_obj_get_style_flex_main_place(h.child("fan_stack_part_row"), LV_PART_MAIN) ==
              LV_FLEX_ALIGN_START);
    }
}

// All three icons share one x at every tier though the rows hold different-width text, and each
// speed label reserves the widest reading ("100%") so a later ramp does not outgrow its row.
TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack icons line up one under the other",
                 "[widget_size][fan_stack]") {
    require_font_tokens_distinct();

    // Real fans so all three rows stay visible and the roles resolve. The
    // bare `fan` object maps to "Part Cooling Fan" (device_display_name.cpp
    // kDirectMappings) — same trio as the fit-the-cell case below.
    state().fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "fan_generic chamber_circulation"});
    state().fan_state().update_fan_speed("fan", 0.35);
    helix::ui::UpdateQueue::instance().drain();

    PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());

    lv_obj_t* part_icon = h.child("fan_stack_part_icon");
    lv_obj_t* hotend_icon = h.child("fan_stack_hotend_icon");
    lv_obj_t* aux_icon = h.child("fan_stack_aux_icon");
    REQUIRE(part_icon != nullptr);
    REQUIRE(hotend_icon != nullptr);
    REQUIRE(aux_icon != nullptr);
    REQUIRE(!lv_obj_is_hidden(h.child("fan_stack_aux_row")));

    // --- Compact tier: one shared left edge despite "35%" vs "0%" rows. ---
    h.resize(1, 1, w_normal() - 1, h_tall() - 1);
    process_lvgl(30);

    CHECK(lv_obj_get_x(part_icon) == lv_obj_get_x(hotend_icon));
    CHECK(lv_obj_get_x(part_icon) == lv_obj_get_x(aux_icon));

    // Speeds justify against the shared right edge: right-aligned inside
    // their reserved boxes, so a "0%" row ends where the "100%" row does
    // and the leveled block reads as justified, not left-packed.
    lv_obj_t* part_speed = h.child("fan_stack_part_speed");
    lv_obj_t* hotend_speed = h.child("fan_stack_hotend_speed");
    REQUIRE(part_speed != nullptr);
    CHECK(lv_obj_get_style_text_align(part_speed, LV_PART_MAIN) == LV_TEXT_ALIGN_RIGHT);
    // The name column is leveled too, so the speed boxes share one x (and
    // with equal reserved widths, one right edge) — without it the P/H/C
    // advance-width differences rag the speed column by a pixel or two.
    REQUIRE(hotend_speed != nullptr);
    CHECK(lv_obj_get_x(part_speed) == lv_obj_get_x(hotend_speed));

    // --- Speed ramp after layout: "0%" -> "100%" must fit the fixed row. ---
    state().fan_state().update_fan_speed("heater_fan hotend_fan", 1.0);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(30);

    lv_obj_t* hotend_row = h.child("fan_stack_hotend_row");
    REQUIRE(hotend_row != nullptr);
    CHECK(lv_obj_get_x(hotend_speed) + lv_obj_get_width(hotend_speed) <=
          lv_obj_get_width(hotend_row));

    // --- Bigger tier: same shared edge with resolved display names. ---
    h.resize(1, 1, w_normal(), h_tall() - 1);
    process_lvgl(30);

    CHECK(lv_obj_get_x(part_icon) == lv_obj_get_x(hotend_icon));
    CHECK(lv_obj_get_x(part_icon) == lv_obj_get_x(aux_icon));
}

/**
 * Beside the glyph, a resolved name is chosen only when it fits beside the glyph
 * and the widest speed, measured in the font it is drawn in, in every language.
 *
 * A three-track tile on a 480x320 panel clears the width band, so the band alone
 * picked "Part Cooling Fan" and the row pushed its "0%" past the tile's edge.
 */
TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan_stack names beside the glyph fit a three-track tile in long languages",
                 "[widget_size][fan_stack][i18n]") {
    require_font_tokens_distinct();

    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    state().fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "fan_generic chamber_circulation"});
    helix::ui::UpdateQueue::instance().drain();

    ScopedResolution res(disp, 480, 320);
    theme_manager_refresh_layout_constants(disp);

    // The tile the U1's home page gives fan_stack: three tracks by one cell.
    constexpr int kWidthPx = 120;
    constexpr int kHeightPx = 76;
    auto& settings = SystemSettingsManager::instance();
    // Spanish has the longest names, Russian the widest glyphs.
    for (const char* lang : {"es", "ru"}) {
        settings.set_language(lang);
        helix::ui::UpdateQueue::instance().drain_until_empty();

        PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());
        h.resize(3, 2, kWidthPx, kHeightPx);
        process_lvgl(30);

        const int cell_w = lv_obj_get_content_width(h.root());
        for (const char* rn : {"fan_stack_part_row", "fan_stack_hotend_row", "fan_stack_aux_row"}) {
            lv_obj_t* row = h.child(rn);
            REQUIRE(row != nullptr);
            if (lv_obj_is_hidden(row))
                continue;
            INFO(lang << ": " << rn << " " << lv_obj_get_width(row) << "px in a " << cell_w
                      << "px cell, part name '" << lv_label_get_text(h.child("fan_stack_part_name"))
                      << "'");
            CHECK(lv_obj_get_width(row) <= cell_w);
        }
    }
    settings.set_language("en");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    theme_manager_refresh_layout_constants(disp);
}

TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack names follow fans discovered after it was sized",
                 "[widget_size][fan_stack]") {
    // Sized before any fan is known, the rows read the role words. Discovery then
    // resolves the names and shows the aux row; the stack lays itself out again
    // for them rather than keeping the words it measured before.
    state().fan_state().init_fans({});
    helix::ui::UpdateQueue::instance().drain();

    PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());
    h.resize(2, 2, 300, 112); // beside the glyph, wide enough for full names
    process_lvgl(30);
    REQUIRE(lv_obj_is_hidden(h.child("fan_stack_aux_row")));

    state().fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "fan_generic chamber_circulation"});
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(30);

    REQUIRE_FALSE(lv_obj_is_hidden(h.child("fan_stack_aux_row")));
    CHECK(std::string(lv_label_get_text(h.child("fan_stack_part_name"))) == "Part Cooling Fan");
    const int cell_w = lv_obj_get_content_width(h.root());
    for (const char* rn : {"fan_stack_part_row", "fan_stack_hotend_row", "fan_stack_aux_row"}) {
        INFO(rn);
        CHECK(lv_obj_get_width(h.child(rn)) <= cell_w);
    }
}

// The icon-above layout (stacked_row_layout.h): name and speed stay one line under the glyph,
// and the name gets a measured ladder, since the width band only answers for beside the glyph.
TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack stacks icons above name+speed only when it fits",
                 "[widget_size][fan_stack][panel_widget]") {
    PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());

    lv_obj_t* part_row = h.child("fan_stack_part_row");
    lv_obj_t* part_icon = h.child("fan_stack_part_icon");
    lv_obj_t* part_value = h.child("fan_stack_part_value");
    lv_obj_t* part_name = h.child("fan_stack_part_name");
    lv_obj_t* part_speed = h.child("fan_stack_part_speed");
    REQUIRE(part_row != nullptr);
    REQUIRE(part_icon != nullptr);
    REQUIRE(part_value != nullptr);
    REQUIRE(part_name != nullptr);
    REQUIRE(part_speed != nullptr);

    // The name and speed share one inner row in both layouts. Assert it here
    // once: everything below reasons about `part_value` as a single block.
    REQUIRE(lv_obj_get_parent(part_name) == part_value);
    REQUIRE(lv_obj_get_parent(part_speed) == part_value);
    REQUIRE(lv_obj_get_parent(part_value) == part_row);

    auto name_and_speed_share_a_line = [&]() {
        // Vertical overlap, and the name to the left of the speed.
        return lv_obj_get_y(part_name) < lv_obj_get_y(part_speed) + lv_obj_get_height(part_speed) &&
               lv_obj_get_y(part_speed) < lv_obj_get_y(part_name) + lv_obj_get_height(part_name) &&
               lv_obj_get_x(part_name) < lv_obj_get_x(part_speed);
    };

    // One authored cell: compact rows, however tall the cell is.
    h.resize(2, 2, w_normal() - 1, 400);
    process_lvgl(30);
    CHECK(lv_obj_get_style_flex_flow(part_row, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
    CHECK(lv_obj_get_x(part_icon) + lv_obj_get_width(part_icon) <= lv_obj_get_x(part_value));
    CHECK(name_and_speed_share_a_line());

    auto speed_over_name_beside_glyph = [&]() {
        return lv_obj_get_style_flex_flow(part_row, LV_PART_MAIN) == LV_FLEX_FLOW_ROW &&
               lv_obj_get_x(part_icon) + lv_obj_get_width(part_icon) <= lv_obj_get_x(part_value) &&
               lv_obj_get_y(part_speed) + lv_obj_get_height(part_speed) <= lv_obj_get_y(part_name);
    };

    // Taller than a cell, with room beside the glyph: each fan is a line with
    // the heading-size speed over its name, right of the glyph (Rows). The
    // name has its own line, so it is a word although the column is BELOW
    // w_normal(), where the width band alone would force the single letter.
    h.resize(2, 4, w_normal() - 1, 400);
    process_lvgl(30);
    CHECK(speed_over_name_beside_glyph());
    CHECK(lv_obj_get_style_text_font(part_speed, LV_PART_MAIN) ==
          theme_manager_get_font("font_heading"));
    CHECK(std::string(lv_label_get_text(part_name)) != lv_tr("P"));

    // Too narrow for that line: the glyph moves above the name+speed pair,
    // which stays one line, and a column with no room for any word falls back
    // to the single letter rather than overflowing.
    h.resize(2, 4, 40, 400);
    process_lvgl(30);
    CHECK(lv_obj_get_style_flex_flow(part_row, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
    CHECK(lv_obj_get_y(part_icon) + lv_obj_get_height(part_icon) <= lv_obj_get_y(part_value));
    CHECK(lv_obj_get_style_text_font(part_speed, LV_PART_MAIN) ==
          theme_manager_get_font("font_body"));
    CHECK(name_and_speed_share_a_line());
    CHECK(std::string(lv_label_get_text(part_name)) == lv_tr("P"));

    // Every visible row uses the SAME form, at every width. Picking each row's
    // own longest-that-fits would render "Part / Hotend / C", which reads as a
    // rendering fault rather than a deliberate abbreviation. "Hotend" is the
    // longer of the two visible short words, so the pair disagreeing is
    // exactly the failure this sweeps for.
    lv_obj_t* hotend_name = h.child("fan_stack_hotend_name");
    REQUIRE(hotend_name != nullptr);
    for (int w = 30; w <= w_normal() + 60; w += 7) {
        h.resize(2, 4, w, 400);
        process_lvgl(30);
        const bool part_is_letter = std::string(lv_label_get_text(part_name)) == lv_tr("P");
        const bool hotend_is_letter = std::string(lv_label_get_text(hotend_name)) == lv_tr("H");
        INFO("width " << w << ": part '" << lv_label_get_text(part_name) << "', hotend '"
                      << lv_label_get_text(hotend_name) << "'");
        CHECK(part_is_letter == hotend_is_letter);
    }

    // Taller than a cell but with nowhere to put the second line: compact
    // rows, fully restored rather than left half-converted.
    h.resize(2, 4, w_normal() - 1, 40);
    process_lvgl(30);
    CHECK(lv_obj_get_style_flex_flow(part_row, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
    CHECK(lv_obj_get_x(part_icon) + lv_obj_get_width(part_icon) <= lv_obj_get_x(part_value));
    CHECK(lv_obj_get_style_text_font(part_speed, LV_PART_MAIN) ==
          theme_manager_get_font("font_xs"));
}

// A box wider than a cell puts one fan per column, glyph over name and speed,
// instead of leaving the width empty (prestonbrown/helixscreen#2198).
TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan_stack at 2x1 lays the fans side by side, spinning a bigger glyph",
                 "[widget_size][fan_stack][wide]") {
    require_font_tokens_distinct();
    auto& display = helix::DisplaySettingsManager::instance();
    // Restores the setting on every exit, including a failed REQUIRE.
    struct AnimationsGuard {
        helix::DisplaySettingsManager& display;
        bool previous;
        ~AnimationsGuard() {
            display.set_animations_enabled(previous);
        }
    } animations_guard{display, display.get_animations_enabled()};
    display.set_animations_enabled(true);
    state().fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "fan_generic chamber_circulation"});
    state().fan_state().update_fan_speed("fan", 0.35);
    helix::ui::UpdateQueue::instance().drain();

    PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());
    h.widget().on_activate();
    lv_obj_t* part_row = h.child("fan_stack_part_row");
    lv_obj_t* hotend_row = h.child("fan_stack_hotend_row");
    lv_obj_t* aux_row = h.child("fan_stack_aux_row");
    lv_obj_t* part_icon = h.child("fan_stack_part_icon");
    lv_obj_t* part_value = h.child("fan_stack_part_value");
    lv_obj_t* hotend_value = h.child("fan_stack_hotend_value");
    lv_obj_t* aux_value = h.child("fan_stack_aux_value");
    REQUIRE(part_row != nullptr);
    REQUIRE(!lv_obj_is_hidden(aux_row));

    // 2x1 cells = 4x2 tracks.
    h.resize(4, 2, 2 * w_normal() + 40, 4 * h_tall() / 3);
    process_lvgl(30);
    lv_obj_update_layout(h.root());

    CHECK(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
    CHECK(lv_obj_get_y(part_row) == lv_obj_get_y(hotend_row));
    CHECK(lv_obj_get_y(hotend_row) == lv_obj_get_y(aux_row));
    CHECK(lv_obj_get_x(part_row) + lv_obj_get_width(part_row) <= lv_obj_get_x(hotend_row));
    CHECK(lv_obj_get_x(hotend_row) + lv_obj_get_width(hotend_row) <= lv_obj_get_x(aux_row));
    CHECK(lv_obj_get_x(aux_row) + lv_obj_get_width(aux_row) <= lv_obj_get_width(h.root()));

    // Glyph over a large speed over a small name, each pair inside its own column.
    lv_obj_t* part_speed = h.child("fan_stack_part_speed");
    lv_obj_t* part_name = h.child("fan_stack_part_name");
    CHECK(lv_obj_get_y(part_icon) + lv_obj_get_height(part_icon) <= lv_obj_get_y(part_value));
    CHECK(lv_obj_get_y(part_speed) + lv_obj_get_height(part_speed) <= lv_obj_get_y(part_name));
    CHECK(lv_obj_get_style_text_font(part_speed, LV_PART_MAIN)->line_height >
          lv_obj_get_style_text_font(part_name, LV_PART_MAIN)->line_height);
    for (lv_obj_t* value : {part_value, hotend_value, aux_value}) {
        lv_obj_t* col = lv_obj_get_parent(value);
        CHECK(lv_obj_get_x(value) >= 0);
        CHECK(lv_obj_get_x(value) + lv_obj_get_width(value) <= lv_obj_get_width(col));
    }

    // Larger than the 24px glyph the stacked rows use, spinning about its own center
    // and centered in its column so the spin stays inside it.
    CHECK(lv_obj_get_style_text_font(part_icon, LV_PART_MAIN)->line_height >
          mdi_icons_24.line_height);
    CHECK(lv_anim_get(part_icon, helix::ui::fan_spin_anim_cb) != nullptr);
    CHECK(lv_obj_get_style_transform_pivot_x(part_icon, LV_PART_MAIN) == LV_PCT(50));
    CHECK(lv_obj_get_style_transform_pivot_y(part_icon, LV_PART_MAIN) == LV_PCT(50));
    const int icon_mid = lv_obj_get_x(part_icon) + lv_obj_get_width(part_icon) / 2;
    CHECK(std::abs(icon_mid - lv_obj_get_width(part_row) / 2) <= 2);

    // One cell again: rows stack in a column.
    h.resize(2, 2, w_normal() - 1, h_tall() - 1);
    process_lvgl(30);
    CHECK(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
    CHECK(lv_obj_get_y(part_row) < lv_obj_get_y(hotend_row));
}

namespace {

// The real 1x2 grants: one cell wide, two tall.
struct TallBox {
    const char* name;
    int32_t hor;
    int32_t ver;
    UiBreakpoint bp;
    int width_px;
    int height_px;
};
constexpr TallBox kTallBoxes[] = {
    {"800x480 1x2", 800, 480, UiBreakpoint::Medium, 115, 231},
    {"480x272 1x2", 480, 272, UiBreakpoint::Micro, 70, 130},
};

// @p child lies inside @p root's content box on both axes.
bool inside_content(lv_obj_t* root, lv_obj_t* child) {
    lv_area_t box;
    lv_obj_get_content_coords(root, &box);
    lv_area_t c;
    lv_obj_get_coords(child, &c);
    return c.x1 >= box.x1 && c.x2 <= box.x2 && c.y1 >= box.y1 && c.y2 <= box.y2;
}

void init_three_fans(PrinterState& ps) {
    ps.fan_state().init_fans({"fan", "heater_fan hotend_fan", "fan_generic nevermore"});
    ps.fan_state().update_fan_speed("fan", 1.0);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

// One cell wide and two tall: each fan is a line of its own, the glyph at the
// left and the large percentage beside it with the fan's word under it.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan_stack at 1x2 puts each fan's speed and name beside its glyph",
                 "[widget_size][fan_stack][tall]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    init_three_fans(state());

    for (const auto& c : kTallBoxes) {
        ScopedResolution res(disp, c.hor, c.ver);
        helix::test::ScopedBreakpoint bp(c.bp);
        theme_manager_refresh_layout_constants(disp);
        INFO(c.name);

        PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());
        h.resize(2, 4, c.width_px, c.height_px);
        process_lvgl(30);
        lv_obj_update_layout(h.root());

        REQUIRE(lv_obj_get_style_flex_flow(h.root(), LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
        int prev_bottom = -1;
        int glyph_x = -1;
        int rows_gap = -1;
        for (const char* role : {"part", "hotend", "aux"}) {
            const std::string p = std::string("fan_stack_") + role;
            lv_obj_t* row = h.child((p + "_row").c_str());
            lv_obj_t* icon = h.child((p + "_icon").c_str());
            lv_obj_t* value = h.child((p + "_value").c_str());
            lv_obj_t* speed = h.child((p + "_speed").c_str());
            lv_obj_t* name = h.child((p + "_name").c_str());
            REQUIRE(name != nullptr);
            REQUIRE(!lv_obj_is_hidden(row));
            INFO(role << " name '" << lv_label_get_text(name) << "' speed '"
                      << lv_label_get_text(speed) << "'");

            CHECK(lv_obj_get_style_flex_flow(row, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
            CHECK(lv_obj_get_y(row) > prev_bottom);
            prev_bottom = lv_obj_get_y(row) + lv_obj_get_height(row);

            lv_area_t ic, val, sp, nm;
            lv_obj_get_coords(icon, &ic);
            lv_obj_get_coords(value, &val);
            lv_obj_get_coords(speed, &sp);
            lv_obj_get_coords(name, &nm);
            // Glyph left of the pair, the speed over the name, both starting
            // at one x.
            CHECK(ic.x2 < val.x1);
            CHECK(sp.y2 < nm.y1);
            CHECK(sp.x1 == nm.x1);
            CHECK(lv_obj_get_style_text_font(speed, LV_PART_MAIN)->line_height >
                  lv_obj_get_style_text_font(name, LV_PART_MAIN)->line_height);
            // A word, never the single letter.
            CHECK(std::strlen(lv_label_get_text(name)) > 1);
            if (glyph_x < 0)
                glyph_x = ic.x1;
            CHECK(ic.x1 == glyph_x);

            for (lv_obj_t* part : {row, icon, speed, name})
                CHECK(inside_content(h.root(), part));
            rows_gap = val.x1 - ic.x2 - 1;
        }

        // One cell of the same width: the glyph sits the same gap from its name.
        h.resize(2, 2, c.width_px, c.height_px / 2);
        process_lvgl(30);
        lv_obj_update_layout(h.root());
        lv_area_t ic, val;
        lv_obj_get_coords(h.child("fan_stack_part_icon"), &ic);
        lv_obj_get_coords(h.child("fan_stack_part_value"), &val);
        const int cell_gap = val.x1 - ic.x2 - 1;
        CHECK(rows_gap == cell_gap);
        // The beside gap is the stack's space_xs, which the styles resolve at
        // load: the 800x480 value under this test's theme.
        if (c.bp == UiBreakpoint::Medium)
            CHECK(cell_gap == theme_manager_get_spacing("space_xs"));
    }
    theme_manager_refresh_layout_constants(disp);
}

// The grid announces a new size before laying the tile out again, so the
// widget's own content box still holds the previous size while it decides.
TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack lays a resize out for the new box, not the last one",
                 "[widget_size][fan_stack][tall]") {
    init_three_fans(state());

    auto names_after = [&](std::vector<std::array<int, 4>> sizes) {
        PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());
        for (const auto& [cs, rs, w, ht] : sizes) {
            // The manager's order: size the tile and announce it, no layout between.
            lv_obj_set_size(h.root(), w, ht);
            h.widget().notify_size_changed(cs, rs, w, ht);
            process_lvgl(30);
        }
        lv_obj_update_layout(h.root());
        std::string names;
        for (const char* n :
             {"fan_stack_part_name", "fan_stack_hotend_name", "fan_stack_aux_name"}) {
            lv_obj_t* lbl = h.child(n);
            names += std::string(lv_label_get_text(lbl)) + "|";
            lv_obj_t* value = lv_obj_get_parent(lbl);
            INFO(n << " '" << lv_label_get_text(lbl) << "' value w " << lv_obj_get_width(value));
            CHECK(inside_content(h.root(), value));
        }
        return names;
    };

    const std::array<int, 4> one_by_two{2, 4, 115, 231};
    const std::array<int, 4> two_by_two{4, 4, 234, 231};
    const std::array<int, 4> two_by_one{4, 2, 234, 113};
    const std::array<int, 4> one_by_one{2, 2, 115, 113};

    const std::string fresh_tall = names_after({one_by_two});
    CHECK(names_after({two_by_two, one_by_two}) == fresh_tall);
    CHECK(names_after({one_by_one, one_by_two}) == fresh_tall);

    const std::string fresh_wide = names_after({two_by_one});
    CHECK(names_after({one_by_two, two_by_one}) == fresh_wide);
}

TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack draws the icon its configure card picked",
                 "[fan_stack][icons]") {
    const std::string flash = helix::ui::icon::lookup_codepoint("flash");
    const std::string fan = helix::ui::icon::lookup_codepoint("fan");
    PanelWidgetHarness<FanStackWidget> stack(test_screen(), HarnessConfig{{{"icon", "flash"}}},
                                             "fan_stack", state());
    for (const char* name :
         {"fan_stack_part_icon", "fan_stack_hotend_icon", "fan_stack_aux_icon"}) {
        CAPTURE(name);
        REQUIRE(stack.child(name));
        CHECK(std::string(lv_label_get_text(stack.child(name))) == flash);
    }

    PanelWidgetHarness<FanStackWidget> carousel(
        test_screen(), HarnessConfig{{{"display_mode", "carousel"}, {"icon", "flash"}}},
        "fan_stack", state());
    REQUIRE(carousel.child("fan_icon"));
    CHECK(std::string(lv_label_get_text(carousel.child("fan_icon"))) == flash);

    // An icon that cannot draw leaves the fan glyph.
    PanelWidgetHarness<FanStackWidget> gone(
        test_screen(), HarnessConfig{{{"icon", "custom:not_there"}}}, "fan_stack", state());
    CHECK(std::string(lv_label_get_text(gone.child("fan_stack_part_icon"))) == fan);
}

// A fan icon spinning under an overlay, or on a page that is not showing,
// repaints every frame for nothing (prestonbrown/helixscreen#2374).
TEST_CASE_METHOD(LVGLUITestFixture, "fan_stack: the spin runs only while the tile is on screen",
                 "[fan_stack][animations]") {
    auto& display = helix::DisplaySettingsManager::instance();
    struct AnimationsGuard {
        helix::DisplaySettingsManager& display;
        bool previous;
        ~AnimationsGuard() {
            display.set_animations_enabled(previous);
        }
    } animations_guard{display, display.get_animations_enabled()};
    display.set_animations_enabled(true);

    state().fan_state().init_fans(
        {"fan", "heater_fan hotend_fan", "fan_generic chamber_circulation"});
    state().fan_state().update_fan_speed("fan", 0.35);
    helix::ui::UpdateQueue::instance().drain();

    PanelWidgetHarness<FanStackWidget> h(test_screen(), "fan_stack", state());
    lv_obj_t* icon = h.child("fan_stack_part_icon");
    REQUIRE(icon != nullptr);
    process_lvgl(30);

    // Not yet shown: a tile on another home page never spins.
    CHECK(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) == nullptr);

    h.widget().on_activate();
    CHECK(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) != nullptr);

    // An overlay covers Home; the fan keeps turning on the printer.
    h.widget().on_deactivate();
    CHECK(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) == nullptr);
    state().fan_state().update_fan_speed("fan", 0.60);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) == nullptr);

    h.widget().on_activate();
    CHECK(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) != nullptr);
}
