// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"
#include "ui_button.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/label_fits.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/scoped_int_subject.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// One landscape size: the card as filament_panel.xml sizes it there (the
/// right column's width, and the height the column leaves under Material), the
/// least row height it passes, and where the layout puts Purge and Clean.
struct OpsSize {
    const char* what;
    int32_t screen_w;
    int32_t screen_h;
    const char* width;
    const char* height;
    const char* row_height;
    bool three_rows; ///< Purge and Clean share a row of their own
    bool icons;      ///< the action buttons are wide enough to show an icon beside the label
    /// The row Extrude and Retract stand in: after the lengths, or beside Purge and Clean
    /// where the lengths take their row's width.
    const char* arrows_row;
};

constexpr OpsSize kSizes[] = {
    {"800x480", 800, 480, "413", "287", "52", true, true, "extrude_block"},
    {"480x400", 480, 400, "238", "230", "48", true, false, "purge_clean_row"},
    {"480x320", 480, 320, "243", "192", "40", true, false, "extrude_block"},
    {"480x272", 480, 272, "250", "144", "26", false, false, "extrude_block"},
};

lv_obj_t* require_named(lv_obj_t* card, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(card, name);
    REQUIRE(obj != nullptr);
    return obj;
}

/// Whether @p obj sits inside the card's row named @p row.
bool in_row(lv_obj_t* obj, lv_obj_t* card, const char* row) {
    lv_obj_t* r = require_named(card, row);
    for (lv_obj_t* p = lv_obj_get_parent(obj); p != nullptr && p != card;
         p = lv_obj_get_parent(p)) {
        if (p == r) {
            return true;
        }
    }
    return false;
}

} // namespace

