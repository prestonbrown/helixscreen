// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_user_icons.cpp
 * @brief The user's icon folder on screen: `custom:` sources in the icon widget, the
 *        tile default when a file is gone, and the pickers' "Your icons" section.
 */

#if HELIX_HAS_IMAGE_ICONS

#include "ui_fonts.h"
#include "ui_icon.h"
#include "ui_icon_codepoints.h"
#include "ui_icon_image.h"
#include "ui_icon_picker.h"
#include "ui_user_icons.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/unique_temp_dir.h"
#include "asset_manager.h"
#include "lvgl/src/misc/lv_text_private.h"

#include <filesystem>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::test::ScopedTempDir;

namespace {

/// A folder with flux.png (an opaque square on a clear ground) brought into the UI.
struct UserIconsFx : LVGLUITestFixture {
    ScopedTempDir dir{"ui_user_icons"};
    UserIconsFx() {
        std::filesystem::create_directories(icons());
        REQUIRE(helix::test::write_square_png(icons() + "/flux.png", 32, 32));
        user_icons::init(icons(), dir.file("cache"));
    }
    ~UserIconsFx() override {
        user_icons::shutdown();
    }
    std::string icons() const {
        return dir.file("icons");
    }
};

/// The glyph a label draws: its box, and whether its own font (not a fallback) draws it.
struct Drawn {
    bool image = false;
    uint32_t side = 0;
};

Drawn drawn(lv_obj_t* label) {
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const char* text = lv_label_get_text(label);
    uint32_t i = 0;
    const uint32_t letter = lv_text_encoded_next(text, &i);
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc(font, &g, letter, 0)) {
        return {};
    }
    return {g.resolved_font == font && icon::image_icon_base_font(font) != nullptr, g.box_w};
}

/// The mask value at the top-left of the glyph @p label draws (0 when it draws none).
uint8_t corner_alpha(lv_obj_t* label) {
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    uint32_t i = 0;
    const uint32_t letter = lv_text_encoded_next(lv_label_get_text(label), &i);
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc(font, &g, letter, 0) || g.resolved_font != font) {
        return 0;
    }
    lv_draw_buf_t* buf = lv_draw_buf_create(g.box_w, g.box_h, LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO);
    const uint8_t value = lv_font_get_glyph_bitmap(&g, buf) == buf ? buf->data[0] : 0;
    lv_draw_buf_destroy(buf);
    return value;
}

int outlined(lv_obj_t* grid) {
    int hit = -1;
    for (uint32_t i = 0; i < lv_obj_get_child_count(grid); ++i) {
        if (lv_obj_has_state(lv_obj_get_child(grid, i), LV_STATE_CHECKED)) {
            REQUIRE(hit == -1);
            hit = static_cast<int>(i);
        }
    }
    return hit;
}

const char* const kBuiltIns[] = {"fan", "flash"};

} // namespace

TEST_CASE_METHOD(UserIconsFx, "user icons: a custom: source draws the folder's picture",
                 "[user_icons][icons]") {
    const char* attrs[] = {"src", "custom:flux", "size", "lg", "variant", "primary", nullptr};
    auto* ic = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "icon", attrs));
    REQUIRE(ic);
    const Drawn d = drawn(ic);
    CHECK(d.image);
    CHECK(d.side == static_cast<uint32_t>(icon::font_for_size("lg")->line_height));
    lv_obj_delete(ic);
}

TEST_CASE_METHOD(UserIconsFx, "user icons: a tile keeps a gone icon and draws its default",
                 "[user_icons][icons]") {
    CHECK(std::string(icon::drawable_or("custom:flux", "play")) == "custom:flux");
    CHECK(std::string(icon::drawable_or("home", "play")) == "home");
    CHECK(std::string(icon::drawable_or("custom:gone", "play")) == "play");
    CHECK(std::string(icon::drawable_or("", "play")) == "play");
    CHECK(std::string(icon::drawable_or("not_an_icon", "play")) == "play");

    // A tile keeps a user icon in its settings even while the file is away.
    CHECK(icon::is_configurable("custom:gone"));
    CHECK(icon::is_configurable("home"));
    CHECK_FALSE(icon::is_configurable("not_an_icon"));
    CHECK_FALSE(icon::is_configurable("custom:../etc"));

    // The file leaves the folder: the icon is withdrawn and the tile's default draws.
    REQUIRE(icon::image_icon_available("custom:flux"));
    std::filesystem::remove(icons() + "/flux.png");
    user_icons::refresh();
    CHECK_FALSE(icon::image_icon_available("custom:flux"));
    CHECK(std::string(icon::drawable_or("custom:flux", "play")) == "play");

    // It comes back with the file.
    REQUIRE(helix::test::write_square_png(icons() + "/flux.png", 32, 32));
    CHECK(std::string(icon::drawable_or("custom:flux", "play")) == "custom:flux");
}

