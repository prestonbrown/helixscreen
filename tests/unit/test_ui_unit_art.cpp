// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_unit_art.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/draw_buf_alloc_spy.h"
#include "../test_helpers/memory_monitor_test_access.h"
#include "ams_types.h"
#include "ams_unit_shell.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "image_cache_env.h"
#include "printer_discovery.h"
#include "src/ui/filament/unit_art_internal.h"
#include "standalone_dryer_providers.h"
#include "theme_manager.h"
#include "unit_art_geometry.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <image/lv_image_decoder_private.h>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

SlotInfo slot(SlotStatus status, uint32_t rgb) {
    SlotInfo s;
    s.status = status;
    s.color_rgb = rgb;
    return s;
}

AmsSystemInfo ace_system(int lanes = 4) {
    AmsSystemInfo info;
    info.type = AmsType::ACE;
    AmsUnit unit;
    unit.name = "ACE 1";
    unit.slot_count = lanes;
    for (int i = 0; i < lanes; ++i)
        unit.slots.push_back(slot(SlotStatus::AVAILABLE, 0xff0000));
    unit.slots[static_cast<size_t>(lanes - 1)] = slot(SlotStatus::EMPTY, 0xff0000);
    info.units.push_back(unit);
    return info;
}

AmsSystemInfo emu_system(int lanes) {
    AmsSystemInfo info;
    info.type = AmsType::AFC;
    AmsUnit unit;
    unit.name = "EMU Turtle_1";
    unit.slot_count = lanes;
    for (int i = 0; i < lanes; ++i)
        unit.slots.push_back(slot(SlotStatus::AVAILABLE, 0x00ff00));
    info.units.push_back(unit);
    return info;
}

AmsSystemInfo rail_system(const char* name, const char* model, int gates,
                          PathTopology topology = PathTopology::LINEAR) {
    AmsSystemInfo info;
    info.type = AmsType::HAPPY_HARE;
    AmsUnit unit;
    unit.name = name;
    unit.model = model;
    unit.slot_count = gates;
    unit.topology = topology;
    for (int i = 0; i < gates; ++i)
        unit.slots.push_back(slot(SlotStatus::AVAILABLE, 0x00ff00));
    info.units.push_back(unit);
    return info;
}

const char* shell_id(const AmsSystemInfo& info) {
    const tray::UnitShell* shell = tray::unit_shell_for(info, 0);
    return shell ? shell->id : "";
}

} // namespace

TEST_CASE("unit art: a selector rail is known by its vendor, on a selector backend",
          "[ams][unit-art]") {
    CHECK(std::string(shell_id(rail_system("MMU", "ERCF", 9))) == "ercf_rail");
    CHECK(std::string(shell_id(rail_system("MMU", "Tradrack", 12))) == "tradrack_rail");
    CHECK(std::string(shell_id(rail_system("ERCF", "", 6))) == "ercf_rail");
    // A vendor string on a hub-topology unit is not a rail.
    CHECK(std::string(shell_id(rail_system("MMU", "ERCF", 6, PathTopology::HUB))) != "ercf_rail");
    CHECK(std::string(shell_id(rail_system("MMU", "Other", 6))).empty());
    CHECK(std::string(shell_id(rail_system("MMU", "", 6))).empty());
}

TEST_CASE("unit art: the carriage offset scales with the art's displayed width",
          "[ams][unit-art]") {
    const tray::CarriageTrack track{6, 0.1f, 0.05f, 2.0f};
    // Width-limited: a 100 x 100 box shows the 2:1 art 100 wide.
    auto wide = tray::carriage_offset(track, 3, 100, 100);
    CHECK(wide.x == 30);
    CHECK(wide.y == 15);
    // Height-limited: a 400 x 50 box shows the art 100 wide as well.
    auto tall = tray::carriage_offset(track, 2, 400, 50);
    CHECK(tall.x == 20);
    CHECK(tall.y == 10);
    CHECK(tray::carriage_offset(track, 0, 100, 100).x == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art: the carriage goes to the active gate",
                 "[ams][unit-art]") {
    auto& settings = DisplaySettingsManager::instance();
    const bool restore = settings.get_animations_enabled();
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 300, 200);
    lv_obj_update_layout(art);
    AmsSystemInfo info = rail_system("MMU", "ERCF", 6);
    info.current_slot = 3;

    const tray::UnitShell* shell = tray::unit_shell_for(info, 0);
    REQUIRE(shell != nullptr);
    const tray::CarriageTrack* track = tray::unit_shell_carriage(*shell, 6);
    REQUIRE(track != nullptr);
    const auto gate3 = tray::carriage_offset(*track, 3, 300, 200);
    const auto gate5 = tray::carriage_offset(*track, 5, 300, 200);
    REQUIRE(gate3.x != gate5.x);

    auto translate_x = [&] {
        return lv_obj_get_style_translate_x(unit_art_carriage_obj(art), LV_PART_MAIN);
    };
    auto translate_y = [&] {
        return lv_obj_get_style_translate_y(unit_art_carriage_obj(art), LV_PART_MAIN);
    };
    REQUIRE(gate3.y != gate5.y);

    settings.set_animations_enabled(false);
    unit_art_set_unit(art, info, 0);
    process_lvgl(20);
    CHECK(unit_art_is_flattened(art));
    CHECK(translate_x() == gate3.x);
    CHECK(translate_y() == gate3.y);

    info.current_slot = 5;
    unit_art_set_unit(art, info, 0);
    CHECK(translate_x() == gate5.x); // animations off: there at once
    CHECK(translate_y() == gate5.y);

    // Nothing loaded: the selector stays where it was.
    info.current_slot = -1;
    unit_art_set_unit(art, info, 0);
    CHECK(translate_x() == gate5.x);

    settings.set_animations_enabled(true);
    info.current_slot = 3;
    unit_art_set_unit(art, info, 0);
    CHECK(translate_x() == gate5.x); // the slide starts where the carriage is
    CHECK(translate_y() == gate5.y);
    process_lvgl(1200);
    CHECK(translate_x() == gate3.x);
    CHECK(translate_y() == gate3.y);
    settings.set_animations_enabled(restore);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art: a unit without a selector has no carriage",
                 "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 200, 200);
    lv_obj_update_layout(art);
    unit_art_set_unit(art, ace_system(), 0);
    CHECK(unit_art_carriage_obj(art) == nullptr);
}

TEST_CASE("unit art: an empty bay shows no filament; black filament is still filament",
          "[ams][unit-art]") {
    CHECK_FALSE(unit_art_lane(slot(SlotStatus::EMPTY, 0x123456)).filled);
    CHECK_FALSE(unit_art_lane(slot(SlotStatus::UNKNOWN, 0x123456)).filled);
    const UnitArtLane lane = unit_art_lane(slot(SlotStatus::LOADED, 0x000000));
    CHECK((lane.filled && lane.color == 0x000000));
    // A bay that reads empty but still names its spool keeps the spool's color, as the
    // drawn spool does, rather than showing a bare reel.
    SlotInfo known = slot(SlotStatus::EMPTY, 0x2244aa);
    known.material = "ABS";
    CHECK(unit_art_lane(known).filled);
}

TEST_CASE("unit art: drawn only at the lane counts its art is baked in", "[ams][unit-art]") {
    CHECK(unit_art_available(ace_system(), 0));
    CHECK_FALSE(unit_art_available(ace_system(6), 0));
    CHECK_FALSE(unit_art_available(ace_system(), 3));
    for (int lanes : {1, 2, 3, 4, 5, 6, 7, 8, 9})
        CHECK(unit_art_available(emu_system(lanes), 0) == (lanes != 7 && lanes != 9));
    for (int gates : {3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14})
        CHECK(unit_art_available(rail_system("MMU", "ERCF", gates), 0) ==
              (gates == 4 || gates == 6 || gates == 8 || gates == 9 || gates == 12));
}

