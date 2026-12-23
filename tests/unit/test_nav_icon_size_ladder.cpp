// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: draws the shipped ui_xml

#include "../lvgl_ui_test_fixture.h"
#include "lvgl/lvgl.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

class NavbarFixture : public LVGLUITestFixture {
  public:
    NavbarFixture() {
        navbar_ = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
    }

    ~NavbarFixture() override {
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

// A child is clipped to its parent's box, so an icon container narrower than its
// button cuts the glyph's sides: on the CC1's 42px navbar the button's padding left
// an 18px box for a 20px spool ring. The icons float centered, so the container
// has to span the whole button.
TEST_CASE_METHOD(NavbarFixture, "nav icon containers span their whole button", "[theme][navbar]") {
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
