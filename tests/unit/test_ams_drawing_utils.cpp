// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "ams_types.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsSystemInfo;
using helix::AmsUnit;
using helix::SlotError;
using helix::SlotInfo;
using helix::SlotStatus;

TEST_CASE("SlotInfo::is_present by status", "[ams_draw][slot_info]") {
    struct Row {
        const char* name;
        SlotStatus status;
        bool present;
    };
    const Row rows[] = {
        {"empty", SlotStatus::EMPTY, false},
        {"unknown", SlotStatus::UNKNOWN, false},
        {"available", SlotStatus::AVAILABLE, true},
        {"loaded", SlotStatus::LOADED, true},
        {"from buffer", SlotStatus::FROM_BUFFER, true},
        {"blocked", SlotStatus::BLOCKED, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SlotInfo slot;
        slot.status = row.status;
        CHECK(slot.is_present() == row.present);
    }
}

TEST_CASE("ams_draw::worst_unit_severity reports the worst lane", "[ams_draw][severity]") {
    SlotInfo clean;
    SlotInfo jammed;
    jammed.status = SlotStatus::BLOCKED;
    SlotInfo warned;
    warned.error = SlotError{"warn", SlotError::WARNING};
    SlotInfo failed;
    failed.error = SlotError{"err", SlotError::ERROR};

    struct Row {
        const char* name;
        std::vector<SlotInfo> slots;
        SlotError::Severity expected;
    };
    const Row rows[] = {
        {"no errors", {clean, clean, clean, clean}, SlotError::INFO},
        {"a blocked lane is an error", {jammed}, SlotError::ERROR},
        {"error among warnings", {clean, warned, clean, failed}, SlotError::ERROR},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsUnit unit;
        unit.slots = row.slots;
        CHECK(ams_draw::worst_unit_severity(unit) == row.expected);
    }
}

TEST_CASE("ams_draw::fill_percent_from_slot", "[ams_draw][fill]") {
    struct Row {
        const char* name;
        SlotStatus status;
        float remaining;
        float total;
        const char* material;
        int min_pct;
        int expected;
    };
    const Row rows[] = {
        {"known weight", SlotStatus::AVAILABLE, 500, 1000, "", 5, 50},
        {"clamps to the minimum", SlotStatus::AVAILABLE, 1, 1000, "", 5, 5},
        // Nothing to draw, so the caller skips the bar.
        {"no weight and no filament data", SlotStatus::AVAILABLE, -1, 0, "", 5, -1},
        {"filament data without weights draws full", SlotStatus::AVAILABLE, -1, -1, "PLA", 5, 100},
        {"empty lane", SlotStatus::EMPTY, -1, -1, "", 0, 0},
        {"used up, no minimum", SlotStatus::AVAILABLE, 0, 1000, "", 0, 0},
        {"used up, minimum of 10", SlotStatus::AVAILABLE, 0, 1000, "", 10, 10},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SlotInfo slot;
        slot.status = row.status;
        slot.remaining_weight_g = row.remaining;
        slot.total_weight_g = row.total;
        slot.material = row.material;
        CHECK(ams_draw::fill_percent_from_slot(slot, row.min_pct) == row.expected);
    }
}

TEST_CASE("ams_draw::calc_bar_width", "[ams_draw][bar_width]") {
    struct Row {
        const char* name;
        int32_t container;
        int slots;
        int pct;
        int32_t expected;
    };
    const Row rows[] = {
        {"distributes evenly", 100, 4, 100, 14},
        {"respects the minimum", 20, 16, 100, 6},
        {"part of the container", 100, 1, 90, 14},
        {"zero slots", 100, 0, 100, 14},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(ams_draw::calc_bar_width(row.container, row.slots, 2, 6, 14, row.pct) ==
              row.expected);
    }
}

TEST_CASE("unit_display_name", "[ams_draw][display_name]") {
    struct Row {
        const char* name;
        const char* display_name;
        int index;
        const char* expected;
    };
    const Row rows[] = {
        {"Box Turtle 1", "", 0, "Box Turtle 1"},
        {"", "", 0, "Unit 1"},
        {"", "", 2, "Unit 3"},
        {"Box_Turtle Turtle_1", "Turtle_1", 0, "Turtle 1"},
        {"Box_Turtle Turtle_1", "", 0, "Box Turtle Turtle 1"},
        {"Happy Hare MMU", "", 0, "Happy Hare MMU"},
        {"internal_key", "My Unit", 0, "My Unit"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name, row.display_name, row.index);
        AmsUnit unit;
        unit.name = row.name;
        unit.display_name = row.display_name;
        CHECK(helix::ui::unit_display_name(unit, row.index) == row.expected);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "ams_draw::update_error_badge shows on error",
                 "[ams_draw][badge]") {
    lv_obj_t* badge = ams_draw::create_error_badge(test_screen(), 12);

    ams_draw::update_error_badge(badge, true, SlotError::ERROR, false);
    REQUIRE_FALSE(lv_obj_is_hidden(badge));

    ams_draw::update_error_badge(badge, false, SlotError::INFO, false);
    REQUIRE(lv_obj_is_hidden(badge));
}

TEST_CASE_METHOD(LVGLTestFixture, "ams_draw::apply_logo hides image when no logo found",
                 "[ams_draw][logo]") {
    lv_obj_t* img = lv_image_create(test_screen());
    lv_obj_set_hidden(img, false);

    // Use a type name that won't match any logo
    ams_draw::apply_logo(img, "NonExistentType12345");
    REQUIRE(lv_obj_is_hidden(img));
}

// A unit's own name picks its logo first, then the system's. Only full-color art
// skips the text-color tint.
TEST_CASE("AmsState logos by unit and system name", "[ams_draw][ams][logo][1156]") {
    struct Row {
        const char* unit;
        const char* system;
        const char* file; ///< nullptr: no logo
        bool color;
    };
    const Row rows[] = {
        // AFC hands the UI "<Type> <Instance>"; only the type carries a logo.
        {"Box_Turtle Turtle_1", "", "box_turtle_64.png", false},
        // Types with no artwork of their own draw the AFC mark.
        {"HTLF HTLF_1", "", "afc_64.png", false},
        {"Claymore Clay_1", "", "afc_64.png", false},
        {"EMU EMU_1", "", "afc_64.png", false},
        {"OpenAMS OAMS_1", "", "openams_64.png", true},
        {"open ams", "", "openams_64.png", true},
        {"open_ams", "", "openams_64.png", true},
        {"OpenAMS", "", "openams_64.png", true},
        {"happy hare", "", "happy_hare_64.png", false},
        // The QIDI Box set under every spelling (#1514).
        {"QIDI Box", "", "qidi_box_64.png", false},
        {"QIDI BOX", "", "qidi_box_64.png", false},
        {"qidi_box", "", "qidi_box_64.png", false},
        {"qidibox", "", "qidi_box_64.png", false},
        {"Nonexistent Thing", "", nullptr, false},
        {"NonExistent", "AlsoNonExistent", nullptr, false},
        {"NonExistent", "Happy Hare", "happy_hare_64.png", false},
        {"NonExistent", "QIDI Box", "qidi_box_64.png", false},
        {"Box Turtle 1", "Happy Hare", "box_turtle_64.png", false},
        {"Box_Turtle Turtle_1", "AFC", "box_turtle_64.png", false},
        // A unit named for its hardware takes the system's logo.
        {"ams_ht", "OpenAMS", "openams_64.png", true},
        {"AMS 2 Pro", "OpenAMS", "openams_64.png", true},
    };
    for (const auto& row : rows) {
        CAPTURE(row.unit, row.system);
        AmsUnit unit;
        unit.name = row.unit;
        AmsSystemInfo info;
        info.type_name = row.system;
        const auto art = helix::AmsState::get_unit_logo(unit, info);
        CHECK(art.color == row.color);
        if (!row.file) {
            CHECK(art.path == nullptr);
            continue;
        }
        REQUIRE(art.path != nullptr);
        CHECK(std::string(art.path).find(row.file) != std::string::npos);
        if (std::string(row.system).empty()) {
            CHECK(std::string(helix::AmsState::get_logo_path(row.unit)) == art.path);
        }
    }
}

namespace {
/// An ams_lane_badge component, as the mini strip's spool cells create one.
lv_obj_t* create_badge(lv_obj_t* host, int number, bool active) {
    const char* attrs[] = {"size", "16", nullptr};
    auto* badge = static_cast<lv_obj_t*>(lv_xml_create(host, "ams_lane_badge", attrs));
    ams_draw::set_lane_badge_number(badge, number);
    ams_draw::set_lane_badge_active(badge, active);
    return badge;
}
} // namespace

// The pooled-cell update path recolors one badge object in place instead of recreating it.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_lane_badge: number set, then recolored in place",
                 "[ui][ams][badge]") {
    lv_obj_t* host = lv_obj_create(test_screen());
    lv_obj_t* badge = create_badge(host, 3, false);
    REQUIRE(badge != nullptr);
    // The number is the badge's only child.
    REQUIRE(lv_obj_get_child_count(badge) == 1);
    lv_obj_t* lbl = lv_obj_get_child(badge, 0);
    REQUIRE(std::string(lv_label_get_text(lbl)) == "3");
    ams_draw::set_lane_badge_number(badge, 12);
    CHECK(std::string(lv_label_get_text(lbl)) == "12");

    CHECK_FALSE(lv_obj_has_state(badge, LV_STATE_CHECKED));
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(badge, LV_PART_MAIN),
                      theme_manager_get_color("ams_badge_bg")));
    ams_draw::set_lane_badge_active(badge, true);
    CHECK(lv_obj_has_state(badge, LV_STATE_CHECKED));
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(badge, LV_PART_MAIN),
                      theme_manager_get_color("success")));
    CHECK(lv_color_eq(lv_obj_get_style_text_color(lbl, LV_PART_MAIN),
                      theme_manager_get_contrast_adjusted_text(
                          theme_manager_get_color("text"), theme_manager_get_color("success"))));
    ams_draw::set_lane_badge_active(badge, false);
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(badge, LV_PART_MAIN),
                      theme_manager_get_color("ams_badge_bg")));
    CHECK(lv_obj_get_child(badge, 0) == lbl);
    lv_obj_delete(host);
}