TEST_CASE("unit art: a disconnected unit keeps its drawing; units on one rig resolve alone",
          "[ams][unit-art]") {
    AmsSystemInfo info = ace_system();
    info.units[0].connected = false;
    AmsUnit other;
    other.name = "ACE 2";
    other.slot_count = 2;
    info.units.push_back(other);
    CHECK(unit_art_available(info, 0));
    CHECK_FALSE(unit_art_available(info, 1));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: tints filled lanes and hides empty ones",
                 "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    REQUIRE(art != nullptr);
    unit_art_set_unit(art, ace_system(), 0);

    CHECK_FALSE(lv_obj_is_hidden(art));
    lv_obj_t* first = unit_art_lane_color_obj(art, 0);
    lv_obj_t* last = unit_art_lane_color_obj(art, 3);
    REQUIRE(first != nullptr);
    REQUIRE(last != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(first));
    CHECK(lv_color_to_u32(lv_obj_get_style_image_recolor(first, LV_PART_MAIN)) ==
          lv_color_to_u32(lv_color_hex(0xff0000)));
    CHECK(lv_obj_is_hidden(last));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: a device picture shows every unit's bays",
                 "[ams][unit-art]") {
    AmsSystemInfo info = rail_system("YAMMU", "Other", 4, PathTopology::HUB);
    info.units.push_back(info.units[0]);
    info.units[1].slots[0] = slot(SlotStatus::AVAILABLE, 0x0000ff);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    unit_art_set_unit(art, info, 1, false, UnitArtScope::Device);
    REQUIRE(unit_art_lane_color_obj(art, 7) != nullptr);
    CHECK(lv_color_to_u32(
              lv_obj_get_style_image_recolor(unit_art_lane_color_obj(art, 4), LV_PART_MAIN)) ==
          lv_color_to_u32(lv_color_hex(0x0000ff)));
    CHECK(unit_art_available(info, 1));
    info.units.pop_back(); // half a device has no whole picture
    CHECK_FALSE(unit_art_available(info, 0, false, UnitArtScope::Device));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: flattens its layers once sized",
                 "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(art, 0, 0);
    unit_art_set_unit(art, ace_system(), 0);
    CHECK_FALSE(unit_art_is_flattened(art)); // no size yet: the layers stay in use
    lv_obj_set_size(art, 40, 40);
    unit_art_set_unit(art, ace_system(), 0);
    CHECK(unit_art_is_flattened(art));
    AmsSystemInfo other = ace_system();
    other.units[0].slots[0].color_rgb = 0x00ff00;
    unit_art_set_unit(art, other, 0); // a new color must flatten again, not keep the old image
    CHECK(unit_art_is_flattened(art));
    CHECK(lv_color_to_u32(
              lv_obj_get_style_image_recolor(unit_art_lane_color_obj(art, 0), LV_PART_MAIN)) ==
          lv_color_to_u32(lv_color_hex(0x00ff00)));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: a press is drawn over the image, not baked in",
                 "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 120, 90);
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_is_flattened(art));
    lv_obj_t* flat = lv_obj_get_child(art, 1);
    const void* before = lv_image_get_src(flat);

    std::vector<UnitArtLaneMark> marks(4);
    marks[1].outline = true;
    unit_art_set_lane_marks(art, marks);
    CHECK(lv_image_get_src(flat) == before);
    CHECK(unit_art_lane_mark(art, 1).outline);
    lv_obj_t* press = lv_obj_find_by_name(art, "press_outline");
    REQUIRE(press != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(press));

    unit_art_set_lane_marks(art, std::vector<UnitArtLaneMark>(4));
    CHECK(lv_image_get_src(flat) == before);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: hides itself with no art", "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    AmsSystemInfo info;
    info.type = AmsType::HAPPY_HARE;
    AmsUnit unit;
    unit.slot_count = 4;
    info.units.push_back(unit);
    unit_art_set_unit(art, info, 0);
    CHECK(lv_obj_is_hidden(art));
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "unit art widget: a standalone dryer shows its provider's drawing, stand-in spools in its bays",
    "[ams][unit-art][standalone_dryer]") {
    PrinterDiscovery hw;
    hw.set_printer_objects({"toolhead", "ff_vds"});
    const auto dryers = standalone_dryer::native_dryers(hw);
    REQUIRE(dryers.size() == 1);
    const standalone_dryer::DryerSpec& vds = dryers[0];
    REQUIRE(unit_art_drawing_available(vds.drawing));

    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 240);
    unit_art_set_drawing(art, vds.drawing);
    CHECK_FALSE(lv_obj_is_hidden(art));
    lv_area_t spool;
    lv_point_t outlet;
    // The VDS takes two spools in each of its chambers.
    const int bays = 2 * static_cast<int>(vds.zones.size());
    CHECK(unit_art_lane_place(art, bays - 1, spool, outlet));
    CHECK_FALSE(unit_art_lane_place(art, bays, spool, outlet));
    // Nothing reports what the dryer holds, yet each bay shows filament, and neighbours
    // differ in color so the spools read apart.
    CHECK_FALSE(lv_obj_is_hidden(unit_art_lane_color_obj(art, 0)));
    CHECK_FALSE(lv_obj_is_hidden(unit_art_lane_color_obj(art, bays - 1)));
    CHECK_FALSE(
        lv_color_eq(lv_obj_get_style_image_recolor(unit_art_lane_color_obj(art, 0), LV_PART_MAIN),
                    lv_obj_get_style_image_recolor(unit_art_lane_color_obj(art, 1), LV_PART_MAIN)));

    unit_art_set_drawing(art, "");
    CHECK(lv_obj_is_hidden(art));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: a fitted drawing fills its box, not the frame it was baked in",
                 "[ams][unit-art]") {
    const AmsSystemInfo info = ace_system();
    lv_obj_t* box = lv_obj_create(test_screen());
    lv_obj_set_style_pad_all(box, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(box, 0, LV_PART_MAIN);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
    lv_obj_t* art = unit_art_create(box, UnitArtTier::Full);
    lv_obj_align(art, LV_ALIGN_CENTER, 0, 0);
    unit_art_set_fit_drawing(art, true);

    // A wide, short box and a narrow, tall one: the drawing meets the limiting side each time.
    for (const auto& [box_w, box_h] : {std::pair{300, 100}, std::pair{120, 300}}) {
        lv_obj_set_size(box, box_w, box_h);
        lv_obj_set_size(art, lv_pct(100), lv_pct(100));
        unit_art_set_unit(art, info, 0);
        lv_obj_update_layout(box);
        // Rendered once, at the fitted size.
        std::vector<int32_t> rows;
        CHECK(unit_art_row_right_edges(art, rows));

        lv_area_t drawn;
        REQUIRE(unit_art_drawn_area(art, drawn));
        lv_area_t art_at;
        lv_obj_get_coords(art, &art_at);
        lv_area_t box_at;
        lv_obj_get_coords(box, &box_at);
        lv_area_move(&drawn, art_at.x1 - box_at.x1, art_at.y1 - box_at.y1);
        CAPTURE(box_w, box_h, drawn.x1, drawn.y1, drawn.x2, drawn.y2);
        // Inside the box, centered, and touching it on the limiting side.
        CHECK(drawn.x1 >= -1);
        CHECK(drawn.y1 >= -1);
        CHECK(drawn.x2 <= box_w + 1);
        CHECK(drawn.y2 <= box_h + 1);
        CHECK(std::abs((drawn.x1 + drawn.x2) - box_w) <= 2);
        CHECK(std::abs((drawn.y1 + drawn.y2) - box_h) <= 2);
        const bool fills_w = lv_area_get_width(&drawn) >= box_w - 2;
        const bool fills_h = lv_area_get_height(&drawn) >= box_h - 2;
        CHECK((fills_w || fills_h));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: flattens again at a new size",
                 "[ams][unit-art][overview-tiles]") {
    const AmsSystemInfo info = ace_system();
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 80, 60);
    unit_art_set_unit(art, info, 0);
    REQUIRE(unit_art_is_flattened(art));
    lv_obj_t* flat = lv_obj_get_child(art, 1);
    REQUIRE(lv_image_get_src_width(flat) == 80);

    lv_obj_set_size(art, 120, 90);
    unit_art_set_unit(art, info, 0);

    CHECK(lv_image_get_src_width(flat) == 120);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art widget: a new lane count builds that count's layers",
                 "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    unit_art_set_unit(art, emu_system(5), 0);
    CHECK_FALSE(lv_obj_is_hidden(art));
    REQUIRE(unit_art_lane_color_obj(art, 4) != nullptr);
    CHECK(unit_art_detail::layer_file(art, unit_art_lane_color_obj(art, 4))
              .find("units/emu/5/thumb_lane4.png") != std::string::npos);

    unit_art_set_unit(art, emu_system(2), 0);
    CHECK(unit_art_lane_color_obj(art, 1) != nullptr);
    CHECK(unit_art_lane_color_obj(art, 2) == nullptr);

    unit_art_set_unit(art, emu_system(7), 0);
    CHECK(lv_obj_is_hidden(art));
}

TEST_CASE("unit art: a feeder look comes from its dev switch", "[ams][unit-art]") {
    CHECK(parse_feeder_look("stubs") == FeederLook::Stubs);
    CHECK(parse_feeder_look("spools") == FeederLook::Spools);
    CHECK(parse_feeder_look(nullptr) == FeederLook::Spools);
    CHECK(parse_feeder_look("nonsense") == FeederLook::Spools);
}

TEST_CASE("unit art: only a unit with a stub look loads it", "[ams][unit-art]") {
    const auto* feeder = tray::unit_shell_by_id("mmx");
    const auto* ace = tray::unit_shell_by_id("ace_pro");
    REQUIRE(feeder != nullptr);
    REQUIRE(ace != nullptr);
    CHECK(unit_art_base_stem(*feeder, 4, UnitArtTier::Thumb, FeederLook::Stubs) ==
          "assets/images/units/mmx/stubs/thumb");
    CHECK(unit_art_base_stem(*feeder, 4, UnitArtTier::Full, FeederLook::Spools) ==
          "assets/images/units/mmx/full");
    CHECK(unit_art_base_stem(*ace, 4, UnitArtTier::Full, FeederLook::Stubs) ==
          "assets/images/units/ace_pro/full");
}

TEST_CASE("unit art glow: only a drying unit on a capable board glows", "[ams][unit-art][glow]") {
    CHECK(unit_art_glow_for(true, true, false) == UnitArtGlow::Pulsing);
    CHECK(unit_art_glow_for(true, false, false) == UnitArtGlow::Steady);
    CHECK(unit_art_glow_for(false, true, false) == UnitArtGlow::Off);
    CHECK(unit_art_glow_for(true, true, true) == UnitArtGlow::Off);
    CHECK(unit_art_glow_for(true, false, true) == UnitArtGlow::Off);
}

TEST_CASE("unit art glow: the chamber lights around the lanes, not the case",
          "[ams][unit-art][glow]") {
    constexpr int kSide = 48;
    const auto at = [](const std::vector<uint8_t>& px, int x, int y) {
        return px[static_cast<size_t>(y * kSide + x)];
    };
    std::vector<uint8_t> lanes(kSide * kSide, 0);
    for (int y = 12; y < 24; ++y)
        for (int x = 12; x < 36; ++x)
            lanes[static_cast<size_t>(y * kSide + x)] = 255;
    std::vector<uint8_t> front(kSide * kSide, 0);

    const auto open = unit_art_chamber_mask(lanes, front, kSide, kSide);
    REQUIRE(open.size() == lanes.size());
    CHECK(at(open, 24, 18) == 255);
    CHECK(at(open, 24, 25) > 0);  // spreads a little past the lane
    CHECK(at(open, 24, 40) == 0); // and no further

    for (int y = 16; y < 24; ++y)
        for (int x = 0; x < kSide; ++x)
            front[static_cast<size_t>(y * kSide + x)] = y < 20 ? 64 : 255; // glass, then case
    const auto shaded = unit_art_chamber_mask(lanes, front, kSide, kSide);
    CHECK(at(shaded, 24, 14) == 255);
    CHECK(at(shaded, 24, 18) == 191);
    CHECK(at(shaded, 24, 22) == 0);

    CHECK(unit_art_chamber_mask(lanes, front, kSide, kSide + 1).empty());
}

TEST_CASE("unit art glow: strength stays inside the drawing and under its peak",
          "[ams][unit-art][glow]") {
    CHECK(unit_art_glow_alpha(0, 255) == 0);
    CHECK(unit_art_glow_alpha(255, 0) == 0);
    CHECK(unit_art_glow_alpha(255, 255) == 150);
    CHECK(unit_art_glow_alpha(128, 255) < 150);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art glow: lights only part of the drawing",
                 "[ams][unit-art][glow]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 120, 120);
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_is_flattened(art));
    unit_art_set_glow(art, UnitArtGlow::Steady);
    REQUIRE(unit_art_glow_obj(art) != nullptr);
    lv_obj_t* flat = lv_obj_get_child(art, 1);
    const auto* flat_buf = static_cast<const lv_draw_buf_t*>(lv_image_get_src(flat));
    const auto* glow_buf =
        static_cast<const lv_draw_buf_t*>(lv_image_get_src(unit_art_glow_obj(art)));
    int drawn = 0;
    int lit = 0;
    for (int y = 0; y < 120; ++y) {
        const auto* f = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(flat_buf, 0, y));
        const auto* g = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(glow_buf, 0, y));
        for (int x = 0; x < 120; ++x) {
            drawn += f[x * 4 + 3] > 200 ? 1 : 0;
            lit += g[x * 4 + 3] > 0 ? 1 : 0;
        }
    }
    REQUIRE(drawn > 0);
    CHECK(lit > 0);
    CAPTURE(drawn, lit);
    CHECK(lit * 100 < drawn * 70);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art glow: pulses, holds steady, and stops",
                 "[ams][unit-art][glow]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(art, 40, 40);
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_is_flattened(art));

    unit_art_set_glow(art, UnitArtGlow::Pulsing);
    lv_obj_t* glow = unit_art_glow_obj(art);
    REQUIRE(glow != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(glow));
    lv_anim_t* pulse = lv_anim_get(glow, nullptr);
    REQUIRE(pulse != nullptr);
    CHECK(pulse->start_value < pulse->end_value);
    CHECK(pulse->repeat_cnt == LV_ANIM_REPEAT_INFINITE);
    pulse->act_time = 77;
    unit_art_set_glow(art, UnitArtGlow::Pulsing); // every refresh repeats this
    CHECK(lv_anim_get(glow, nullptr)->act_time == 77);

    unit_art_set_glow(art, UnitArtGlow::Steady);
    CHECK(lv_anim_get(glow, nullptr) == nullptr);
    CHECK_FALSE(lv_obj_is_hidden(glow));
    CHECK(lv_obj_get_style_image_opa(glow, LV_PART_MAIN) == LV_OPA_COVER);

    unit_art_set_glow(art, UnitArtGlow::Pulsing);
    unit_art_set_glow(art, UnitArtGlow::Off);
    CHECK(lv_anim_get(glow, nullptr) == nullptr);
    CHECK(lv_obj_is_hidden(glow));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art glow: a new drawing gets a new glow",
                 "[ams][unit-art][glow]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(art, 40, 40);
    AmsSystemInfo info = ace_system();
    unit_art_set_unit(art, info, 0);
    unit_art_set_glow(art, UnitArtGlow::Pulsing);
    lv_obj_t* glow = unit_art_glow_obj(art);
    REQUIRE(glow != nullptr);
    const void* before = lv_image_get_src(glow);

    info.units[0].slots[0].color_rgb = 0x00ff00;
    unit_art_set_unit(art, info, 0);
    unit_art_set_glow(art, UnitArtGlow::Pulsing);
    CHECK(lv_image_get_src(glow) != before);
    CHECK_FALSE(lv_obj_is_hidden(glow));

    unit_art_set_unit(art, emu_system(4), 0); // another shell rebuilds every child
    CHECK(unit_art_glow_obj(art) == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art glow: its pulse dies with the widget",
                 "[ams][unit-art][glow]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(art, 40, 40);
    unit_art_set_unit(art, ace_system(), 0);
    unit_art_set_glow(art, UnitArtGlow::Pulsing);
    lv_obj_t* glow = unit_art_glow_obj(art);
    REQUIRE(lv_anim_get(glow, nullptr) != nullptr);
    lv_obj_delete(art);
    CHECK(lv_anim_get(glow, nullptr) == nullptr);
}

