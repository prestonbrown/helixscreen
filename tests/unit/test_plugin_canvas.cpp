// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "plugin_canvas.h"
#include "theme_manager.h"

#include <limits>
#include <lvgl.h>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;

namespace {

bool s_canvas_registered = false;

/// One host component with a 200x100 canvas named "t__c", plus the teardown
/// every case needs: instances deleted, listener cleared, slot erased.
class CanvasRig : public XMLTestFixture {
  public:
    CanvasRig() : XMLTestFixture() {
        if (!s_canvas_registered) {
            register_plugin_canvas_widget();
            REQUIRE(lv_xml_register_component_from_data(
                        "canvas_host",
                        "<component><view name=\"canvas_host\" extends=\"lv_obj\" width=\"200\" "
                        "height=\"100\" style_pad_all=\"0\"><plugin_canvas name=\"t__c\"/>"
                        "</view></component>") == LV_RESULT_OK);
            s_canvas_registered = true;
        }
    }

    ~CanvasRig() override {
        if (host) {
            lv_obj_delete(host);
            host = nullptr;
        }
        canvas_set_size_listener("t__c", nullptr);
        canvas_commit("t__c", nullptr);
    }

    lv_obj_t* make() {
        host = static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "canvas_host", nullptr));
        REQUIRE(host != nullptr);
        return host;
    }

    lv_obj_t* canvas_of(lv_obj_t* root) {
        return lv_obj_find_by_name(root, "t__c");
    }

    lv_obj_t* host = nullptr;
};

/// RGB of the canvas center in an ARGB8888 snapshot (memory order B,G,R,A).
/// lv_color_to_u32 yields ARGB, so comparisons mask its alpha byte.
uint32_t as_rgb(lv_color_t c) {
    return lv_color_to_u32(c) & 0xFFFFFF;
}

uint32_t pixel_rgb(lv_obj_t* obj, int x, int y) {
    lv_draw_buf_t* snap = lv_snapshot_take(obj, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);
    const uint8_t* row = snap->data + y * snap->header.stride;
    const uint32_t rgb =
        (uint32_t(row[x * 4 + 2]) << 16) | (uint32_t(row[x * 4 + 1]) << 8) | uint32_t(row[x * 4]);
    lv_draw_buf_destroy(snap);
    return rgb;
}

uint32_t center_pixel_rgb(lv_obj_t* obj) {
    return pixel_rgb(obj, 100, 50); // the rig's canvas is 200x100
}

/// A primitive painted in token 0.
CanvasPrim prim(CanvasOp op, lv_value_precise_t a = 0, lv_value_precise_t b = 0,
                lv_value_precise_t c = 0, lv_value_precise_t d = 0) {
    CanvasPrim p;
    p.op = op;
    p.color = 0;
    p.a = a;
    p.b = b;
    p.c = c;
    p.d = d;
    return p;
}

/// A list filling the whole canvas with @p token.
std::unique_ptr<DisplayList> full_fill(const char* token) {
    auto list = std::make_unique<DisplayList>();
    list->tokens = {token};
    list->prims.push_back(prim(CanvasOp::Rect, 0, 0, 200, 100));
    return list;
}

/// A list with one of every primitive kind: Line, Polyline, Rect, Arc, Circle,
/// Text, resolving tokens "primary" and "text" as colors and "body" as a font.
std::unique_ptr<DisplayList> kitchen_sink_list() {
    auto list = std::make_unique<DisplayList>();
    list->tokens = {"primary", "text", "body"};

    CanvasPrim line = prim(CanvasOp::Line, 10, 10, 50, 40);
    line.width = 2;
    list->prims.push_back(line);

    CanvasPrim poly = prim(CanvasOp::Polyline);
    poly.width = 1;
    poly.count = 3;
    list->points = {{10, 60}, {60, 60}, {60, 90}};
    list->prims.push_back(poly);

    CanvasPrim rect = prim(CanvasOp::Rect, 100, 10, 40, 20);
    rect.border = 1;
    rect.width = 1;
    rect.radius = 4;
    list->prims.push_back(rect);

    CanvasPrim arc = prim(CanvasOp::Arc, 170, 40, 0, 180);
    arc.width = 3;
    arc.radius = 15;
    list->prims.push_back(arc);

    CanvasPrim circle = prim(CanvasOp::Circle, 40, 40);
    circle.radius = 10;
    list->prims.push_back(circle);

    CanvasPrim text = prim(CanvasOp::Text, 5, 5);
    text.color = 1;
    text.font = 2;
    text.count = 2;
    list->text = "hi";
    list->prims.push_back(text);
    return list;
}

} // namespace

TEST_CASE_METHOD(CanvasRig, "an instance reports its size and each change once",
                 "[plugin][canvas]") {
    int calls = 0;
    int32_t last_w = 0, last_h = 0;
    canvas_set_size_listener("t__c", [&](int32_t w, int32_t h) {
        calls++;
        last_w = w;
        last_h = h;
    });

    lv_obj_t* root = make();
    lv_obj_update_layout(root);
    REQUIRE(canvas_of(root) != nullptr);
    auto [w, h] = canvas_size("t__c");
    CHECK(w == 200);
    CHECK(h == 100);
    CHECK(canvas_instance_count("t__c") == 1);

    for (int i = 0; i < 2; ++i) {
        lv_obj_set_size(root, 300, 100);
        lv_obj_update_layout(root);
    }
    CHECK(calls == 2);
    CHECK(last_w == 300);
    CHECK(last_h == 100);

    lv_obj_delete(root);
    host = nullptr;
    CHECK(canvas_instance_count("t__c") == 0);
}

