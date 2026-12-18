// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The nav bar's active icon must render in a strictly larger font face than its
// inactive icon at every breakpoint, and use #icon_size everywhere except micro.
// The sizes are responsive ladders in ui_xml/navigation_bar.xml and
// ui_xml/globals.xml, so the relationship holds only by agreement between
// separately edited tables. Retuning one without the other produces a nav bar
// with no size differentiation at all.

#include "../../include/ui_nav_manager.h"
#include "../lvgl_ui_test_fixture.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <cstdlib>
#include <string>
#include <unordered_map>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

const char* kSuffixes[] = {"_micro", "_tiny", "_small", "_medium", "_large", "_xlarge", "_xxlarge"};

std::string lookup(const std::unordered_map<std::string, std::string>& m, const char* key) {
    auto it = m.find(key);
    return it == m.end() ? std::string() : it->second;
}

// Pixel size of the icon font behind a rung ("mdi_icons_24" -> 24), or 0.
int face_px(const std::unordered_map<std::string, std::string>& m, const std::string& rung) {
    const std::string face = lookup(m, ("icon_font_" + rung).c_str());
    const auto pos = face.rfind('_');
    if (pos == std::string::npos)
        return 0;
    return std::atoi(face.c_str() + pos + 1);
}

} // namespace

TEST_CASE("nav active icon renders larger than the inactive icon", "[theme][navbar]") {
    for (const char* suffix : kSuffixes) {
        auto strings = theme_manager_parse_all_xml_for_suffix("ui_xml", "string", suffix);

        const std::string base = lookup(strings, "icon_size");
        const std::string active = lookup(strings, "icon_size_nav_active");
        const std::string inactive = lookup(strings, "icon_size_nav_inactive");

        INFO("suffix=" << suffix << " icon_size=" << base << " icon_size_nav_active=" << active
                       << " icon_size_nav_inactive=" << inactive);

        REQUIRE_FALSE(base.empty());
        REQUIRE_FALSE(active.empty());
        REQUIRE_FALSE(inactive.empty());

        // Compare the font faces the rungs resolve to, not the rung names: at
        // micro, md and lg are the same 24px face.
        const int active_px = face_px(strings, active);
        const int inactive_px = face_px(strings, inactive);
        INFO("active_px=" << active_px << " inactive_px=" << inactive_px);
        REQUIRE(active_px > 0);
        REQUIRE(inactive_px > 0);
        REQUIRE(active_px > inactive_px);

        if (std::string(suffix) == "_micro") {
            // sm is a 16px face, too thin for an outline glyph in the 42px strip,
            // so inactive stays at md and active goes up instead of inactive down.
            REQUIRE(active_px == 32);
            REQUIRE(inactive_px == 24);
        } else {
            REQUIRE(active == base);
        }
    }
}

// The Settings update dot is positioned from the button center, so it has to move
// out with the active glyph: a fixed offset lands on the rim of a larger gear. At
// every breakpoint the dot's nearest corner must lie outside the active face's
// circle and its far edge inside the nav strip.
TEST_CASE("nav update dot clears the active glyph and stays in the strip", "[theme][navbar]") {
    struct Geometry {
        const char* suffix;
        int hor_res;
        int ver_res;
    };
    const Geometry kGeometries[] = {{"_micro", 480, 272},    {"_tiny", 480, 320},
                                    {"_small", 480, 400},    {"_medium", 800, 480},
                                    {"_large", 1024, 600},   {"_xlarge", 1280, 720},
                                    {"_xxlarge", 1920, 1080}};
    constexpr int kDotHalf = 4;
    for (const auto& g : kGeometries) {
        auto strings = theme_manager_parse_all_xml_for_suffix("ui_xml", "string", g.suffix);
        const std::string nav_suffix = helix::nav_width_suffix(g.hor_res, g.ver_res);
        auto nav = theme_manager_parse_all_xml_for_suffix("ui_xml", "px", nav_suffix.c_str());

        const int glyph_radius = face_px(strings, lookup(strings, "icon_size_nav_active")) / 2;
        const int dx = std::atoi(lookup(strings, "nav_update_dot_x").c_str());
        const int dy = -std::atoi(lookup(strings, "nav_update_dot_y").c_str());
        const int strip_half = std::atoi(lookup(nav, "nav_width").c_str()) / 2;
        INFO("suffix=" << g.suffix << " dx=" << dx << " dy=" << dy
                       << " glyph_radius=" << glyph_radius << " strip_half=" << strip_half);
        REQUIRE(glyph_radius > 0);
        REQUIRE(strip_half > 0);
        REQUIRE(dx > 0);
        REQUIRE(dy > 0);

        const double near_x = dx - kDotHalf;
        const double near_y = dy - kDotHalf;
        REQUIRE(near_x * near_x + near_y * near_y >=
                double(glyph_radius + 1) * double(glyph_radius + 1));
        REQUIRE(dx + kDotHalf <= strip_half);
    }
}