namespace {

/// The pixel at @p radius flange radii from the middle of @p lane's axis, straight up its
/// flange's z, in a widget @p w wide that holds the drawing exactly.
lv_point_t lane_point(const tray::UnitArtGeom& geom, int lane, float radius, int32_t w) {
    const tray::ArtLaneGeom& g = geom.lane[lane];
    const float x = (g.far_x + g.near_x) / 2 + radius * g.ez_x;
    const float y = (g.far_y + g.near_y) / 2 + radius * g.ez_y;
    return {(int32_t)std::lround(x * w), (int32_t)std::lround(y * w)};
}

uint8_t mask_at(lv_obj_t* image, lv_point_t p) {
    const auto* mask =
        static_cast<const lv_draw_buf_t*>(lv_obj_get_style_bitmap_mask_src(image, LV_PART_MAIN));
    return mask ? *static_cast<const uint8_t*>(lv_draw_buf_goto_xy(mask, p.x, p.y)) : 255;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: a part-wound lane shows its filament that far out",
                 "[ams][unit-art][fill]") {
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("ace_pro", 4);
    REQUIRE(geom != nullptr);
    AmsSystemInfo info = ace_system();
    for (SlotInfo& s : info.units[0].slots) {
        s.total_weight_g = 1000.0f;
        s.remaining_weight_g = 1000.0f;
    }
    info.units[0].slots[1].remaining_weight_g = 500.0f;
    info.units[0].slots[2].remaining_weight_g = 100.0f;
    const int32_t w = 300;
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, w, (int32_t)std::lround(w / geom->aspect));
    unit_art_set_unit(art, info, 0);

