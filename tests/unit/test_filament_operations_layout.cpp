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

/// One landscape size: the card as filament_panel.xml sizes it there and the least row height
/// it passes.
struct OpsSize {
    const char* what;
    int32_t screen_w;
    int32_t screen_h;
    const char* width;
    const char* height;
    const char* row_height;
    bool touch_wide; ///< the column has room for length chips a touch target wide
};

constexpr OpsSize kSizes[] = {
    {"800x480", 800, 480, "413", "287", "52", true},
    {"480x400", 480, 400, "238", "230", "48", false},
    {"480x320", 480, 320, "243", "192", "40", false},
    {"480x272", 480, 272, "250", "144", "26", false},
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

// Each landscape size has its own arrangement: every control stays inside the card, no shorter
// than the row height asked for, with its label whole.
TEST_CASE_METHOD(LVGLUITestFixture, "Operations controls fit the card at each landscape size",
                 "[filament][layout][slow]") {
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

        const int min_h = std::stoi(s.row_height);
        const char* touch_c = lv_xml_get_const(nullptr, "touch_target_min");
        REQUIRE(touch_c != nullptr);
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
            if (std::string(name) == "extrude_speed_dropdown")
                continue;
            if (std::string(name).rfind("extrude_length_", 0) == 0) {
                CHECK(lv_area_get_width(&a) >= (s.touch_wide ? std::stoi(touch_c) : min_h));
            }
            // A button with no room for its label keeps its glyph alone.
            lv_obj_t* label = ui_button_get_label(obj);
            if (lv_obj_is_hidden(label)) {
                CHECK_FALSE(lv_obj_is_hidden(ui_button_get_icon(obj)));
            } else {
                helix::test::require_label_fits(label, std::string(s.what) + " " + name);
            }
        }
        lv_obj_delete(card);
    }
}

// Pick up and Park show their glyph alone where the heads crowd the tool row (more than four
// at 800x480). Alone, the button is at least a touch target and gives the cells the label's
// width; the label keeps its text, so the button still names its action.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Pick up and Park show their glyph alone where the heads crowd the tool row",
                 "[filament][layout][slow]") {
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
        {"800x480 five heads, Pick up", 800, 480, "413", "287", 5, 1, true},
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

// Purge, Clean, Extrude and Retract each have a declaration per place; whichever copy a layout
// builds carries the same disabled rules.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Operations Purge, Clean, Extrude and Retract disable on every copy",
                 "[filament][layout][slow]") {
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
        lv_subject_t* cold_s = lv_xml_get_subject(nullptr, "filament_safety_warning_visible");
        lv_subject_t* busy_s = lv_xml_get_subject(nullptr, "filament_operation_in_progress");
        lv_subject_t* empty_s = lv_xml_get_subject(nullptr, "filament_unload_disabled");
        REQUIRE(cold_s != nullptr);
        REQUIRE(busy_s != nullptr);
        REQUIRE(empty_s != nullptr);
        struct Gates {
            int cold, busy, empty;
        };
        // Each gate alone, two together, then clear again.
        for (const Gates g :
             {Gates{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}, {0, 0, 0}}) {
            INFO("cold " << g.cold << " busy " << g.busy << " empty " << g.empty);
            lv_subject_set_int(cold_s, g.cold);
            lv_subject_set_int(busy_s, g.busy);
            lv_subject_set_int(empty_s, g.empty);
            CHECK(disabled(purge) == (g.cold || g.busy || g.empty));
            CHECK(disabled(clean) == (g.busy != 0));
            CHECK(disabled(extrude) == (g.cold || g.busy));
            CHECK(disabled(retract) == (g.cold || g.busy));
        }

        // Cleaning a cold nozzle is valid: with the cold-extrusion cover up,
        // a tap on Clean still reaches it.
        lv_subject_set_int(cold_s, 1);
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
        lv_subject_set_int(cold_s, 0);
        lv_obj_delete(card);
    }
}