namespace {

/// Instantiates the real navigation_bar component so the crossfade case below
/// can read actual computed style properties, not just the XML tokens above.
class NavIconCrossfadeFixture : public LVGLUITestFixture {
  public:
    NavIconCrossfadeFixture() {
        navbar_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
    }

    ~NavIconCrossfadeFixture() override {
        if (navbar_) {
            lv_obj_delete(navbar_);
            navbar_ = nullptr;
        }
    }

    lv_obj_t* icon(const char* name) {
        return lv_obj_find_by_name(navbar_, name);
    }

    lv_obj_t* navbar_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(NavIconCrossfadeFixture,
                 "nav icon pairs crossfade via checked state instead of hidden-flag swap",
                 "[theme][navbar]") {
    REQUIRE(navbar_ != nullptr);

    NavigationManager::instance().set_active(PanelId::Home);

    lv_obj_t* active = icon("nav_icon_home_active");
    lv_obj_t* inactive = icon("nav_icon_home_inactive");
    REQUIRE(active != nullptr);
    REQUIRE(inactive != nullptr);

    // A regression back to hidden-flag exclusivity removes one of the pair
    // from the tree instead of merely changing its opacity.
    REQUIRE_FALSE(lv_obj_is_hidden(active));
    REQUIRE_FALSE(lv_obj_is_hidden(inactive));

    REQUIRE(lv_obj_has_state(active, LV_STATE_CHECKED));
    REQUIRE_FALSE(lv_obj_has_state(inactive, LV_STATE_CHECKED));

    const lv_opa_t active_opa = lv_obj_get_style_text_opa(active, LV_PART_MAIN);
    const lv_opa_t inactive_opa = lv_obj_get_style_text_opa(inactive, LV_PART_MAIN);
    INFO("active_opa=" << (int)active_opa << " inactive_opa=" << (int)inactive_opa);
    REQUIRE(active_opa > inactive_opa);

    // Switching panels flips which icon is checked, and its opacity with it.
    NavigationManager::instance().set_active(PanelId::Controls);
    REQUIRE_FALSE(lv_obj_has_state(active, LV_STATE_CHECKED));
    REQUIRE(lv_obj_get_style_text_opa(active, LV_PART_MAIN) <
            lv_obj_get_style_text_opa(inactive, LV_PART_MAIN));
}

// A child is clipped to its parent's box, so an icon container narrower than its
// button cuts the glyph's sides: on the CC1's 42px navbar the button's padding left
// an 18px box for a 20px spool ring. The icons float centered, so the container
// has to span the whole button.
TEST_CASE_METHOD(NavIconCrossfadeFixture, "nav icon containers span their whole button",
                 "[theme][navbar]") {
    REQUIRE(navbar_ != nullptr);
    lv_obj_set_size(navbar_, 42, 272);
    lv_obj_update_layout(navbar_);

    for (const char* pair : {"controls", "filament"}) {
        const std::string container_name = std::string("nav_") + pair + "_icons";
        lv_obj_t* container = icon(container_name.c_str());
        REQUIRE(container != nullptr);
        lv_obj_t* button = lv_obj_get_parent(container);
        REQUIRE(button != nullptr);
        INFO(container_name << " w=" << lv_obj_get_width(container)
                            << ", button w=" << lv_obj_get_width(button));
        CHECK(lv_obj_get_width(container) == lv_obj_get_width(button));
        CHECK(lv_obj_get_height(container) == lv_obj_get_height(button));
    }
}