    CHECK(unit_art_lane_fill_pct(art, 0) == 100);
    CHECK(unit_art_lane_fill_pct(art, 1) == 50);
    CHECK(unit_art_lane_fill_pct(art, 2) == 10);
    // A full spool is not masked; a half one shows filament inside its wound radius only.
    CHECK(lv_obj_get_style_bitmap_mask_src(unit_art_lane_color_obj(art, 0), LV_PART_MAIN) ==
          nullptr);
    const tray::ArtLaneGeom& g = geom->lane[1];
    const float half = tray::wound_radius(g.core, g.wound, 0.5f);
    lv_obj_t* lane1 = unit_art_lane_color_obj(art, 1);
    CHECK(mask_at(lane1, lane_point(*geom, 1, half - 0.1f, w)) == 255);
    CHECK(mask_at(lane1, lane_point(*geom, 1, half + 0.1f, w)) == 0);
    // Refilled, the mask goes.
    info.units[0].slots[1].remaining_weight_g = 1000.0f;
    unit_art_set_unit(art, info, 0);
    CHECK(unit_art_lane_fill_pct(art, 1) == 100);
    CHECK(lv_obj_get_style_bitmap_mask_src(lane1, LV_PART_MAIN) == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: a new fill or drawing frees the buffers it replaces",
                 "[ams][unit-art][fill]") {
    AmsSystemInfo four = ace_system(4);
    AmsSystemInfo two = emu_system(2);
    for (AmsSystemInfo* info : {&four, &two})
        for (SlotInfo& s : info->units[0].slots) {
            s.total_weight_g = 1000.0f;
            s.remaining_weight_g = 500.0f;
        }
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 640, 400); // each lane's A8 mask is big enough for the spy to count
    BufAllocSpy bufs;
    unit_art_set_unit(art, four, 0);
    process_lvgl(20);
    const size_t settled = bufs.live_bytes;
    REQUIRE(bufs.allocations >= 3);

    for (int i = 0; i < 6; ++i) {
        // A new part fill, a refill that lifts a mask, then the other drawing and back.
        four.units[0].slots[1].remaining_weight_g = 300.0f + 10.0f * (float)i;
        unit_art_set_unit(art, four, 0);
        four.units[0].slots[2].remaining_weight_g = 1000.0f;
        unit_art_set_unit(art, four, 0);
        four.units[0].slots[1].remaining_weight_g = 500.0f;
        four.units[0].slots[2].remaining_weight_g = 500.0f;
        unit_art_set_unit(art, two, 0);
        process_lvgl(20);
        unit_art_set_unit(art, four, 0);
        process_lvgl(20);
    }

    CHECK(bufs.live_bytes == settled);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: places each lane's spool and outlet from the bake",
                 "[ams][unit-art][geometry]") {
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("ace_pro", 4);
    REQUIRE(geom != nullptr);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    // A widget wider than the drawing centers it.
    const int32_t h = 200, dw = (int32_t)std::lround(h * geom->aspect);
    lv_obj_set_size(art, dw + 40, h);
    unit_art_set_unit(art, ace_system(), 0);
    lv_area_t spool;
    lv_point_t outlet;
    REQUIRE(unit_art_lane_place(art, 2, spool, outlet));
    const tray::ArtLaneGeom& g = geom->lane[2];
    CHECK(std::abs(spool.x1 - (20 + (int32_t)std::lround(g.box_x0 * dw))) <= 1);
    CHECK(std::abs(spool.y1 - (int32_t)std::lround(g.box_y0 * dw)) <= 1);
    CHECK(std::abs(outlet.x - (20 + (int32_t)std::lround(g.outlet_x * dw))) <= 1);
    CHECK(std::abs(outlet.y - (int32_t)std::lround(g.outlet_y * dw)) <= 1);
    CHECK_FALSE(unit_art_lane_place(art, 4, spool, outlet));
}

namespace {

AmsSystemInfo turtle_system() {
    AmsSystemInfo info = ace_system();
    info.type = AmsType::AFC;
    info.units[0].name = "Turtle_1";
    for (SlotInfo& s : info.units[0].slots)
        s = slot(SlotStatus::AVAILABLE, 0x40e0d0);
    return info;
}

} // namespace

