// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The two widgets that draw a manual Extrude / Retract: <filament_motion_glyph>
// on the filament panel and the AMS <filament_path_canvas>, both bound to the
// motion subject through bind_motion.

#include "ui_filament_motion_glyph.h"
#include "ui_filament_path_canvas.h"
#include "ui_toolhead_badge.h"

#include "../test_fixtures.h"
#include "ams_types.h"
#include "core/subject.h"
#include "display_settings_manager.h"
#include "filament_motion.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "settings_manager.h"
#include "toolhead_art.h"

#include <cstdlib>

#include "../catch_amalgamated.hpp"

using helix::FilamentMotion;

namespace {

constexpr const char* kSubject = "test_filament_manual_motion";

// Animations follow the global preference; the fixture forces it off.
struct AnimationsOn {
    lv_subject_t* pref = helix::DisplaySettingsManager::instance().subject_animations_enabled();
    int was = lv_subject_get_int(pref);
    AnimationsOn() {
        lv_subject_set_int(pref, 1);
    }
    ~AnimationsOn() {
        lv_subject_set_int(pref, was);
    }
};

/// What the glyph draws down the middle of its filament column.
struct ColumnShot {
    int matching = 0;  ///< opaque pixels within a few shades of the expected color
    int different = 0; ///< opaque pixels clearly another color
};

ColumnShot shoot_column(lv_obj_t* glyph, uint32_t expected) {
    ColumnShot shot;
    lv_draw_buf_t* snap = lv_snapshot_take(glyph, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const uint32_t x = snap->header.w / 2;
    for (uint32_t y = 2; y < snap->header.h / 3; ++y) {
        const uint8_t* p = snap->data + y * snap->header.stride + x * 4;
        if (p[3] < 200)
            continue;
        const int dist = std::abs(int(p[2]) - int((expected >> 16) & 0xFF)) +
                         std::abs(int(p[1]) - int((expected >> 8) & 0xFF)) +
                         std::abs(int(p[0]) - int(expected & 0xFF));
        if (dist < 30)
            ++shot.matching;
        else if (dist > 120)
            ++shot.different;
    }
    lv_draw_buf_destroy(snap);
    return shot;
}

/// The glyph's content box on the filament panel at 800x480 and at 480x272.
constexpr lv_area_t kPanelBoxes[] = {{722, 246, 722 + 60 - 1, 246 + 216 - 1},
                                     {437, 171, 437 + 32 - 1, 171 + 90 - 1}};

struct StyleScope {
    helix::ToolheadStyle was = helix::SettingsManager::instance().get_toolhead_style();
    explicit StyleScope(helix::ToolheadStyle style) {
        helix::SettingsManager::instance().set_toolhead_style(style);
    }
    ~StyleScope() {
        helix::SettingsManager::instance().set_toolhead_style(was);
    }
};

} // namespace

TEST_CASE("filament_motion_glyph ends its column on every head's filament inlet",
          "[filament-chevrons][filament-motion-glyph]") {
    using helix::ToolheadStyle;
    for (const lv_area_t& box : kPanelBoxes) {
        for (int s = static_cast<int>(ToolheadStyle::DEFAULT);
             s <= static_cast<int>(ToolheadStyle::MEDUSAHC); ++s) {
            const auto style = static_cast<ToolheadStyle>(s);
            CAPTURE(s, box.x1, lv_area_get_width(&box));
            const helix::ui::MotionGlyphLayout L =
                helix::ui::filament_motion_glyph_layout(style, box);
            const helix::ui::GlyphBounds head =
                helix::ui::toolhead_bounds(style, L.head_x, L.nozzle_y, L.scale);

            if (const helix::ui::ToolheadArt* art = helix::ui::toolhead_art_for(style)) {
                const helix::ui::ToolheadArtPoint entry =
                    helix::ui::toolhead_art_entry(*art, L.head_x, L.nozzle_y, L.scale);
                CHECK(L.column_x == entry.x);
                CHECK(L.inlet_y == entry.y);
            } else {
                // A drawn head takes its filament at the middle of its top edge.
                CHECK(L.column_x == L.head_x);
                CHECK(L.inlet_y == head.top);
            }
            CHECK(L.column_top < L.inlet_y);
            // The whole head is drawn inside the widget.
            CHECK(head.left >= box.x1);
            CHECK(head.right <= box.x2);
            CHECK(head.bottom <= box.y2);
        }
    }
}

TEST_CASE_METHOD(XMLTestFixture, "filament_motion_glyph paints the tube over the head",
                 "[filament-chevrons][filament-motion-glyph]") {
    // Jabberwocky's inlet sits well inside its drawing, below the extruder's top.
    StyleScope jabberwocky(helix::ToolheadStyle::JABBERWOCKY);
    constexpr uint32_t kFilament = 0x12AB34;
    const char* attrs[] = {"width", "60", "height", "216", nullptr};
    auto* glyph =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_motion_glyph", attrs));
    REQUIRE(glyph != nullptr);
    lv_obj_set_style_border_color(glyph, lv_color_hex(0x000000), LV_PART_MAIN);
    helix::ui::filament_motion_glyph_set_color(glyph, kFilament);
    process_lvgl(20);
    lv_obj_update_layout(glyph);

    lv_area_t box;
    lv_obj_get_content_coords(glyph, &box);
    const helix::ui::MotionGlyphLayout L =
        helix::ui::filament_motion_glyph_layout(helix::ToolheadStyle::JABBERWOCKY, box);
    const int32_t head_top =
        helix::ui::toolhead_bounds(helix::ToolheadStyle::JABBERWOCKY, L.head_x, L.nozzle_y, L.scale)
            .top;
    REQUIRE(L.inlet_y - head_top > 4);

    lv_draw_buf_t* snap = lv_snapshot_take(glyph, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    lv_area_t coords;
    lv_obj_get_coords(glyph, &coords);
    // Down the column across the head's top, above the inlet, the filament shows.
    int matching = 0;
    int rows = 0;
    for (int32_t y = head_top + 1; y < L.inlet_y - 1; ++y, ++rows) {
        const uint8_t* p =
            snap->data + (y - coords.y1) * snap->header.stride + (L.column_x - coords.x1) * 4;
        const int dist = std::abs(int(p[2]) - int((kFilament >> 16) & 0xFF)) +
                         std::abs(int(p[1]) - int((kFilament >> 8) & 0xFF)) +
                         std::abs(int(p[0]) - int(kFilament & 0xFF));
        if (p[3] >= 200 && dist < 30)
            ++matching;
    }
    lv_draw_buf_destroy(snap);
    CHECK(matching == rows);

    lv_obj_delete(glyph);
}

TEST_CASE_METHOD(XMLTestFixture, "filament_motion_glyph draws the loaded filament's color",
                 "[filament-chevrons][widget]") {
    helix::Subject color;
    color.init_int(static_cast<int>(helix::kNoFilamentPaint));
    lv_xml_register_subject(nullptr, "test_filament_color", &color);
    const char* attrs[] = {"bind_color", "test_filament_color", nullptr};
    auto* obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_motion_glyph", attrs));
    REQUIRE(obj != nullptr);
    CHECK(helix::ui::filament_motion_glyph_color(obj) == helix::kNoFilamentPaint);

    lv_subject_set_int(&color, 0x12AB34);
    CHECK(helix::ui::filament_motion_glyph_color(obj) == 0x12AB34);
    lv_subject_set_int(&color, static_cast<int>(helix::kNoFilamentPaint));
    CHECK(helix::ui::filament_motion_glyph_color(obj) == helix::kNoFilamentPaint);

    lv_obj_delete(obj);
}

TEST_CASE_METHOD(XMLTestFixture, "filament_motion_glyph paints the column in the known color",
                 "[filament-chevrons][widget]") {
    AnimationsOn animations;
    constexpr uint32_t kFilament = 0x12AB34;
    constexpr uint32_t kNeutral = 0xC020C0;
    const char* attrs[] = {"width", "40", "height", "120", nullptr};
    auto* glyph =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_motion_glyph", attrs));
    REQUIRE(glyph != nullptr);
    lv_obj_set_style_bg_color(glyph, lv_color_hex(kNeutral), LV_PART_MAIN);
    lv_obj_set_style_border_color(glyph, lv_color_hex(0x000000), LV_PART_MAIN);
    process_lvgl(20);

    // No known color: the column keeps its neutral style.
    CHECK(shoot_column(glyph, kNeutral).matching > 0);

    helix::ui::filament_motion_glyph_set_color(glyph, kFilament);
    process_lvgl(20);
    const ColumnShot idle = shoot_column(glyph, kFilament);
    CHECK(idle.matching > 0);
    CHECK(shoot_column(glyph, kNeutral).matching == 0);

    // A theme accent equal to the filament must not hide the chevrons.
    lv_obj_set_style_line_color(glyph, lv_color_hex(kFilament), LV_PART_MAIN);
    helix::ui::filament_motion_glyph_set_motion(glyph, FilamentMotion::Extrude);
    process_lvgl(20);
    CHECK(shoot_column(glyph, kFilament).different > idle.different);

    lv_obj_delete(glyph);
}

TEST_CASE_METHOD(XMLTestFixture, "filament_motion_glyph follows bind_motion",
                 "[filament-chevrons][widget]") {
    helix::Subject subj;
    subj.init_int(0);
    lv_xml_register_subject(nullptr, kSubject, &subj);
    const char* attrs[] = {"bind_motion", kSubject, "width", "40", "height", "80", nullptr};
    auto* glyph =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_motion_glyph", attrs));
    REQUIRE(glyph != nullptr);
    process_lvgl(20);
    CHECK(helix::ui::filament_motion_glyph_motion(glyph) == FilamentMotion::Idle);
    CHECK_FALSE(helix::ui::filament_motion_glyph_animating(glyph));

    SECTION("animations on: the chevrons run only while a move does") {
        AnimationsOn on;
        lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Extrude));
        process_lvgl(20);
        CHECK(helix::ui::filament_motion_glyph_motion(glyph) == FilamentMotion::Extrude);
        CHECK(helix::ui::filament_motion_glyph_animating(glyph));
        lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Retract));
        process_lvgl(20);
        CHECK(helix::ui::filament_motion_glyph_motion(glyph) == FilamentMotion::Retract);
        CHECK(helix::ui::filament_motion_glyph_animating(glyph));
        lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Idle));
        process_lvgl(20);
        CHECK_FALSE(helix::ui::filament_motion_glyph_animating(glyph));
    }
    SECTION("animations off: the direction shows with nothing running") {
        lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Retract));
        process_lvgl(20);
        CHECK(helix::ui::filament_motion_glyph_motion(glyph) == FilamentMotion::Retract);
        CHECK_FALSE(helix::ui::filament_motion_glyph_animating(glyph));
    }

    lv_obj_delete(glyph);
}