// Each landscape size has its own arrangement: three rows where the column has
// the height, and at 480x272 two, with Clean beside the speed. Every control
// stays inside the card, no shorter than the row height asked for, with its
// label whole.
TEST_CASE_METHOD(LVGLUITestFixture, "Operations controls fit the card at each landscape size",
                 "[filament][layout]") {
    helix::test::ScopedIntSubject clean_shown("filament_clean_nozzle_shown", 1);
    helix::test::ScopedIntSubject single_head("target_tool_multi_head", 0);
    for (const OpsSize& s : kSizes) {
        INFO(s.what);
        helix::test::ScopedGeometry screen(s.screen_w, s.screen_h);
        const char* attrs[] = {"row_height", s.row_height, "length_height", "40",   "width",
                               s.width,      "height",     s.height,        nullptr};
        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "filament_operations_group", attrs));
        REQUIRE(card != nullptr);
        lv_obj_update_layout(test_screen());

        lv_obj_t* purge = require_named(card, "btn_purge");
        lv_obj_t* clean = require_named(card, "btn_clean_nozzle");
        CHECK(in_row(purge, card, "purge_clean_row") == s.three_rows);
        CHECK(in_row(purge, card, "filament_change_row") == !s.three_rows);
        CHECK(in_row(clean, card, "purge_clean_row") == s.three_rows);
        CHECK(in_row(clean, card, "operations_heading_row") == !s.three_rows);
        CHECK(lv_obj_is_hidden(require_named(card, "purge_clean_row")) == !s.three_rows);

        const int min_h = std::stoi(s.row_height);
        lv_area_t c;
        lv_obj_get_content_coords(card, &c);
        for (const char* name : {"btn_load", "btn_unload", "btn_purge", "btn_clean_nozzle",
                                 "extrude_length_0", "extrude_length_1", "extrude_length_2",
                                 "btn_extrude", "btn_retract", "extrude_speed_dropdown"}) {
            INFO(name);
            lv_obj_t* obj = require_named(card, name);
            REQUIRE_FALSE(lv_obj_is_hidden(obj));
            lv_area_t a;
            lv_obj_get_coords(obj, &a);
            CHECK(a.x1 >= c.x1);
            CHECK(a.x2 <= c.x2);
            CHECK(a.y1 >= c.y1);
            CHECK(a.y2 <= c.y2);
            // The speed, and Clean beside it, are as tall as the heading allows.
            const bool in_heading = in_row(obj, card, "operations_heading_row");
            CHECK(lv_area_get_height(&a) >= (in_heading ? 40 : min_h));
        }
        const bool arrows_beside_purge = std::string(s.arrows_row) == "purge_clean_row";
        for (const char* name : {"btn_load", "btn_unload", "btn_purge", "btn_clean_nozzle"}) {
            lv_obj_t* btn = require_named(card, name);
            // Purge and Clean beside Extrude/Retract keep their glyphs alone.
            const bool glyph_only = arrows_beside_purge && in_row(btn, card, "purge_clean_row");
            if (glyph_only) {
                CHECK(lv_obj_is_hidden(ui_button_get_label(btn)));
                CHECK_FALSE(lv_obj_is_hidden(ui_button_get_icon(btn)));
                continue;
            }
            helix::test::require_label_fits(ui_button_get_label(btn),
                                            std::string(s.what) + " " + name);
            if (std::string(name) != "btn_clean_nozzle" || s.three_rows) {
                lv_obj_t* icon = ui_button_get_icon(btn);
                REQUIRE(icon != nullptr);
                // The icon shows only where it fits beside the label, never
                // above it; where it does not fit the label stands alone.
                if (!lv_obj_is_hidden(icon)) {
                    lv_area_t ia;
                    lv_area_t la;
                    lv_obj_get_coords(icon, &ia);
                    lv_obj_get_coords(ui_button_get_label(btn), &la);
                    CHECK(ia.x2 < la.x1);
                    CHECK(ia.y1 < la.y2);
                    CHECK(ia.y2 > la.y1);
                } else {
                    CHECK_FALSE(s.icons);
                }
                if (s.icons) {
                    CHECK_FALSE(lv_obj_is_hidden(icon));
                }
            }
        }
        // Every length chip is at least as wide as the row is tall, and a
        // touch target wide where the column has the width (the narrow columns
        // have no room for five controls of 48 px).
        const char* touch_c = lv_xml_get_const(nullptr, "touch_target_min");
        REQUIRE(touch_c != nullptr);
        const int touch_w = std::stoi(touch_c);
        for (const char* name : {"extrude_length_0", "extrude_length_1", "extrude_length_2"}) {
            INFO(name);
            lv_obj_t* chip = require_named(card, name);
            CHECK(lv_obj_get_width(chip) >= min_h);
            if (s.icons) {
                CHECK(lv_obj_get_width(chip) >= touch_w);
            }
            helix::test::require_label_fits(ui_button_get_label(chip),
                                            std::string(s.what) + " " + name);
        }
        // The lengths, then Extrude and Retract in their own row, sit inside
        // their row, in order, without overlapping each other or the toolhead
        // drawing beside the rows.
        CHECK(in_row(require_named(card, "btn_extrude"), card, s.arrows_row));
        CHECK(in_row(require_named(card, "btn_retract"), card, s.arrows_row));
        {
            lv_area_t glyph;
            lv_obj_get_coords(require_named(card, "filament_motion_glyph"), &glyph);
            // The lengths with their unit label stay inside their row.
            lv_area_t lengths;
            lv_area_t lengths_row;
            lv_obj_get_coords(require_named(card, "extrude_length_choices"), &lengths);
            lv_obj_get_coords(require_named(card, "extrude_block"), &lengths_row);
            CHECK(lengths.x2 <= lengths_row.x2);
            CHECK(lengths.x2 < glyph.x1);
            const char* order[] = {"extrude_length_0", "extrude_length_1", "extrude_length_2",
                                   "btn_extrude", "btn_retract"};
            int32_t prev_x2 = INT32_MIN;
            const char* prev_row = nullptr;
            for (const char* name : order) {
                INFO(name);
                lv_obj_t* obj = require_named(card, name);
                const char* row_name =
                    in_row(obj, card, "extrude_block") ? "extrude_block" : s.arrows_row;
                lv_area_t row;
                lv_obj_get_coords(require_named(card, row_name), &row);
                if (row_name != prev_row)
                    prev_x2 = row.x1 - 1;
                lv_area_t a;
                lv_obj_get_coords(obj, &a);
                CHECK(a.x1 >= row.x1);
                CHECK(a.x2 <= row.x2);
                CHECK(a.x1 > prev_x2);
                CHECK(a.x2 < glyph.x1);
                prev_x2 = a.x2;
                prev_row = row_name;
            }
        }
        // Extrude and Retract take what the chips leave and keep their arrows;
        // the label shows only where it fits beside the arrow.
        for (const char* name : {"btn_extrude", "btn_retract"}) {
            lv_obj_t* btn = require_named(card, name);
            INFO(name);
            lv_obj_t* icon = ui_button_get_icon(btn);
            REQUIRE_FALSE(lv_obj_is_hidden(icon));
            lv_obj_t* label = ui_button_get_label(btn);
            if (!lv_obj_is_hidden(label)) {
                helix::test::require_label_fits(label, std::string(s.what) + " " + name);
                lv_area_t ia;
                lv_area_t la;
                lv_obj_get_coords(icon, &ia);
                lv_obj_get_coords(label, &la);
                CHECK(ia.x2 < la.x1);
            }
            lv_area_t ba;
            lv_obj_get_coords(btn, &ba);
            lv_area_t ic;
            lv_obj_get_coords(icon, &ic);
            CHECK(ic.x1 >= ba.x1);
            CHECK(ic.x2 <= ba.x2);
        }
        lv_obj_delete(card);
    }
}