namespace {

/// The composed drawing's pixel at (@p x, @p y), 0xAARRGGBB.
uint32_t pixel(lv_obj_t* art, int32_t x, int32_t y) {
    lv_draw_buf_t* snap = lv_snapshot_take(art, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const auto* px = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(snap, x, y));
    const uint32_t v = (uint32_t)px[3] << 24 | (uint32_t)px[2] << 16 | (uint32_t)px[1] << 8 | px[0];
    lv_draw_buf_destroy(snap);
    return v;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "unit art: a translucent lane shows checks over its tint",
                 "[ams][unit-art][translucent]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 230, 195);
    AmsSystemInfo info = turtle_system();
    info.units[0].slots[0].translucent = true;
    unit_art_set_unit(art, info, 0);
    lv_obj_t* checks = lv_obj_find_by_name(art, "lane0_checks");
    REQUIRE(checks != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(checks));
    CHECK(lv_image_get_src(checks) != nullptr);
    // It covers the lane's spool, not the whole drawing.
    lv_obj_update_layout(art);
    CHECK(lv_obj_get_width(checks) < lv_obj_get_width(art) / 2);
    CHECK(lv_obj_get_x(checks) > 0);
    lv_obj_t* opaque = lv_obj_find_by_name(art, "lane1_checks");
    REQUIRE(opaque != nullptr);
    CHECK(lv_obj_is_hidden(opaque));

    info.units[0].slots[0].translucent = false;
    unit_art_set_unit(art, info, 0);
    CHECK(lv_obj_is_hidden(checks));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art: composes back to front, lanes left to right",
                 "[ams][unit-art][marks]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 230, 195);
    unit_art_set_unit(art, turtle_system(), 0);
    std::vector<std::string> want = {"back"};
    for (int lane = 0; lane < 4; ++lane) {
        const std::string n = "lane" + std::to_string(lane);
        // A spool-only stack dims by recoloring itself, with no layer of its own.
        // Its ghost rim stands in its own place in the depth, so nearer lanes cover it.
        // A translucent filament's checks lie over its tint, under its shade.
        for (const char* part : {"_glow", "_body", "_tint", "_checks", "_shade", "_rim"})
            want.push_back(n + part);
    }
    want.push_back("front");
    // A faulted sensor shows over everything it is drawn in.
    want.push_back("sensor_faults");
    CHECK(unit_art_compose_order(art) == want);

    // A thumbnail carries each lane's stack but no marks.
    lv_obj_t* thumb = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(thumb, 40, 34);
    unit_art_set_unit(thumb, turtle_system(), 0);
    const std::vector<std::string> order = unit_art_compose_order(thumb);
    CHECK(order.front() == "back");
    CHECK(order[1] == "lane0_body");
    CHECK(order.back() == "front");
    CHECK(std::none_of(order.begin(), order.end(),
                       [](const std::string& n) { return n.find("_glow") != std::string::npos; }));

    // A drawing whose stacks hold more than their spools dims each spool with its own silhouette,
    // just in front of the stack.
    AmsSystemInfo emu_info = turtle_system();
    emu_info.units[0].name = "EMU Turtle_1";
    lv_obj_t* emu = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(emu, 230, 195);
    unit_art_set_unit(emu, emu_info, 0);
    const std::vector<std::string> emu_order = unit_art_compose_order(emu);
    for (int lane = 0; lane < 4; ++lane) {
        const std::string n = "lane" + std::to_string(lane);
        const auto shade = std::find(emu_order.begin(), emu_order.end(), n + "_shade");
        REQUIRE(shade != emu_order.end());
        REQUIRE(shade + 1 != emu_order.end());
        CHECK(*(shade + 1) == n + "_dim");
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art: its layers never take a tap", "[ams][unit-art]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 230, 195);
    unit_art_set_unit(art, turtle_system(), 0);
    lv_obj_t* back = lv_obj_find_by_name(art, "back");
    REQUIRE(back != nullptr);
    lv_obj_t* layers = lv_obj_get_parent(back);
    REQUIRE(layers != art);
    CHECK_FALSE(lv_obj_is_clickable(layers));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art marks: a ghost's dashed rims draw round its own lane",
                 "[ams][unit-art][marks]") {
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("box_turtle", 4);
    REQUIRE(geom != nullptr);
    const int32_t w = 230, h = (int32_t)std::lround(w / geom->aspect);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, w, h);
    unit_art_set_unit(art, turtle_system(), 0);
    lv_obj_update_layout(art);
    const auto shot = [&] {
        lv_draw_buf_t* snap = lv_snapshot_take(art, LV_COLOR_FORMAT_ARGB8888);
        REQUIRE(snap != nullptr);
        std::vector<uint32_t> px((size_t)w * h);
        for (int32_t y = 0; y < h; ++y)
            for (int32_t x = 0; x < w; ++x) {
                const auto* p = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(snap, x, y));
                px[(size_t)y * w + x] = (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
            }
        lv_draw_buf_destroy(snap);
        return px;
    };
    const std::vector<uint32_t> before = shot();
    std::vector<UnitArtLaneMark> marks(4);
    marks[3].ghost = true;
    unit_art_set_lane_marks(art, marks);
    const std::vector<uint32_t> after = shot();
    int32_t min_x = w;
    for (int32_t y = 0; y < h; ++y)
        for (int32_t x = 0; x < w; ++x)
            if (before[(size_t)y * w + x] != after[(size_t)y * w + x])
                min_x = std::min(min_x, x);
    // Everything the ghost changes is in the fourth lane's own span, rims included.
    REQUIRE(min_x < w);
    CHECK(min_x >= (int32_t)std::floor(geom->lane[2].box_x0 * w));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art marks: a lane's glow lights open space, never the spool in front",
                 "[ams][unit-art][marks]") {
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("box_turtle", 4);
    REQUIRE(geom != nullptr);
    const int32_t w = 230, h = (int32_t)std::lround(w / geom->aspect);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, w, h);
    unit_art_set_unit(art, turtle_system(), 0);
    const tray::ArtLaneGeom& g = geom->lane[1];
    const tray::ArtLaneGeom& next = geom->lane[2];
    // Lane 2's filament, standing in front of lane 1, and the open air above lane 1's far
    // flange, a third of a flange radius out.
    const int32_t fx = (int32_t)std::lround((next.far_x + next.near_x) / 2 * w);
    const int32_t fy = (int32_t)std::lround((next.far_y + next.near_y) / 2 * w);
    const int32_t ox = (int32_t)std::lround((g.far_x + 1.3f * g.ez_x) * w);
    const int32_t oy = (int32_t)std::lround((g.far_y + 1.3f * g.ez_y) * w);
    const uint32_t front_before = pixel(art, fx, fy), open_before = pixel(art, ox, oy);

    std::vector<UnitArtLaneMark> marks(4);
    marks[1].glow = true;
    marks[1].color = lv_color_hex(0x2080ff);
    unit_art_set_lane_marks(art, marks);
    CHECK(unit_art_lane_mark(art, 1).glow);
    CHECK(pixel(art, fx, fy) == front_before);
    const uint32_t open_after = pixel(art, ox, oy);
    CHECK(open_after != open_before);
    CHECK((open_after & 0xff) > (open_before & 0xff)); // more blue

    // Unmarked, the drawing is as it was.
    unit_art_set_lane_marks(art, std::vector<UnitArtLaneMark>(4));
    CHECK(pixel(art, ox, oy) == open_before);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art marks: a missing bay dims its own spool, nothing else",
                 "[ams][unit-art][marks]") {
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("box_turtle", 4);
    REQUIRE(geom != nullptr);
    const int32_t w = 230, h = (int32_t)std::lround(w / geom->aspect);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, w, h);
    unit_art_set_unit(art, turtle_system(), 0);
    auto mid = [&](int lane) {
        const tray::ArtLaneGeom& l = geom->lane[lane];
        return std::pair{(int32_t)std::lround((l.far_x + l.near_x) / 2 * w),
                         (int32_t)std::lround((l.far_y + l.near_y) / 2 * w)};
    };
    const auto [mx, my] = mid(1);
    const auto [nx, ny] = mid(2);
    const uint32_t mine = pixel(art, mx, my), beside = pixel(art, nx, ny);
    std::vector<UnitArtLaneMark> marks(4);
    marks[1].dim = true;
    unit_art_set_lane_marks(art, marks);
    // The spool fades toward the card as if the card's color lay over it at the dim's opacity,
    // within the rounding LVGL's recolor and blend each add.
    const uint32_t dimmed = pixel(art, mx, my);
    const lv_color_t want =
        lv_color_mix(theme_manager_get_color("card_bg"), lv_color_hex(mine & 0xffffff), 150);
    CHECK(dimmed != mine);
    CHECK(std::abs((int)((dimmed >> 16) & 0xff) - want.red) <= 4);
    CHECK(std::abs((int)((dimmed >> 8) & 0xff) - want.green) <= 4);
    CHECK(std::abs((int)(dimmed & 0xff) - want.blue) <= 4);
    CHECK(pixel(art, nx, ny) == beside);

    // Undimmed, the spool is as it was.
    unit_art_set_lane_marks(art, std::vector<UnitArtLaneMark>(4));
    CHECK(pixel(art, mx, my) == mine);
}