TEST_CASE_METHOD(XMLTestFixture, "filament_path_canvas streams chevrons for a manual move",
                 "[filament-chevrons][widget]") {
    ui_filament_path_canvas_register();
    helix::Subject subj;
    subj.init_int(0);
    lv_xml_register_subject(nullptr, kSubject, &subj);
    const char* attrs[] = {"bind_motion", kSubject, nullptr};
    auto* canvas =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_path_canvas", attrs));
    REQUIRE(canvas != nullptr);
    process_lvgl(20);
    CHECK(ui_filament_path_canvas_get_manual_motion(canvas) == 0);
    CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));

    lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Extrude));
    process_lvgl(20);
    CHECK(ui_filament_path_canvas_get_manual_motion(canvas) == 1);
    CHECK(ui_filament_path_canvas_is_animating(canvas));
    CHECK_FALSE(ui_filament_path_canvas_flow_reversed(canvas));

    lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Retract));
    process_lvgl(20);
    CHECK(ui_filament_path_canvas_flow_reversed(canvas));

    // Leaving the panel stops every animation, the manual stream included.
    ui_filament_path_canvas_stop_animations(canvas);
    CHECK(ui_filament_path_canvas_get_manual_motion(canvas) == 0);
    CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));

    lv_subject_set_int(&subj, static_cast<int>(FilamentMotion::Idle));
    process_lvgl(20);
    lv_obj_delete(canvas);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "filament_path_canvas streams with the operation, its way, until it ends",
                 "[filament-chevrons][widget]") {
    AnimationsOn on;
    ui_filament_path_canvas_register();
    auto* canvas =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_path_canvas", nullptr));
    REQUIRE(canvas != nullptr);
    ui_filament_path_canvas_set_active_slot(canvas, 0);
    const auto action = [&](helix::AmsAction a) {
        ui_filament_path_canvas_set_action(canvas, static_cast<int>(a));
    };
    const auto segment = [&](helix::PathSegment s) {
        ui_filament_path_canvas_set_filament_segment(canvas, static_cast<int>(s));
    };
    segment(helix::PathSegment::LANE);
    process_lvgl(500);
    REQUIRE_FALSE(ui_filament_path_canvas_is_animating(canvas));

    SECTION("a load streams toward the nozzle from its start and stops at the hub") {
        action(helix::AmsAction::LOADING);
        process_lvgl(20);
        REQUIRE(ui_filament_path_canvas_is_animating(canvas)); // before any sensor moves
        CHECK_FALSE(ui_filament_path_canvas_flow_reversed(canvas));
        segment(helix::PathSegment::OUTPUT);
        process_lvgl(500);
        CHECK_FALSE(ui_filament_path_canvas_flow_reversed(canvas));
        action(helix::AmsAction::IDLE); // the load ended at the hub, short of the nozzle
        process_lvgl(20);
        CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));
    }
    SECTION("an unload or an eject streams toward the spool and stops at the prep sensor") {
        // AFC reports an eject as UNLOADING, the same as an unload.
        action(helix::AmsAction::UNLOADING);
        segment(helix::PathSegment::PREP);
        process_lvgl(500); // past the segment slide: the stream outlives it
        REQUIRE(ui_filament_path_canvas_is_animating(canvas));
        CHECK(ui_filament_path_canvas_flow_reversed(canvas));
        action(helix::AmsAction::IDLE);
        process_lvgl(20);
        CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));
    }
    SECTION("a load that fails partway stops with the error") {
        action(helix::AmsAction::LOADING);
        segment(helix::PathSegment::OUTPUT);
        process_lvgl(500);
        REQUIRE(ui_filament_path_canvas_is_animating(canvas));
        action(helix::AmsAction::ERROR);
        process_lvgl(20);
        CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));
    }
    SECTION("with nothing running, a slide streams its own way for the slide alone") {
        segment(helix::PathSegment::OUTPUT);
        process_lvgl(20);
        REQUIRE(ui_filament_path_canvas_is_animating(canvas));
        CHECK_FALSE(ui_filament_path_canvas_flow_reversed(canvas));
        process_lvgl(500);
        CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));
        segment(helix::PathSegment::LANE);
        process_lvgl(20);
        REQUIRE(ui_filament_path_canvas_is_animating(canvas));
        CHECK(ui_filament_path_canvas_flow_reversed(canvas));
        process_lvgl(500);
        CHECK_FALSE(ui_filament_path_canvas_is_animating(canvas));
    }
    lv_obj_delete(canvas);
}

