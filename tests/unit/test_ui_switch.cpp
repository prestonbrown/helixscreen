// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../ui_test_utils.h"

#include <spdlog/spdlog.h>

#include "../../src/ui/components/ui_switch.cpp" // Include implementation for internal testing
#include "../catch_amalgamated.hpp"

/**
 * @brief Unit tests for ui_switch.cpp: size preset names and touch targets.
 */

// Test fixture for switch tests
class SwitchTest {
  public:
    SwitchTest() {
        spdlog::set_level(spdlog::level::debug);

        // Initialize LVGL (safe version avoids "already initialized" warnings)
        lv_init_safe();

        // Create a headless display for testing (800x480 = MEDIUM screen)
        alignas(64) static lv_color_t buf[800 * 10];
        display_ = lv_display_create(800, 480);
        lv_display_set_buffers(display_, buf, nullptr, sizeof(buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
        lv_display_set_flush_cb(
            display_, [](lv_display_t* disp, const lv_area_t* area, uint8_t* px_map) {
                lv_display_flush_ready(disp); // Dummy flush for headless testing
            });

        // Initialize size presets now that display exists
        ui_switch_init_size_presets(nullptr);
    }

    ~SwitchTest() {
        if (display_) {
            lv_display_delete(display_);
            display_ = nullptr;
        }
        spdlog::set_level(spdlog::level::warn);
    }

  private:
    lv_display_t* display_ = nullptr;
};

TEST_CASE("Switch size names: four lowercase presets, nothing else", "[ui_switch][size]") {
    SwitchTest fixture;
    const struct {
        const char* name;
        bool accepted;
    } rows[] = {
        {"tiny", true}, {"small", true},   {"medium", true},   {"large", true}, {"", false},
        {"md", false},  {"MEDIUM", false}, {"medium ", false}, {"med", false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        SwitchSizePreset preset;
        CHECK(parse_size_preset(row.name, &preset) == row.accepted);
    }
}

// Touch Target Tests

namespace {

/// A screen-sized parent that does not scroll.
lv_obj_t* make_screen() {
    lv_obj_t* screen = lv_obj_create(nullptr);
    lv_obj_set_size(screen, 800, 480);
    lv_obj_set_scrollable(screen, false);
    return screen;
}

} // namespace

TEST_CASE("A tap anywhere on the drawn switch reaches it", "[ui_switch][touch]") {
    SwitchTest fixture;

    lv_obj_t* screen = make_screen();
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(screen, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t* sw = ui_switch_create_themed(screen, "small");
    REQUIRE(sw != nullptr);
    lv_obj_update_layout(screen);

    lv_area_t a;
    lv_obj_get_coords(sw, &a);
    const int32_t cx = (a.x1 + a.x2) / 2;
    const int32_t cy = (a.y1 + a.y2) / 2;
    const int32_t margin = SIZE_SMALL.vert_margin;
    REQUIRE(margin > 0);

    // Inside the margin the knob paints into: above, below and past the end.
    const lv_point_t above{cx, a.y1 - margin + 1};
    const lv_point_t below{cx, a.y2 + margin - 1};
    const lv_point_t past_end{a.x2 + SIZE_SMALL.horiz_margin - 1, cy};
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&above)) == sw);
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&below)) == sw);
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&past_end)) == sw);

    // Beyond the reserved margin the tap belongs to whatever is there.
    const lv_point_t outside{cx, a.y1 - margin - 2};
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&outside)) != sw);

    lv_obj_delete(screen);
}

namespace {

/// A flex row the way settings rows lay a switch out beside a neighbor.
lv_obj_t* make_row(lv_obj_t* screen, int32_t gap) {
    lv_obj_t* row = lv_obj_create(screen);
    lv_obj_set_size(row, 600, 80);
    lv_obj_set_style_pad_all(row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_column(row, gap, LV_PART_MAIN);
    lv_obj_set_scrollable(row, false);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    return row;
}

/// space_sm at the 800x480 breakpoint, the gap the WiFi row uses.
constexpr int32_t kRowGap = 7;

} // namespace

TEST_CASE("A switch's touch area never takes a tap from its neighbour", "[ui_switch][touch]") {
    SwitchTest fixture;
    lv_obj_t* screen = make_screen();

    const int32_t gap = GENERATE(int32_t{0}, kRowGap);
    const bool button_neighbour = GENERATE(false, true);
    CAPTURE(gap, button_neighbour);

    lv_obj_t* row = make_row(screen, gap);
    lv_obj_t* neighbour = button_neighbour ? lv_button_create(row) : lv_label_create(row);
    if (!button_neighbour) {
        lv_label_set_text(neighbour, "WiFi");
        lv_obj_set_clickable(neighbour, true);
    }
    lv_obj_set_size(neighbour, 120, 70);
    lv_obj_t* sw = ui_switch_create_themed(row, "small");
    REQUIRE(sw != nullptr);
    lv_obj_update_layout(screen);

    lv_area_t n;
    lv_obj_get_coords(neighbour, &n);
    lv_area_t a;
    lv_obj_get_coords(sw, &a);
    const int32_t cy = (a.y1 + a.y2) / 2;

    // The neighbor's own last column, right beside the switch.
    const lv_point_t in_neighbour{n.x2, cy};
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&in_neighbour)) == neighbour);
    // And the switch still takes the tap just short of its track.
    const lv_point_t before_track{a.x1 - 1, cy};
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&before_track)) == sw);

    lv_obj_delete(screen);
}

TEST_CASE("A switch outside a flex or grid layout keeps its track as its target",
          "[ui_switch][touch]") {
    SwitchTest fixture;
    lv_obj_t* screen = make_screen();
    lv_obj_t* sw = ui_switch_create_themed(screen, "small");
    REQUIRE(sw != nullptr);
    lv_obj_center(sw);
    lv_obj_update_layout(screen);

    lv_area_t a;
    lv_obj_get_coords(sw, &a);
    const lv_point_t above{(a.x1 + a.x2) / 2, a.y1 - 2};
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&above)) != sw);

    lv_obj_delete(screen);
}

TEST_CASE("flush_vertical drops the vertical margins and keeps the touch area",
          "[ui_switch][size]") {
    SwitchTest fixture;
    ui_switch_register();

    lv_obj_t* screen = make_screen();
    lv_obj_set_flex_flow(screen, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(screen, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    const char* plain_attrs[] = {"size", "small", nullptr};
    auto* plain = static_cast<lv_obj_t*>(lv_xml_create(screen, "ui_switch", plain_attrs));
    const char* flush_attrs[] = {"size", "small", "flush_vertical", "true", nullptr};
    auto* flush = static_cast<lv_obj_t*>(lv_xml_create(screen, "ui_switch", flush_attrs));
    REQUIRE(plain != nullptr);
    REQUIRE(flush != nullptr);

    CHECK(lv_obj_get_style_margin_top(plain, LV_PART_MAIN) == SIZE_SMALL.vert_margin);
    CHECK(lv_obj_get_style_margin_top(flush, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_margin_bottom(flush, LV_PART_MAIN) == 0);
    CHECK(lv_obj_get_style_margin_left(flush, LV_PART_MAIN) == SIZE_SMALL.horiz_margin);
    lv_obj_update_layout(screen);
    lv_area_t a;
    lv_obj_get_coords(flush, &a);
    const lv_point_t above{(a.x1 + a.x2) / 2, a.y1 - SIZE_SMALL.vert_margin + 1};
    CHECK(lv_indev_search_obj(screen, const_cast<lv_point_t*>(&above)) == flush);

    lv_obj_delete(screen);
}
