// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_bypass_spool_widget_ring.cpp
 * @brief The bypass node wears a lane spool's glow while active, and where its card stands
 *        beside or below a drawn unit.
 */

#include "ui_ams_lane_spool.h"
#include "ui_bypass_spool_widget.h"
#include "ui_spool_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"

#include "../catch_amalgamated.hpp"

using helix::ui::bypass_spool_create;
using helix::ui::bypass_spool_set_active;
using helix::ui::BypassSpoolWidgets;

TEST_CASE_METHOD(XMLTestFixture, "bypass node glows behind its spool only while engaged",
                 "[ams][bypass][spool_widget]") {
    BypassSpoolWidgets w = bypass_spool_create(lv_screen_active(), nullptr, nullptr);
    REQUIRE((w.valid() && w.glow));
    // "Off" is the natural default: the first call still has to apply it.
    REQUIRE_FALSE(w.active_applied);
    bypass_spool_set_active(w, false);
    CHECK(w.active_applied);
    CHECK(lv_obj_is_hidden(w.glow));

    bypass_spool_set_active(w, true);
    lv_obj_update_layout(lv_screen_active());
    CHECK_FALSE(lv_obj_is_hidden(w.glow));
    CHECK(lv_obj_get_style_border_width(w.box, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_shadow_width(w.box, LV_PART_MAIN) == 0);
    // Behind the spool, centered on it.
    CHECK(lv_obj_get_index(w.glow) < lv_obj_get_index(w.spool_canvas));
    lv_area_t g, sc;
    lv_obj_get_coords(w.glow, &g);
    lv_obj_get_coords(w.spool_canvas, &sc);
    CAPTURE(g.x1, g.y1, g.x2, g.y2, sc.x1, sc.y1, sc.x2, sc.y2);
    CHECK(lv_area_get_width(&g) > 0);
    CHECK(((g.x1 + g.x2) / 2 == (sc.x1 + sc.x2) / 2 && (g.y1 + g.y2) / 2 == (sc.y1 + sc.y2) / 2));

    bypass_spool_set_active(w, false);
    CHECK(lv_obj_is_hidden(w.glow));
    helix::ui::bypass_spool_destroy(w);
}

TEST_CASE("bypass spool beside a drawn unit takes the unit's spool size as far as there is room",
          "[ams][bypass][spool_widget]") {
    using helix::ui::bypass_spool_box_size;
    using helix::ui::bypass_spool_spot;
    using helix::ui::BypassSpoolRoom;
    constexpr int32_t kMin = 64;
    BypassSpoolRoom room;
    room.home_cx = 400;
    room.right = 600;
    room.box_bottom = 500;
    room.top = 0;
    room.gap = 8;
    const auto clear = [](int32_t, int32_t) { return INT32_MIN; };

    SECTION("with nothing beside it, it is the unit's spool size at its own spot") {
        const auto spot = bypass_spool_spot(120, kMin, room, clear);
        CHECK(spot.spool == 120);
        CHECK(spot.box == bypass_spool_box_size(120));
        CHECK(spot.cx == 400);
    }
    SECTION("it moves right to clear the unit, as far as the room's right edge") {
        const auto unit = [](int32_t, int32_t) { return 380; };
        const auto spot = bypass_spool_spot(120, kMin, room, unit);
        CHECK(spot.spool == 120);
        CHECK(spot.cx - spot.box / 2 >= 380 + room.gap);
        CHECK(spot.cx + (spot.box - spot.box / 2) <= room.right);
    }
    SECTION("when not even a lane-size card fits, it keeps that size at its own spot, not clear") {
        const auto unit = [](int32_t, int32_t) { return 590; };
        const auto spot = bypass_spool_spot(120, kMin, room, unit);
        CHECK(spot.spool == kMin);
        CHECK(spot.box == bypass_spool_box_size(kMin));
        CHECK(spot.cx == 400);
        CHECK_FALSE(spot.clear);
    }
}

TEST_CASE("bypass spool below a drawn unit stands right of the hub, its tube into its side",
          "[ams][bypass][spool_widget]") {
    using helix::ui::bypass_spool_box_size;
    using helix::ui::bypass_spool_label_room;
    using helix::ui::bypass_spool_spot_below;
    using helix::ui::BypassSpoolBelowRoom;
    constexpr int32_t kMin = 64;
    BypassSpoolBelowRoom room;
    room.left = 300;
    room.right = 520;
    room.bottom = 460;
    room.merge_y = 400;
    room.gap = 8;
    room.side_entry_clear = 12;
    // The unit ends at y=330 everywhere right of x=300.
    const auto unit = [](int32_t x) { return x < 430 ? 330 : INT32_MIN; };

    SECTION("it is as large as fits under the unit and its label, over the label below it") {
        const auto spot = bypass_spool_spot_below(200, kMin, room, unit);
        REQUIRE(spot.side_entry);
        CHECK(spot.top >= 330 + room.gap + bypass_spool_label_room());
        CHECK(spot.top + spot.box <= room.bottom);
        // One more pixel would not fit between the unit and the bottom.
        CHECK(bypass_spool_box_size(spot.spool + 1) >
              room.bottom - (330 + room.gap + bypass_spool_label_room()));
        CHECK(spot.cx - spot.box / 2 >= room.left);
        CHECK(spot.cx + (spot.box - spot.box / 2) <= room.right);
        // The tube runs into the card's side, clear of its corners.
        CHECK(spot.top < room.merge_y);
        CHECK(spot.top + spot.box > room.merge_y);
    }
    SECTION("a merge line it cannot stand across leaves no lower spot") {
        // The merge line runs just under a unit that spans the whole room.
        room.merge_y = 340;
        const auto spot = bypass_spool_spot_below(200, kMin, room, [](int32_t) { return 330; });
        CHECK_FALSE(spot.side_entry);
        CHECK(spot.spool == kMin);
    }
}