namespace {
/// The `lane_order` the bake recorded in @p unit_dir's manifest.
std::vector<int> manifest_lane_order(const std::string& unit_dir) {
    std::ifstream in("assets/images/units/" + unit_dir + "/manifest.json");
    std::stringstream text;
    text << in.rdbuf();
    const nlohmann::json manifest = nlohmann::json::parse(text.str(), nullptr, false);
    std::vector<int> order;
    if (manifest.is_object() && manifest.contains("lane_order"))
        for (const auto& lane : manifest["lane_order"])
            order.push_back(lane.get<int>());
    return order;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: lane stacks compose in the bake's painter order",
                 "[ams][unit-art][draw_order]") {
    // The Yammu paints its rows back to front, not in lane order.
    AmsSystemInfo info = rail_system("YAMMU", "Other", 4, PathTopology::HUB);
    info.units.push_back(info.units[0]);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    unit_art_set_unit(art, info, 1, false, UnitArtScope::Device);

    const std::vector<int> order = manifest_lane_order("yammu");
    REQUIRE(order.size() == 8);
    std::vector<int> sorted = order;
    std::sort(sorted.begin(), sorted.end());
    REQUIRE(sorted != order); // a drawing that does not paint in lane order
    for (size_t pos = 1; pos < order.size(); ++pos) {
        CAPTURE(pos, order[pos - 1], order[pos]);
        lv_obj_t* behind = unit_art_lane_color_obj(art, order[pos - 1]);
        lv_obj_t* front = unit_art_lane_color_obj(art, order[pos]);
        REQUIRE(behind != nullptr);
        REQUIRE(front != nullptr);
        CHECK(lv_obj_get_index(behind) < lv_obj_get_index(front));
    }
}

namespace {

/// A lane feeding a print at @p feed_centimm, as decide_spool_spin turns it.
SpoolSpin feeding_spin(int lane, int feed_centimm) {
    SpoolSpinInput in;
    in.lane = lane;
    in.current_slot = lane;
    in.printing = true;
    in.lane_active_loaded = true;
    in.extruder_velocity_centimm = feed_centimm;
    in.animations_enabled = true;
    return decide_spool_spin(in);
}

/// The alpha the spin image of @p lane draws at @p x, @p y of the widget.
int spin_alpha_at(lv_obj_t* art, int lane, int32_t x, int32_t y, bool far_flange = false) {
    lv_obj_t* image = unit_art_lane_spin_obj(art, lane, far_flange);
    REQUIRE(image != nullptr);
    lv_obj_update_layout(art);
    const auto* buf = static_cast<const lv_draw_buf_t*>(lv_image_get_src(image));
    REQUIRE(buf != nullptr);
    const int32_t px = x - lv_obj_get_x(image), py = y - lv_obj_get_y(image);
    if (px < 0 || py < 0 || px >= (int32_t)buf->header.w || py >= (int32_t)buf->header.h)
        return 0;
    return static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, px, py))[3];
}

std::vector<uint8_t> spin_pixels(lv_obj_t* art, int lane) {
    const auto* buf =
        static_cast<const lv_draw_buf_t*>(lv_image_get_src(unit_art_lane_spin_obj(art, lane)));
    return {buf->data, buf->data + buf->data_size};
}

} // namespace

