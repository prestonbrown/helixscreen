// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_color_picker_modal.h"
#include "ui_swatch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_geometry.h"
#include "../ui_test_utils.h"
#include "color_picker_model.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_is_in
#include "theme_manager.h"

#include <algorithm>
#include <string>
#include <tuple>
#include <vector>

#include "../catch_amalgamated.hpp"

extern "C" {
#include "helix-xml/src/xml/lv_xml.h"
}

TEST_CASE("swatch_needs_edge: a swatch too close to its surface gets an edge, in either theme",
          "[color_swatch]") {
    constexpr uint32_t kDarkScreen = 0x2E3440;
    constexpr uint32_t kDarkDialog = 0x4C566A;
    constexpr uint32_t kLightScreen = 0xECEFF4;
    constexpr uint32_t kLightDialog = 0xEDEFF6;
    // Dark-on-dark and light-on-light get an edge; plenty of contrast does not.
    for (const auto& [color, surface, edge] :
         std::vector<std::tuple<uint32_t, uint32_t, bool>>{{0x000000, kDarkScreen, true},
                                                           {0x1A1A1A, kDarkScreen, true},
                                                           {0x4A4A4A, kDarkScreen, true},
                                                           {0x4A4A4A, kDarkDialog, true},
                                                           {0xFFFFFF, kLightScreen, true},
                                                           {0xE8E8E8, kLightDialog, true},
                                                           {0xE0D5C7, kLightScreen, true},
                                                           {0xFFFFFF, kDarkScreen, false},
                                                           {0x808080, kDarkScreen, false},
                                                           {0x1A1A1A, kLightScreen, false},
                                                           {0xE53935, kLightDialog, false}}) {
        CAPTURE(color, surface);
        CHECK(helix::ui::swatch_needs_edge(color, surface) == edge);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "ColorPickerModal: the picker fits its card at every size",
                 "[color_swatch][color_picker][layout][slow]") {
    auto& display = helix::DisplaySettingsManager::instance();
    const bool animations = display.get_animations_enabled();
    display.set_animations_enabled(false);
    struct Size {
        int32_t w, h;
    };
    for (const Size sz : {Size{480, 272}, Size{320, 480}, Size{800, 480}}) {
        for (const auto palette : {helix::ColorPalette::Filament, helix::ColorPalette::Led,
                                   helix::ColorPalette::Theme}) {
            CAPTURE(sz.w, sz.h, static_cast<int>(palette));
            helix::test::ScopedGeometry geometry(sz.w, sz.h);
            helix::ui::ColorPickerModal picker;
            helix::ui::ColorPickerConfig cfg;
            cfg.palette = palette;
            picker.set_config(cfg);
            REQUIRE(picker.show_with_color(test_screen(), 0x808080));
            lv_obj_t* dialog = picker.dialog();
            REQUIRE(dialog != nullptr);
            lv_obj_update_layout(dialog);

            lv_area_t card;
            lv_obj_get_coords(dialog, &card);
            const lv_area_t screen{0, 0, sz.w - 1, sz.h - 1};
            CAPTURE(card.x1, card.y1, card.x2, card.y2);
            CHECK(lv_area_is_in(&card, &screen, 0));
            CHECK(lv_obj_get_scroll_bottom(dialog) <= 0);
            CHECK(lv_obj_get_scroll_right(dialog) <= 0);

            // Every grid cell and the strip lie inside the card, and a cell is
            // tall enough to hit.
            lv_obj_t* grid_tab = lv_obj_find_by_name(dialog, "cp_grid_tab");
            lv_obj_t* strip = lv_obj_find_by_name(dialog, "cp_strip");
            REQUIRE(grid_tab != nullptr);
            REQUIRE(strip != nullptr);
            lv_area_t g;
            lv_area_t st;
            lv_obj_get_coords(grid_tab, &g);
            lv_obj_get_coords(strip, &st);
            CAPTURE(g.x1, g.y1, g.x2, g.y2, st.y2);
            CHECK(lv_area_is_in(&g, &card, 0));
            CHECK(lv_area_is_in(&st, &card, 0));
            const int rows = static_cast<int>(helix::color_palette(palette).size()) /
                             helix::color_palette_columns(palette);
            CHECK(lv_area_get_height(&g) / rows >= 20);
            picker.hide();
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(10);
        }
    }
    display.set_animations_enabled(animations);
}