// A 480x272 toolchanger has no heading (Pick up / Park and the speed sit beside
// the heads), so Clean stays in the first row.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Operations keeps Clean in the first row on a 480x272 toolchanger",
                 "[filament][layout]") {
    helix::test::ScopedIntSubject clean_shown("filament_clean_nozzle_shown", 1);
    helix::test::ScopedIntSubject multi_head("target_tool_multi_head", 1);
    helix::test::ScopedGeometry screen(480, 272);
    const char* attrs[] = {"row_height", "26",     "length_height", "40",   "width",
                           "250",        "height", "144",           nullptr};
    lv_obj_t* card =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_operations_group", attrs));
    REQUIRE(card != nullptr);
    lv_obj_update_layout(test_screen());
    CHECK(in_row(require_named(card, "btn_clean_nozzle"), card, "filament_change_row"));
    CHECK(in_row(require_named(card, "extrude_speed_dropdown"), card, "tool_card_row"));
    lv_obj_delete(card);
}

// Pick up and Park show their glyph alone where the heads crowd the tool row:
// any row of heads below 800x480 but an ultrawide's, more than four at 800x480,
// more than six above it. Alone, the button is no
// wider than its glyph and padding, at least a touch target, and gives the cells
// the label's width; the label keeps its
// text, so the button still names its action.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Pick up and Park show their glyph alone where the heads crowd the tool row",
                 "[filament][layout]") {
    helix::test::ScopedIntSubject multi_head("target_tool_multi_head", 1);
    struct Case {
        const char* what;
        int32_t w, h;
        const char* card_w;
        const char* card_h;
        int heads;
        int action; ///< filament_target_tool_action: 1 Pick up, 2 Park
        bool glyph_only;
    };
    const Case cases[] = {
        {"800x480 four heads", 800, 480, "413", "287", 4, 2, false},
        {"800x480 five heads", 800, 480, "413", "287", 5, 2, true},
        {"800x480 nine heads, Pick up", 800, 480, "413", "287", 9, 1, true},
        {"480x272 six heads", 480, 272, "250", "144", 6, 2, true},
        {"480x272 two heads", 480, 272, "250", "144", 2, 2, true},
        {"480x400 two heads, Pick up", 480, 400, "238", "230", 2, 1, true},
        {"1920x440 four heads", 1920, 440, "560", "230", 4, 2, false},
        {"1280x720 six heads", 1280, 720, "640", "400", 6, 2, false},
        {"1280x720 seven heads", 1280, 720, "640", "400", 7, 2, true},
    };
    const char* touch_c = lv_xml_get_const(nullptr, "touch_target_min");
    REQUIRE(touch_c != nullptr);
    const int touch_w = std::stoi(touch_c);
    for (const Case& c : cases) {
        INFO(c.what);
        helix::test::ScopedGeometry screen(c.w, c.h);
        helix::test::ScopedIntSubject heads("tool_switcher_heads", c.heads);
        helix::test::ScopedIntSubject action("filament_target_tool_action", c.action);
        const char* attrs[] = {"row_height", "40",     "length_height", "40",   "width",
                               c.card_w,     "height", c.card_h,        nullptr};
        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "filament_operations_group", attrs));
        REQUIRE(card != nullptr);
        lv_obj_update_layout(test_screen());
        lv_obj_t* btn =
            require_named(card, c.action == 1 ? "btn_target_tool_pickup" : "btn_target_tool_park");
        REQUIRE_FALSE(lv_obj_is_hidden(btn));
        lv_obj_t* label = ui_button_get_label(btn);
        CHECK(lv_obj_is_hidden(label) == c.glyph_only);
        CHECK_FALSE(lv_obj_is_hidden(ui_button_get_icon(btn)));
        CHECK(std::string(lv_label_get_text(label)) == (c.action == 1 ? "Pick up" : "Park"));
        if (c.glyph_only) {
            CHECK(lv_obj_get_width(btn) >= touch_w);
            CHECK(lv_obj_get_width(btn) < 112);
        } else {
            CHECK(lv_obj_get_width(btn) >= 112);
            helix::test::require_label_fits(label, c.what);
        }
        lv_obj_delete(card);
    }
}

