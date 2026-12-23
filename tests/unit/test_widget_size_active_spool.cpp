// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_active_spool.cpp
 * @brief active_spool picks compact or wide layout from physical pixels, not
 *        colspan, and keeps it when the instance is recycled (#1109).
 */

#include "ui_spool_canvas.h"

#include "../../src/ui/filament/ui_spool_canvas_internal.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_widget_labels.h"
#include "ams_state.h"
#include "ams_types.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "panel_widget_size.h"
#include "src/ui/panel_widgets/active_spool_widget.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::widget_size;

namespace {

constexpr uint32_t kTestSpoolColor = 0x00FF00; // distinct green, != kDefaultColor
constexpr uint32_t kDefaultWhite = 0xE0E0E0;   // ui_spool_canvas.cpp kDefaultColor

bool color_is(lv_color_t c, uint32_t rgb) {
    return c.red == ((rgb >> 16) & 0xFF) && c.green == ((rgb >> 8) & 0xFF) &&
           c.blue == (rgb & 0xFF);
}

/// Drawn unless it or an ancestor is hidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o)) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "active_spool layout, canvas color and No Spool line follow pixels, not spans",
                 "[widget_size][active_spool][panel_widget]") {
    // Each box contradicts its span, so reading colspan picks the other layout.
    struct Step {
        const char* name;
        int span, width, height; // span 0: as attached, no resize
        bool wide;
    };
    const Step steps[] = {
        {"attached", 0, 0, 0, false},
        {"wide box, one-cell span", 1, w_normal(), h_tall(), true},
        {"compact box, three-cell span", 3, w_normal() - 1, h_tall() - 1, false},
    };
    for (const bool has_spool : {true, false}) {
        CAPTURE(has_spool);
        if (has_spool) {
            SlotInfo ext;
            ext.color_rgb = kTestSpoolColor;
            ext.material = "PLA";
            ext.brand = "TestBrand";
            ext.total_weight_g = 1000.0f;
            ext.remaining_weight_g = 500.0f;
            helix::AmsStateTestAccess::seed_external_spool(ext);
        } else {
            AmsState::instance().clear_external_spool_info();
        }
        PanelWidgetHarness<ActiveSpoolWidget> h(test_screen(), "active_spool", api());
        lv_obj_t* wide_layout = h.child("spoolman_wide_layout");
        lv_obj_t* spool_compact = h.child("spool_compact");
        lv_obj_t* spool_wide = h.child("spool_wide");
        REQUIRE(wide_layout != nullptr);
        REQUIRE(spool_compact != nullptr);
        REQUIRE(spool_wide != nullptr);

        for (const Step& step : steps) {
            INFO(step.name);
            if (step.span > 0) {
                h.resize(step.span, step.span, step.width, step.height);
            }
            CHECK(lv_obj_is_hidden(wide_layout) != step.wide);
            CHECK(lv_obj_is_hidden(spool_compact) == step.wide);
            if (!has_spool) {
                CHECK(shown(h.child("spoolman_no_spool_label")) != step.wide);
                CHECK(shown(h.child("spoolman_no_spool_wide")) == step.wide);
                continue;
            }
            CHECK(color_is(ui_spool_canvas_get_color(step.wide ? spool_wide : spool_compact),
                           kTestSpoolColor));
            if (step.wide) {
                // The wide row names the spool, in place of its No Spool line.
                CHECK(std::string(lv_label_get_text(h.child("spoolman_material"))) == "PLA");
                CHECK(shown(h.child("spoolman_material")));
                CHECK_FALSE(shown(h.child("spoolman_no_spool_wide")));
                CHECK(shown(h.child("spoolman_brand_color")));
                CHECK(std::string(lv_label_get_text(h.child("spoolman_weight"))) ==
                      "500 g \xC2\xB7 50%");
                CHECK(shown(h.child("spoolman_weight")));
            }
        }
    }
    AmsState::instance().clear_external_spool_info();
}

TEST_CASE_METHOD(LVGLUITestFixture, "active_spool draws a translucent spool translucent",
                 "[active_spool][panel_widget][translucent]") {
    SlotInfo ext;
    ext.color_rgb = 0xE8E8FF;
    ext.material = "PETG";
    ext.translucent = true;
    helix::AmsStateTestAccess::seed_external_spool(ext);

    PanelWidgetHarness<ActiveSpoolWidget> h(test_screen(), "active_spool", api());
    lv_obj_t* spool_compact = h.child("spool_compact");
    REQUIRE(spool_compact != nullptr);
    REQUIRE(helix::ui::spool_canvas_data(spool_compact) != nullptr);
    CHECK(helix::ui::spool_canvas_data(spool_compact)->translucent);

    AmsState::instance().clear_external_spool_info();
}

// A rebuild that RECYCLES the ActiveSpoolWidget instance (populate_widgets reuse path --
// save/exit edit mode, page/theme change, reconnect) re-attaches it to a
// FRESH component whose XML defaults are wide_layout hidden + spool_compact
// visible. Because is_wide_ persists as true, on_size_changed's memo check
// early-returns and never unhides wide_layout on its own -- only attach()'s
// apply_layout_visibility() call fixes it up.
TEST_CASE_METHOD(LVGLUITestFixture, "active_spool stays colored after a wide instance is recycled",
                 "[active_spool][panel_widget][1109]") {
    SlotInfo ext;
    ext.color_rgb = kTestSpoolColor;
    ext.material = "PLA";
    ext.total_weight_g = 1000.0f;
    ext.remaining_weight_g = 500.0f;
    helix::AmsStateTestAccess::seed_external_spool(ext);

    ActiveSpoolWidget widget("active_spool", api());
    // The attributes the manager hands each tile it builds for this copy.
    std::vector<const char*> attrs = widget.component_attrs();

    // First placement, wide by pixel -- is_wide_ becomes true.
    lv_obj_t* comp1 = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_active_spool", attrs.data()));
    REQUIRE(comp1 != nullptr);
    widget.attach(comp1, test_screen());
    widget.on_size_changed(2, 1, w_normal(), h_tall());
    process_lvgl(30);

    // Rebuild: destroy the old component, recycle the SAME widget onto a fresh
    // one, and re-run the manager's attach() + on_size_changed(pixels) sequence.
    lv_obj_delete(comp1);
    lv_obj_t* comp2 = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_active_spool", attrs.data()));
    REQUIRE(comp2 != nullptr);
    widget.attach(comp2, test_screen());
    widget.on_size_changed(2, 1, w_normal(), h_tall());
    process_lvgl(30);

    lv_obj_t* wide2 = lv_obj_find_by_name(comp2, "spool_wide");
    lv_obj_t* wide_layout2 = lv_obj_find_by_name(comp2, "spoolman_wide_layout");
    lv_obj_t* compact2 = lv_obj_find_by_name(comp2, "spool_compact");
    REQUIRE(wide2 != nullptr);
    REQUIRE(wide_layout2 != nullptr);
    REQUIRE(compact2 != nullptr);

    // The wide layout must be visible and its canvas colored; the compact
    // canvas must be hidden (so its default-white state is never shown).
    INFO("wide_layout hidden=" << lv_obj_is_hidden(wide_layout2)
                               << " compact hidden=" << lv_obj_is_hidden(compact2));
    REQUIRE_FALSE(lv_obj_is_hidden(wide_layout2));
    REQUIRE(lv_obj_is_hidden(compact2));
    REQUIRE_FALSE(color_is(ui_spool_canvas_get_color(wide2), kDefaultWhite));
    REQUIRE(color_is(ui_spool_canvas_get_color(wide2), kTestSpoolColor));

    AmsState::instance().clear_external_spool_info();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "active_spool: a box draws the same parts whatever it was before",
                 "[widget_size][active_spool][1805]") {
    helix::test::ScopedWidgetLabelsShown labels;
    PanelWidgetHarness<ActiveSpoolWidget> h(test_screen(), "active_spool", api());
    CHECK(h.unsettled_boxes(box_sweep(173, 173, 20, 240)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(60, 60, 20, 240)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(20, 300, 29, 29)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(20, 300, 60, 60)) == std::vector<std::string>{});
}
