// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_temp_graph_swatches.cpp
 * @brief The temperature graph overlay's series chips show their colour as a
 *        swatch-painter circle.
 *
 * Run with: ./build/bin/helix-tests "[temp_graph][swatch]"
 */

#include "ui_nav_manager.h"
#include "ui_overlay_temp_graph.h"
#include "ui_swatch.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "temp_graph_controller.h"
#include "temp_graph_internal.h"
#include "theme_manager.h"

#include <array>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

class TempGraphSwatchFixture : public LVGLUITestFixture {
  protected:
    TempGraphSwatchFixture() {
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
    }

    ~TempGraphSwatchFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(TempGraphSwatchFixture, "Temp graph series chips paint their dot as a swatch",
                 "[temp_graph][swatch]") {
    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);
    lv_obj_t* chip_row = lv_obj_find_by_name(root, "chip_row");
    REQUIRE(chip_row != nullptr);
    const uint32_t chips = lv_obj_get_child_count(chip_row);
    REQUIRE(chips > 0);
    for (uint32_t i = 0; i < chips; ++i) {
        INFO("chip " << i);
        lv_obj_t* dot = lv_obj_get_child(lv_obj_get_child(chip_row, static_cast<int32_t>(i)), 0);
        REQUIRE(dot != nullptr);
        CHECK(helix::ui::has_swatch_paint(dot));
        CHECK(lv_obj_get_style_radius(dot, LV_PART_MAIN) == LV_RADIUS_CIRCLE);
        // The dot shows its series' colour, as the chip's colour subject holds it.
        lv_subject_t* color =
            lv_xml_get_subject(nullptr, ("temp_graph_chip_color_" + std::to_string(i)).c_str());
        REQUIRE(color != nullptr);
        CHECK(lv_color_eq(helix::ui::swatch_color_of(dot), lv_subject_get_color(color)));
    }
    NavigationManager::instance().go_back();
    settle();
}

TEST_CASE_METHOD(TempGraphSwatchFixture, "Temp graph series chip lights while its series shows",
                 "[temp_graph][swatch]") {
    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    lv_obj_t* chip_row = lv_obj_find_by_name(overlay.get_root(), "chip_row");
    REQUIRE(chip_row != nullptr);
    REQUIRE(lv_obj_get_child_count(chip_row) > 0);
    lv_obj_t* chip = lv_obj_get_child(chip_row, 0);
    // The chip's XML binds its checked state to this subject, which says
    // whether the series is drawn.
    lv_subject_t* visible = lv_xml_get_subject(nullptr, "temp_graph_chip_visible_0");
    REQUIRE(visible != nullptr);
    const int32_t visible_before = lv_subject_get_int(visible);
    CHECK(lv_obj_has_state(chip, LV_STATE_CHECKED) == (visible_before == 1));

    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(lv_subject_get_int(visible) == 1 - visible_before);
    CHECK(lv_obj_has_state(chip, LV_STATE_CHECKED) == (visible_before == 0));
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(lv_obj_has_state(chip, LV_STATE_CHECKED) == (visible_before == 1));
    // A hidden series' chip stays fully opaque, so its name reads on any theme.
    CHECK(lv_obj_get_style_opa(chip, LV_PART_MAIN) == LV_OPA_COVER);
    NavigationManager::instance().go_back();
    settle();
}

TEST_CASE_METHOD(TempGraphSwatchFixture,
                 "Temp graph series colors come from the theme and map back from either set",
                 "[temp_graph][swatch][palette]") {
    for (int i = 0; i < helix::kTempGraphPaletteSize; ++i) {
        CAPTURE(i);
        const std::string token = "temp_series_" + std::to_string(i);
        CHECK(
            lv_color_eq(helix::temp_graph_series_color(i), theme_manager_get_color(token.c_str())));
        // A color saved under either theme maps back to its slot.
        CHECK(helix::temp_graph_series_index(theme_manager_get_color((token + "_dark").c_str())) ==
              i);
        CHECK(helix::temp_graph_series_index(theme_manager_get_color((token + "_light").c_str())) ==
              i);
    }
    // The palette wraps, and a color it does not hold maps to no slot.
    CHECK(lv_color_eq(helix::temp_graph_series_color(helix::kTempGraphPaletteSize),
                      helix::temp_graph_series_color(0)));
    CHECK(helix::temp_graph_series_index(lv_color_hex(0x010203)) == -1);
}

TEST_CASE_METHOD(TempGraphSwatchFixture,
                 "Temp graph series keep their palette slot across a theme change",
                 "[temp_graph][swatch][palette]") {
    ui_temp_graph_t* graph = ui_temp_graph_create(test_screen());
    REQUIRE(graph != nullptr);
    // A palette color resolved under the other theme draws in this theme's set.
    const bool dark = theme_manager_is_dark_mode();
    const std::string other = std::string("temp_series_1") + (dark ? "_light" : "_dark");
    const SeriesId bed =
        ui_temp_graph_add_series(graph, "Bed", theme_manager_get_color(other.c_str()));
    const lv_color_t custom = lv_color_hex(0x123456);
    const SeriesId sensor = ui_temp_graph_add_series(graph, "Sensor", custom);
    // Looked up before the theme flips: nothing between the two flips may stop
    // the case, or the theme would stay flipped for every case after it.
    const auto* bed_meta = helix::temp_graph_internal::find_meta_by_id(graph, bed);
    const auto* sensor_meta = helix::temp_graph_internal::find_meta_by_id(graph, sensor);
    REQUIRE(bed_meta != nullptr);
    REQUIRE(sensor_meta != nullptr);
    const auto color_of = [&](SeriesId id) { return (id == bed ? bed_meta : sensor_meta)->color; };
    CHECK(lv_color_eq(color_of(bed), helix::temp_graph_series_color(1)));

    // The theme flips: the palette series follows to the new set, a custom
    // color stays.
    const lv_color_t before = helix::temp_graph_series_color(1);
    theme_manager_toggle_dark_mode();
    settle();
    const lv_color_t after = helix::temp_graph_series_color(1);
    const bool flipped = !lv_color_eq(before, after);
    const bool follows = lv_color_eq(color_of(bed), after);
    const bool custom_kept = lv_color_eq(color_of(sensor), custom);
    theme_manager_toggle_dark_mode();
    settle();
    CHECK(theme_manager_is_dark_mode() == dark);
    CHECK(flipped);
    CHECK(follows);
    CHECK(custom_kept);

    ui_temp_graph_destroy(graph);
    settle();
}