TEST_CASE_METHOD(
    LVGLTestFixture,
    "unit art spin: the feeding lane's vents turn while it feeds and hold when stopped",
    "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_is_flattened(art));

    unit_art_set_lane_spin(art, 3, feeding_spin(3, 400)); // a typical print's 4 mm/s
    REQUIRE(unit_art_lane_spin_obj(art, 3) != nullptr);
    process_lvgl(20);
    const auto start = spin_pixels(art, 3);
    process_lvgl(1000);
    const float turned = unit_art_lane_spin_angle(art, 3);
    // At print flow the floor sets the pace: a whole turn in kSpoolSpinFloorTurnS at most. A
    // feed turns the face positively: its front edge moves down toward the outlet.
    CHECK(turned >= 360.0f / kSpoolSpinFloorTurnS * 0.8f);
    CHECK(turned <= 180.0f);
    const bool redrawn = spin_pixels(art, 3) != start;
    CHECK(redrawn);
    // Only the feeding lane turns.
    CHECK(unit_art_lane_spin_obj(art, 0) == nullptr);
    CHECK(unit_art_lane_spin_angle(art, 0) == 0.0f);

    // The ACE's outlets stand in front of and below its spools: paying out turns the flange's
    // front edge down, from its back toward up, and winding back turns it the other way.
    unit_art_set_lane_spin(art, 3, SpoolSpin{-1, feeding_spin(3, 400).step_ms});
    const float before_retract = unit_art_lane_spin_angle(art, 3);
    process_lvgl(500);
    CHECK(unit_art_lane_spin_angle(art, 3) < before_retract);

    unit_art_set_lane_spin(art, 3, SpoolSpin{});
    const float held = unit_art_lane_spin_angle(art, 3);
    const auto stopped = spin_pixels(art, 3);
    process_lvgl(1000);
    CHECK(unit_art_lane_spin_angle(art, 3) == held);
    const bool still = spin_pixels(art, 3) == stopped;
    CHECK(still);
    CHECK_FALSE(lv_obj_is_hidden(unit_art_lane_spin_obj(art, 3))); // it keeps its angle in view
    // A stopped spool keeps no layers to redraw it: a refresh shows it at rest in the flat image.
    unit_art_set_unit(art, ace_system(), 0);
    CHECK(lv_obj_is_hidden(unit_art_lane_spin_obj(art, 3)));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art spin: a turning spool stays behind the unit's base as a still one does",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271); // the bake's own size: one baked pixel per drawn pixel
    unit_art_set_unit(art, ace_system(), 0);
    lv_obj_update_layout(art);
    lv_draw_buf_t* still = lv_snapshot_take(art, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(still != nullptr);

    unit_art_set_lane_spin(art, 0, feeding_spin(0, 400));
    REQUIRE(unit_art_lane_spin_obj(art, 0) != nullptr);
    process_lvgl(600);
    REQUIRE(unit_art_lane_spin_angle(art, 0) != 0.0f);
    lv_draw_buf_t* turning = lv_snapshot_take(art, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(turning != nullptr);

    // Lane 0's flanges reach down behind the ACE's opaque front panel (rows 168-185 of the
    // bake under the lane, its front layer fully opaque there): nothing of them shows through.
    int differing = 0;
    for (int32_t y = 168; y <= 185; ++y)
        for (int32_t x = 85; x <= 118; ++x) {
            const auto* a = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(still, x, y));
            const auto* b = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(turning, x, y));
            for (int ch = 0; ch < 4; ++ch)
                if (std::abs(int(a[ch]) - int(b[ch])) > 6) {
                    ++differing;
                    break;
                }
        }
    lv_draw_buf_destroy(still);
    lv_draw_buf_destroy(turning);
    CHECK(differing == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art spin: a spin asked off screen turns once it is shown",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    lv_obj_set_hidden(art, true); // an overlay still sliding in, or a page scrolled away
    unit_art_set_lane_spin(art, 3, feeding_spin(3, 400));
    process_lvgl(500);
    CHECK(unit_art_lane_spin_angle(art, 3) == 0.0f);
    lv_obj_set_hidden(art, false);
    lv_refr_now(nullptr); // the test display draws only when told to
    process_lvgl(1000);
    CHECK(unit_art_lane_spin_angle(art, 3) > 0.0f);

    // Hidden mid-turn it stands still, and turns on when shown again.
    lv_obj_set_hidden(art, true);
    process_lvgl(100);
    const float held = unit_art_lane_spin_angle(art, 3);
    process_lvgl(500);
    CHECK(unit_art_lane_spin_angle(art, 3) == held);
    lv_obj_set_hidden(art, false);
    lv_refr_now(nullptr);
    process_lvgl(500);
    CHECK(unit_art_lane_spin_angle(art, 3) != held);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art spin: spools stand still while the display sleeps",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    unit_art_set_lane_spin(art, 3, feeding_spin(3, 400));
    process_lvgl(200);
    unit_art_set_display_asleep(true);
    const float asleep = unit_art_lane_spin_angle(art, 3);
    CHECK(lv_anim_get(unit_art_lane_spin_obj(art, 3), nullptr) == nullptr);
    process_lvgl(1000);
    CHECK(unit_art_lane_spin_angle(art, 3) == asleep);
    unit_art_set_display_asleep(false);
    process_lvgl(500);
    CHECK(unit_art_lane_spin_angle(art, 3) != asleep);
}

namespace {

/// Runs from a scratch directory that holds @p unit's baked art minus @p dropped, so a bake
/// with a missing layer can be drawn without touching a shipped asset.
class ScopedBakeMissing {
  public:
    ScopedBakeMissing(const std::string& unit, const std::string& dropped)
        : previous_(std::filesystem::current_path()),
          root_(std::filesystem::temp_directory_path() /
                ("helix-unit-art-" + std::to_string(::getpid()))) {
        namespace fs = std::filesystem;
        const fs::path dest = root_ / "assets" / "images" / "units" / unit;
        fs::create_directories(dest);
        for (const auto& entry : fs::directory_iterator(previous_ / "assets/images/units" / unit))
            if (entry.is_regular_file() && entry.path().filename() != dropped)
                fs::copy_file(entry.path(), dest / entry.path().filename());
        fs::current_path(root_);
    }
    ~ScopedBakeMissing() {
        std::error_code ec;
        std::filesystem::current_path(previous_, ec);
        std::filesystem::remove_all(root_, ec);
    }

  private:
    std::filesystem::path previous_;
    std::filesystem::path root_;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art spin: a bake missing its turning vents leaves the lane still",
                 "[ams][unit-art][spool_spin]") {
    ScopedBakeMissing bake("ace_pro", "full_vents.png");
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_is_flattened(art));
    unit_art_set_lane_spin(art, 3, feeding_spin(3, 400));
    process_lvgl(500);
    CHECK(unit_art_lane_spin_obj(art, 3) == nullptr);
    CHECK(unit_art_lane_spin_angle(art, 3) == 0.0f);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art spin: a rebuilt drawing leaves no old spin turning",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    unit_art_set_lane_spin(art, 3, feeding_spin(3, 400));
    lv_obj_t* old = unit_art_lane_spin_obj(art, 3);
    REQUIRE(lv_anim_get(old, nullptr) != nullptr);
    // The old image is deleted later; its animation must not outlive the rebuild meanwhile.
    unit_art_set_unit(art, rail_system("YAMMU", "Other", 4, PathTopology::HUB), 0);
    REQUIRE(unit_art_lane_spin_obj(art, 3) != old);
    CHECK(lv_anim_get(old, nullptr) == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art spin: a spool in front covers a turning one",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("ace_pro", 4);
    REQUIRE(geom != nullptr);
    REQUIRE(geom->spins);
    const float aspect = geom->aspect;
    const float drawn_w = std::min(320.0f, 271.0f * aspect);
    const float ox = (320.0f - drawn_w) / 2, oy = (271.0f - drawn_w / aspect) / 2;
    const auto near_center = [&](int lane, int32_t& x, int32_t& y) {
        x = (int32_t)std::lround(ox + geom->lane[lane].near_x * drawn_w);
        y = (int32_t)std::lround(oy + geom->lane[lane].near_y * drawn_w);
    };
    for (int lane : {0, 3})
        unit_art_set_lane_spin(art, lane, feeding_spin(lane, 400));
    process_lvgl(200);
    int32_t x = 0, y = 0;
    // The last lane's near flange stands in front of everything; lane 0's has lane 1 over it.
    near_center(3, x, y);
    CHECK(spin_alpha_at(art, 3, x, y) == 255);
    near_center(0, x, y);
    CHECK(spin_alpha_at(art, 0, x, y) == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art spin: a thumbnail never turns",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(art, 40, 40);
    unit_art_set_unit(art, ace_system(), 0);
    unit_art_set_lane_spin(art, 1, feeding_spin(1, 400));
    process_lvgl(200);
    CHECK(unit_art_lane_spin_obj(art, 1) == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art spin: the far flange turns with the near one",
                 "[ams][unit-art][spool_spin]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 320, 271);
    unit_art_set_unit(art, ace_system(), 0);
    unit_art_set_lane_spin(art, 0, feeding_spin(0, 400));
    lv_obj_t* far = unit_art_lane_spin_obj(art, 0, /*far_flange=*/true);
    REQUIRE(far != nullptr);
    REQUIRE(far != unit_art_lane_spin_obj(art, 0));
    process_lvgl(20);
    const auto* buf = static_cast<const lv_draw_buf_t*>(lv_image_get_src(far));
    const std::vector<uint8_t> start(buf->data, buf->data + buf->data_size);
    process_lvgl(1000);
    buf = static_cast<const lv_draw_buf_t*>(lv_image_get_src(far));
    const bool redrawn = std::vector<uint8_t>(buf->data, buf->data + buf->data_size) != start;
    CHECK(redrawn);
    // Its center stands behind the core, which covers it.
    const tray::UnitArtGeom* geom = tray::unit_art_geometry("ace_pro", 4);
    REQUIRE(geom != nullptr);
    const int32_t x = (int32_t)std::lround(geom->lane[0].far_x * 320.0f);
    const int32_t y = (int32_t)std::lround(geom->lane[0].far_y * 320.0f);
    CHECK(spin_alpha_at(art, 0, x, y, /*far_flange=*/true) == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art widget: its row outline is read only from an image of its current size",
                 "[ams][unit-art][bypass]") {
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Thumb);
    lv_obj_set_size(art, 80, 80);
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_is_flattened(art));
    std::vector<int32_t> rows;
    REQUIRE(unit_art_row_right_edges(art, rows));
    CHECK(rows.size() == 80);
    // Resized and not yet flattened again: the old image's rows would land on the wrong place.
    lv_obj_set_size(art, 120, 60);
    lv_obj_update_layout(art);
    CHECK_FALSE(unit_art_row_right_edges(art, rows));
    // Flattened at its new size, it reads again.
    unit_art_set_unit(art, ace_system(), 0);
    REQUIRE(unit_art_row_right_edges(art, rows));
    CHECK(rows.size() == 60);
}

namespace {

/// Counts every PNG the image decoders open, from the drawing or from LVGL drawing a layer.
int g_png_opens = 0;
lv_image_decoder_open_f_t g_png_open = nullptr;

lv_result_t counting_png_open(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* dsc) {
    ++g_png_opens;
    return g_png_open(decoder, dsc);
}

/// Counts PNG opens for one case and puts the decoder's open back when the case ends.
/// The decoders live for the whole process and the overlay work counter wraps the same
/// open: a wrapper left behind here becomes the counter's original while the counter's
/// wrapper is this one's, and the next PNG decode recurses until the stack runs out.
class PngOpenCounter {
  public:
    PngOpenCounter() {
        for (lv_image_decoder_t* d = lv_image_decoder_get_next(nullptr); d;
             d = lv_image_decoder_get_next(d)) {
            if (d->name && std::string(d->name) == "LODEPNG" && d->open_cb != counting_png_open) {
                decoder_ = d;
                g_png_open = d->open_cb;
                d->open_cb = counting_png_open;
                return;
            }
        }
    }
    ~PngOpenCounter() {
        if (decoder_ && decoder_->open_cb == counting_png_open) {
            decoder_->open_cb = g_png_open;
        }
        g_png_open = nullptr;
    }
    PngOpenCounter(const PngOpenCounter&) = delete;
    PngOpenCounter& operator=(const PngOpenCounter&) = delete;

  private:
    lv_image_decoder_t* decoder_ = nullptr;
};

/// Four lanes, each wound to @p fill, so every lane's tint and shading sit under a fill mask.
std::vector<UnitArtLane> wound_lanes(float fill, uint32_t color = 0x2F6FD6) {
    std::vector<UnitArtLane> lanes(4);
    for (UnitArtLane& lane : lanes) {
        lane.filled = true;
        lane.color = color;
        lane.fill = fill;
    }
    return lanes;
}

lv_obj_t* full_cfs(lv_obj_t* parent) {
    lv_obj_t* art = unit_art_create(parent, UnitArtTier::Full);
    lv_obj_set_size(art, 360, 305);
    return art;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "unit art: a part-wound drawing reads each layer's PNG once",
                 "[ams][unit-art][unit-art-decode]") {
    const PngOpenCounter png_opens;
    REQUIRE(g_png_open != nullptr);
    lv_obj_t* art = full_cfs(test_screen());
    g_png_opens = 0;
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    REQUIRE(unit_art_is_flattened(art));
    // A masked layer is drawn in strips; each strip must not read the file again.
    CHECK(g_png_opens <= static_cast<int>(unit_art_compose_order(art).size()));
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art: a new lane color redraws without reading a PNG",
                 "[ams][unit-art][unit-art-decode]") {
    const PngOpenCounter png_opens;
    lv_obj_t* art = full_cfs(test_screen());
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    const int images = unit_art_detail::flat_images_built();
    g_png_opens = 0;
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f, 0xD9822B));
    CHECK(unit_art_detail::flat_images_built() == images + 1);
    CHECK(g_png_opens == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "unit art: memory pressure frees the decoded layers",
                 "[ams][unit-art][unit-art-decode]") {
    const PngOpenCounter png_opens;
    lv_obj_t* art = full_cfs(test_screen());
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    REQUIRE(unit_art_detail::decoded_layer_bytes(art) > 0);

    MemoryMonitorTestAccess::fire_warning(MemoryMonitor::instance(), MemoryPressureLevel::warning,
                                          "test", MemoryStats{}, MemoryInfo{}, 0);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(unit_art_detail::decoded_layer_bytes(art) == 0);
    CHECK(lv_image_src_get_type(lv_image_get_src(unit_art_lane_color_obj(art, 0))) ==
          LV_IMAGE_SRC_FILE);
    // The next image reads the files again, and still draws.
    const int images = unit_art_detail::flat_images_built();
    g_png_opens = 0;
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f, 0xD9822B));
    CHECK(unit_art_detail::flat_images_built() == images + 1);
    CHECK(g_png_opens > 0);
}

namespace {
/// A good-tier board's image cache for one test, emptied and off again after it.
struct GoodTierImageCache {
    GoodTierImageCache() {
        helix::apply_image_cache_bytes(helix::image_cache_bytes(helix::kImageCacheGoodTierKb));
    }
    ~GoodTierImageCache() {
        helix::apply_image_cache_bytes(0);
    }
};
} // namespace

TEST_CASE_METHOD(
    LVGLTestFixture,
    "unit art: with the image cache serving, a part-wound drawing keeps no pixels of its own",
    "[ams][unit-art][unit-art-decode]") {
    const PngOpenCounter png_opens;
    GoodTierImageCache cache;
    lv_obj_t* art = full_cfs(test_screen());
    g_png_opens = 0;
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    REQUIRE(unit_art_is_flattened(art));
    // The cache reads each layer's PNG once however many strips draw it.
    CHECK(g_png_opens > 0);
    CHECK(g_png_opens <= static_cast<int>(unit_art_compose_order(art).size()));
    CHECK(unit_art_detail::decoded_layer_bytes(art) == 0);

    g_png_opens = 0;
    const int images = unit_art_detail::flat_images_built();
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f, 0xD9822B));
    CHECK(unit_art_detail::flat_images_built() == images + 1);
    CHECK(g_png_opens == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art: a cache too small to serve the layers is not filled by them",
                 "[ams][unit-art][unit-art-decode]") {
    const PngOpenCounter png_opens;
    // 2 MB cannot hold a drawing's layers, so the drawing keeps its own decoded copies.
    helix::apply_image_cache_bytes(helix::image_cache_bytes(2048));
    struct Off {
        ~Off() {
            helix::apply_image_cache_bytes(0);
        }
    } off;
    lv_obj_t* art = full_cfs(test_screen());
    const int decoded_before = unit_art_detail::layers_decoded();
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    REQUIRE(unit_art_detail::decoded_layer_bytes(art) > 0);
    // Each layer was read once for the drawing; the cache did not take a second copy.
    const int decoded = unit_art_detail::layers_decoded() - decoded_before;
    CHECK(decoded > 0);
    CHECK(decoded <= static_cast<int>(unit_art_compose_order(art).size()));
    CHECK(lv_cache_get_size(LV_GLOBAL_DEFAULT()->img_cache, nullptr) == 0u);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art: a cache emptied under pressure hands the layers back to the drawing",
                 "[ams][unit-art][unit-art-decode]") {
    const PngOpenCounter png_opens;
    GoodTierImageCache cache;
    lv_obj_t* art = full_cfs(test_screen());
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    REQUIRE(unit_art_detail::decoded_layer_bytes(art) == 0);

    helix::apply_image_cache_bytes(0);
    g_png_opens = 0;
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f, 0xD9822B));
    CHECK(unit_art_detail::decoded_layer_bytes(art) > 0);
    CHECK(g_png_opens <= static_cast<int>(unit_art_compose_order(art).size()));

    // The cache coming back lets the drawing drop what it held.
    helix::apply_image_cache_bytes(helix::image_cache_bytes(helix::kImageCacheGoodTierKb));
    unit_art_set_drawing(art, "cfs", wound_lanes(0.5f, 0x3FA34D));
    CHECK(unit_art_detail::decoded_layer_bytes(art) == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "unit art: the drawing built longest ago gives its layers up first",
                 "[ams][unit-art][unit-art-decode]") {
    // Three full-size drawings hold more decoded layers than the drawings may keep.
    lv_obj_t* first = full_cfs(test_screen());
    lv_obj_t* second = full_cfs(test_screen());
    lv_obj_t* third = full_cfs(test_screen());
    for (lv_obj_t* art : {first, second, third})
        unit_art_set_drawing(art, "cfs", wound_lanes(0.5f));
    CHECK(unit_art_detail::decoded_layer_bytes(first) == 0);
    CHECK(unit_art_detail::decoded_layer_bytes(third) > 0);
}