// Purge, Clean, Extrude and Retract each have a declaration per place. Whichever
// copy a layout builds carries the same disabled rules: Purge while the nozzle is
// too cold, while an operation runs, and with no filament to purge; Clean while
// an operation runs; Extrude and Retract while the nozzle is too cold or an
// operation runs, each alone and both together.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Operations Purge, Clean, Extrude and Retract disable on every copy",
                 "[filament][layout]") {
    helix::test::ScopedIntSubject clean_shown("filament_clean_nozzle_shown", 1);
    helix::test::ScopedIntSubject cold("filament_safety_warning_visible", 0);
    helix::test::ScopedIntSubject busy("filament_operation_in_progress", 0);
    helix::test::ScopedIntSubject nothing_loaded("filament_unload_disabled", 0);

    struct Layout {
        const char* what;
        int32_t w, h;
        const char* card_w;
        const char* card_h;
        int multi_head;
        const char* purge_row;
        const char* clean_row;
        const char* arrows_row;
    };
    const Layout layouts[] = {
        {"800x480", 800, 480, "413", "287", 0, "purge_clean_row", "purge_clean_row",
         "extrude_block"},
        {"480x400", 480, 400, "238", "230", 0, "purge_clean_row", "purge_clean_row",
         "purge_clean_row"},
        {"480x272", 480, 272, "250", "144", 0, "filament_change_row", "operations_heading_row",
         "extrude_block"},
        {"480x272 toolchanger", 480, 272, "250", "144", 1, "filament_change_row",
         "filament_change_row", "extrude_block"},
    };
    for (const Layout& l : layouts) {
        INFO(l.what);
        helix::test::ScopedGeometry screen(l.w, l.h);
        helix::test::ScopedIntSubject heads("target_tool_multi_head", l.multi_head);
        const char* attrs[] = {"row_height", "26",     "length_height", "40",   "width",
                               l.card_w,     "height", l.card_h,        nullptr};
        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "filament_operations_group", attrs));
        REQUIRE(card != nullptr);
        lv_obj_t* purge = require_named(card, "btn_purge");
        lv_obj_t* clean = require_named(card, "btn_clean_nozzle");
        REQUIRE(in_row(purge, card, l.purge_row));
        REQUIRE(in_row(clean, card, l.clean_row));
        lv_obj_t* extrude = require_named(card, "btn_extrude");
        lv_obj_t* retract = require_named(card, "btn_retract");
        REQUIRE(in_row(extrude, card, l.arrows_row));
        REQUIRE(in_row(retract, card, l.arrows_row));

        auto disabled = [](lv_obj_t* o) { return lv_obj_has_state(o, LV_STATE_DISABLED); };
        CHECK_FALSE(disabled(purge));
        CHECK_FALSE(disabled(clean));
        for (const char* gate : {"filament_safety_warning_visible",
                                 "filament_operation_in_progress", "filament_unload_disabled"}) {
            INFO(gate);
            lv_subject_t* s = lv_xml_get_subject(nullptr, gate);
            REQUIRE(s != nullptr);
            lv_subject_set_int(s, 1);
            CHECK(disabled(purge));
            CHECK(disabled(clean) == (std::string(gate) == "filament_operation_in_progress"));
            lv_subject_set_int(s, 0);
            CHECK_FALSE(disabled(purge));
        }
        // Extrude and Retract: each gate alone, then both.
        lv_subject_t* cold_s = lv_xml_get_subject(nullptr, "filament_safety_warning_visible");
        lv_subject_t* busy_s = lv_xml_get_subject(nullptr, "filament_operation_in_progress");
        REQUIRE(cold_s != nullptr);
        REQUIRE(busy_s != nullptr);
        for (const auto [c, b] : {std::pair{0, 0}, {1, 0}, {0, 1}, {1, 1}}) {
            INFO("cold " << c << " busy " << b);
            lv_subject_set_int(cold_s, c);
            lv_subject_set_int(busy_s, b);
            CHECK(disabled(extrude) == (c || b));
            CHECK(disabled(retract) == (c || b));
        }
        lv_subject_set_int(cold_s, 0);
        lv_subject_set_int(busy_s, 0);

        // Cleaning a cold nozzle is valid: with the cold-extrusion cover up,
        // a tap on Clean still reaches it.
        lv_subject_set_int(lv_xml_get_subject(nullptr, "filament_safety_warning_visible"), 1);
        lv_obj_update_layout(test_screen());
        REQUIRE_FALSE(lv_obj_is_hidden(require_named(card, "safety_warning")));
        lv_area_t a;
        lv_obj_get_coords(clean, &a);
        lv_point_t center{(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
        lv_obj_t* hit = lv_indev_search_obj(test_screen(), &center);
        bool reaches_clean = false;
        for (lv_obj_t* o = hit; o != nullptr; o = lv_obj_get_parent(o)) {
            reaches_clean = reaches_clean || o == clean;
        }
        CHECK(reaches_clean);
        CHECK_FALSE(disabled(clean));
        lv_subject_set_int(lv_xml_get_subject(nullptr, "filament_safety_warning_visible"), 0);
        lv_obj_delete(card);
    }
}

// The Material card's layout <if> reads ui_breakpoint. A size change that keeps
// the 3x2 grid leaves the presets as they are, the same widgets; one that moves
// to a single row builds them anew.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A screen size that keeps the Material layout leaves its presets in place",
                 "[filament][layout][xml]") {
    helix::test::ScopedIntSubject landscape("ui_is_portrait", 0);
    helix::test::ScopedIntSubject breakpoint("ui_breakpoint", 3);
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    lv_obj_t* card =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_material_group", nullptr));
    REQUIRE(card != nullptr);
    process_lvgl(30);
    REQUIRE(lv_obj_find_by_name(card, "preset_grid") != nullptr);
    lv_obj_t* abs = require_named(card, "preset_abs");

    lv_subject_set_int(bp, 4);
    process_lvgl(30);
    CHECK(require_named(card, "preset_abs") == abs);

    lv_subject_set_int(bp, 1);
    process_lvgl(30);
    CHECK(lv_obj_find_by_name(card, "preset_grid") == nullptr);
    CHECK(lv_obj_find_by_name(card, "spool_preset_row") != nullptr);
    lv_obj_delete(card);
}