TEST_CASE_METHOD(UserIconsFx, "icon grid: the user's icons follow the built-ins under a heading",
                 "[user_icons][icon_picker]") {
    AssetManager::register_fonts();
    lv_obj_t* grid = lv_obj_create(test_screen());
    std::vector<std::string> picked;
    populate_icon_grid(grid, kBuiltIns, 2, "custom:flux",
                       [&](const char* n) { picked.push_back(n); });

    // Two built-ins, the heading, one custom cell.
    REQUIRE(lv_obj_get_child_count(grid) == 4);
    lv_obj_t* heading = lv_obj_get_child(grid, 2);
    REQUIRE(lv_obj_find_by_name(heading, "custom_icons_heading"));
    lv_obj_t* hint = lv_obj_find_by_name(heading, "custom_icons_hint");
    REQUIRE(hint);
    CHECK(lv_obj_is_hidden(hint));
    CHECK(outlined(grid) == 3);

    // The custom cell draws its picture on the cells' 24 px face.
    lv_obj_t* face = lv_obj_find_by_name(lv_obj_get_child(grid, 3), "glyph");
    REQUIRE(face);
    const Drawn d = drawn(face);
    CHECK(d.image);
    CHECK(icon::image_icon_base_font(lv_obj_get_style_text_font(face, LV_PART_MAIN)) ==
          &mdi_icons_24);

    // A tap names the source; the outline moves past the heading by name.
    lv_obj_send_event(lv_obj_get_child(grid, 3), LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(lv_obj_get_child(grid, 1), LV_EVENT_CLICKED, nullptr);
    CHECK(picked == std::vector<std::string>{"custom:flux", "flash"});
    refresh_icon_grid(grid, "flash");
    CHECK(outlined(grid) == 1);
    refresh_icon_grid(grid, "custom:flux");
    CHECK(outlined(grid) == 3);
}

TEST_CASE_METHOD(UserIconsFx, "user icons: a file replaced by hand draws its new picture",
                 "[user_icons][icons]") {
    lv_obj_t* grid = lv_obj_create(test_screen());
    populate_icon_grid(grid, kBuiltIns, 2, "", [](const char*) {});
    REQUIRE(drawn(lv_obj_find_by_name(lv_obj_get_child(grid, 3), "glyph")).image);

    // Replaced in the folder (all ink now, so its corners are no longer clear), then a
    // picker opens again.
    std::vector<uint8_t> ink(40 * 40 * 4, 0);
    for (size_t i = 3; i < ink.size(); i += 4) {
        ink[i] = 255;
    }
    unsigned char* png = nullptr;
    size_t size = 0;
    REQUIRE(lodepng_encode32(&png, &size, ink.data(), 40, 40) == 0);
    std::filesystem::remove(icons() + "/flux.png");
    helix::test::write_bytes(icons() + "/flux.png", png, size);
    free(png);
    lv_obj_t* again = lv_obj_create(test_screen());
    populate_icon_grid(again, kBuiltIns, 2, "", [](const char*) {});

    // The open cell and a size never drawn before both show the new picture.
    CHECK(corner_alpha(lv_obj_find_by_name(lv_obj_get_child(again, 3), "glyph")) == 255);
    const char* attrs[] = {"src", "custom:flux", "size", "xl", nullptr};
    auto* big = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "icon", attrs));
    REQUIRE(big);
    CHECK(drawn(big).image);
    CHECK(corner_alpha(big) == 255);
    lv_obj_delete(big);
}

TEST_CASE_METHOD(UserIconsFx, "icon grid: an empty folder says where icons come from",
                 "[user_icons][icon_picker]") {
    std::filesystem::remove(icons() + "/flux.png");
    lv_obj_t* grid = lv_obj_create(test_screen());
    populate_icon_grid(grid, kBuiltIns, 2, "fan", [](const char*) {});
    REQUIRE(lv_obj_get_child_count(grid) == 3);
    lv_obj_t* hint = lv_obj_find_by_name(lv_obj_get_child(grid, 2), "custom_icons_hint");
    REQUIRE(hint);
    CHECK_FALSE(lv_obj_is_hidden(hint));

    // Without the folder hooked up there is no section at all.
    user_icons::shutdown();
    lv_obj_t* plain = lv_obj_create(test_screen());
    populate_icon_grid(plain, kBuiltIns, 2, "fan", [](const char*) {});
    CHECK(lv_obj_get_child_count(plain) == 2);
}

#endif // HELIX_HAS_IMAGE_ICONS