TEST_CASE_METHOD(
    XMLTestFixture,
    "filament_path_canvas restarts the stream when a queued eject moves to its next lane",
    "[filament-chevrons][widget][eject]") {
    AnimationsOn on;
    ui_filament_path_canvas_register();
    auto* canvas =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_path_canvas", nullptr));
    REQUIRE(canvas != nullptr);
    ui_filament_path_canvas_set_filament_segment(canvas,
                                                 static_cast<int>(helix::PathSegment::PREP));
    process_lvgl(500);
    // Both ejects land in one status batch: the action reads UNLOADING throughout.
    ui_filament_path_canvas_set_action(canvas, static_cast<int>(helix::AmsAction::UNLOADING));
    ui_filament_path_canvas_set_working_slot(canvas, 1);
    REQUIRE(ui_filament_path_canvas_is_animating(canvas));
    // The first lane runs out to the spool: the stream ends at that end of the path.
    ui_filament_path_canvas_set_filament_segment(canvas,
                                                 static_cast<int>(helix::PathSegment::NONE));
    process_lvgl(500);
    REQUIRE_FALSE(ui_filament_path_canvas_is_animating(canvas));

    ui_filament_path_canvas_set_working_slot(canvas, 2);
    process_lvgl(20);
    CHECK(ui_filament_path_canvas_is_animating(canvas));
    lv_obj_delete(canvas);
}