TEST_CASE_METHOD(CanvasRig, "a list committed before the instance paints until cleared",
                 "[plugin][canvas]") {
    canvas_commit("t__c", full_fill("primary"));
    lv_obj_t* root = make();
    lv_obj_update_layout(root);
    lv_obj_t* canvas = canvas_of(root);
    REQUIRE(canvas != nullptr);
    lv_refr_now(nullptr);

    const DisplayList* committed = canvas_committed("t__c");
    REQUIRE(committed != nullptr);
    CHECK(committed->prims.size() == 1);
    const uint32_t primary = as_rgb(theme_manager_get_color("primary"));
    REQUIRE(primary != 0); // a black primary would make the blank check below vacuous
    CHECK(center_pixel_rgb(canvas) == primary);

    canvas_commit("t__c", nullptr);
    lv_refr_now(nullptr);
    CHECK(canvas_committed("t__c") == nullptr);
    CHECK(center_pixel_rgb(canvas) != primary);
}

TEST_CASE_METHOD(CanvasRig, "every primitive kind replays", "[plugin][canvas]") {
    lv_obj_t* root = make();
    lv_obj_update_layout(root);
    lv_obj_t* canvas = canvas_of(root);
    REQUIRE(canvas != nullptr);
    canvas_commit("t__c", kitchen_sink_list());
    lv_refr_now(nullptr);

    const uint32_t primary = as_rgb(theme_manager_get_color("primary"));
    REQUIRE(primary != 0);
    CHECK(pixel_rgb(canvas, 40, 40) == primary); // inside the circle
}

TEST_CASE_METHOD(CanvasRig, "a non-finite primitive draws nothing", "[plugin][canvas]") {
    lv_obj_t* root = make();
    lv_obj_update_layout(root);
    lv_obj_t* canvas = canvas_of(root);
    REQUIRE(canvas != nullptr);

    auto list = std::make_unique<DisplayList>();
    list->tokens = {"primary"};

    const auto nan = std::numeric_limits<lv_value_precise_t>::quiet_NaN();
    list->prims.push_back(prim(CanvasOp::Rect, 0, nan, 200, 100));
    list->prims.push_back(prim(CanvasOp::Line, nan, 0, 100, 50));

    // A wrapped first + count must not read past the point vector.
    CanvasPrim poly = prim(CanvasOp::Polyline);
    poly.first = 0xFFFFFFFF;
    poly.count = 2;
    list->points = {{0, 0}, {10, 10}, {20, 20}};
    list->prims.push_back(poly);

    canvas_commit("t__c", std::move(list));
    lv_refr_now(nullptr); // completing at all is half the assertion

    const uint32_t primary = as_rgb(theme_manager_get_color("primary"));
    REQUIRE(primary != 0); // a black primary would make the check below vacuous
    CHECK(center_pixel_rgb(canvas) != primary);
}

TEST_CASE_METHOD(CanvasRig, "a committed fill paints its pixels", "[plugin][canvas]") {
    lv_obj_t* root = make();
    lv_obj_update_layout(root);
    lv_obj_t* canvas = canvas_of(root);
    REQUIRE(canvas != nullptr);

    auto list = std::make_unique<DisplayList>();
    CanvasPrim fill;
    fill.op = CanvasOp::Rect;
    fill.color = 0;
    fill.a = 0;
    fill.b = 0;
    fill.c = 200;
    fill.d = 100;
    list->tokens = {"primary"};
    list->prims.push_back(fill);
    canvas_commit("t__c", std::move(list));
    lv_refr_now(nullptr);

    const uint32_t primary = as_rgb(theme_manager_get_color("primary"));
    REQUIRE(primary != 0); // a black primary would make the blank check below vacuous
    CHECK(center_pixel_rgb(canvas) == primary);

    canvas_commit("t__c", nullptr);
    lv_refr_now(nullptr);
    CHECK(center_pixel_rgb(canvas) != primary);
}

TEST_CASE_METHOD(CanvasRig, "tokens resolve at draw time", "[plugin][canvas]") {
    lv_obj_t* root = make();
    lv_obj_update_layout(root);
    lv_obj_t* canvas = canvas_of(root);
    REQUIRE(canvas != nullptr);

    canvas_commit("t__c", full_fill("card_bg"));
    lv_refr_now(nullptr);

    const helix::ThemeData saved_theme = theme_manager_get_active_theme();
    const bool saved_dark = theme_manager_is_dark_mode();

    const uint32_t first = center_pixel_rgb(canvas);
    CHECK(first == as_rgb(theme_manager_get_color("card_bg")));

    theme_manager_apply_theme(saved_theme, !saved_dark);
    lv_obj_invalidate(canvas);
    lv_refr_now(nullptr);

    const uint32_t second = center_pixel_rgb(canvas);
    CHECK(second == as_rgb(theme_manager_get_color("card_bg")));
    CHECK(second != first);

    theme_manager_apply_theme(saved_theme, saved_dark);
}

#endif // HELIX_HAS_PLUGINS