// The number sits on a success or gray fill; the palette's text color is not
// chosen against either, so the label shifts toward its own pole until it
// reads at 4:1.
TEST_CASE_METHOD(LVGLUITestFixture, "ams_lane_badge: number is readable on its fill",
                 "[ui][ams][badge][1648]") {
    lv_obj_t* host = lv_obj_create(test_screen());
    for (bool active : {true, false}) {
        lv_obj_t* badge = create_badge(host, 1, active);
        REQUIRE(badge != nullptr);
        lv_obj_t* lbl = lv_obj_get_child(badge, 0);
        REQUIRE(lbl != nullptr);
        lv_color_t fill = lv_obj_get_style_bg_color(badge, LV_PART_MAIN);
        lv_color_t text = lv_obj_get_style_text_color(lbl, LV_PART_MAIN);
        lv_color_t palette_text = theme_manager_get_color("text");
        CAPTURE(active, lv_color_to_u32(fill) & 0xFFFFFF, lv_color_to_u32(text) & 0xFFFFFF,
                lv_color_to_u32(palette_text) & 0xFFFFFF);
        CHECK(wcag::contrast(text, fill) >= 4.0);
        if (wcag::own_pole_reaches_4_1(palette_text, fill)) {
            CHECK((wcag::luminance(text) > wcag::luminance(fill)) ==
                  (wcag::luminance(palette_text) > wcag::luminance(fill)));
        }
    }
    lv_obj_delete(host);
}
