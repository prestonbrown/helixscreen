// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/scoped_geometry.h"
#include "controls_panel_fixture.h"
#include "helix/ui/text_metrics.h"
#include "i18n_plural.h"
#include "lvgl/src/misc/lv_area_private.h" // lv_area_is_in
#include "printer_fan_state.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "system_settings_manager.h"
#include "temperature_sensor_manager.h"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// The Controls "Calibration & Tools" grid refits its visible tiles to its own
// size, so no tile lands in a row the card clips. At the test display's
// 800x480 the card is wide: up to 4 tiles lay out 2x2, 5-6 as 3x2, 7 as 4x2.

namespace {

struct GridShape {
    int visible = 0;
    int rows = 0;
    int max_columns = 0;
    bool all_inside = true;
    /// The rows of tiles and their gaps take up the grid's height, to within
    /// the pixel per row that whole-pixel tiles may leave over.
    bool fills_height = false;
};

class ControlsCalibGridFixture : public ControlsPanelFixture {
  public:
    void set(const char* name, int value) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, value);
    }

    GridShape shape() {
        settle();
        lv_obj_t* grid = lv_obj_find_by_name(panel_obj, "calib_tools_grid");
        REQUIRE(grid != nullptr);
        lv_area_t g;
        lv_obj_get_coords(grid, &g);

        GridShape out;
        std::multiset<int32_t> row_tops;
        for (uint32_t i = 0; i < lv_obj_get_child_count(grid); ++i) {
            lv_obj_t* tile = lv_obj_get_child(grid, static_cast<int32_t>(i));
            if (lv_obj_is_hidden(tile)) {
                continue;
            }
            lv_area_t t;
            lv_obj_get_coords(tile, &t);
            out.visible++;
            row_tops.insert(t.y1);
            if (t.y2 > g.y2 || t.x2 > g.x2) {
                out.all_inside = false;
            }
        }
        std::set<int32_t> rows(row_tops.begin(), row_tops.end());
        out.rows = static_cast<int>(rows.size());
        int32_t min_h = INT32_MAX;
        for (uint32_t i = 0; i < lv_obj_get_child_count(grid); ++i) {
            lv_obj_t* tile = lv_obj_get_child(grid, static_cast<int32_t>(i));
            if (!lv_obj_is_hidden(tile)) {
                min_h = std::min(min_h, lv_obj_get_height(tile));
            }
        }
        const int32_t gap = lv_obj_get_style_pad_row(grid, LV_PART_MAIN);
        out.fills_height = out.rows > 0 && out.rows * min_h + (out.rows - 1) * gap >=
                                               lv_obj_get_content_height(grid) - out.rows;
        for (int32_t y : rows) {
            out.max_columns = std::max(out.max_columns, static_cast<int>(row_tops.count(y)));
        }
        return out;
    }

    lv_obj_t* grid() {
        lv_obj_t* g = lv_obj_find_by_name(panel_obj, "calib_tools_grid");
        REQUIRE(g != nullptr);
        return g;
    }

    /// Pin the grid to a box of its own, as a different card shape would give it.
    void resize_grid(int32_t w, int32_t h) {
        lv_obj_set_flex_grow(grid(), 0);
        lv_obj_set_size(grid(), w, h);
        settle();
        // The resize lays the grid out, which refits it, which lays it out once more.
        settle();
    }

    /// Whether the caption under the Bed Mesh glyph is shown.
    bool bed_mesh_label_shown() {
        lv_obj_t* label = find_label(grid(), "Bed Mesh");
        REQUIRE(label != nullptr);
        return !lv_obj_is_hidden(label);
    }

    static lv_obj_t* find_label(lv_obj_t* obj, const char* text) {
        if (lv_obj_check_type(obj, &lv_label_class)) {
            const char* t = lv_label_get_text(obj);
            if (t && std::string(t) == text) {
                return obj;
            }
        }
        for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
            if (lv_obj_t* hit = find_label(lv_obj_get_child(obj, static_cast<int32_t>(i)), text)) {
                return hit;
            }
        }
        return nullptr;
    }

    /// Bed Mesh, Z Calibration and Service Mode are always shown; each flag adds
    /// one tile. Service Mode takes a cell like any other, so it counts.
    /// Beta features stay off: no tile depends on them.
    void show(int qgl, int z_tilt, int pa, int screws, int tool_offsets) {
        set("show_beta_features", 0);
        set("printer_has_tool_offset_cal", tool_offsets);
        set("hide_manual_z_calibration", 0);
        set("printer_has_qgl", qgl);
        set("printer_has_z_tilt", z_tilt);
        set("printer_has_pa_cal", pa);
        set("printer_has_screws_tilt", screws);
    }
};

} // namespace

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls calibration grid picks columns from the visible tile count",
                 "[controls][calib-grid]") {
    // fills and captions are -1 on the shapes that do not pin them.
    struct Row {
        const char* name;
        int pa, screws, tool_offsets;
        int box_w, box_h, gap; // 0: the card's own
        int visible, rows, columns, fills, captions;
    };
    const Row row = GENERATE(Row{"4 tiles, narrowed from 6", 0, 0, 0, 0, 0, 0, 4, 2, 2, -1, -1},
                             Row{"6 tiles", 1, 1, 0, 0, 0, 0, 6, 2, 3, 1, 1},
                             Row{"7 tiles", 1, 1, 1, 0, 0, 0, 7, 2, 4, -1, -1},
                             Row{"a tall grid", 1, 1, 0, 220, 300, 0, 6, 3, 2, 1, 1},
                             Row{"too small for captions", 1, 1, 0, 120, 80, 0, 6, 0, 0, -1, 0},
                             Row{"wide gaps", 1, 1, 0, 266, 241, 12, 6, 0, 0, 1, -1});
    INFO(row.name);
    build();
    show(1, 0, 1, 1, 0);
    REQUIRE(shape().max_columns == 3);
    show(1, 0, row.pa, row.screws, row.tool_offsets);
    if (row.gap) {
        lv_obj_set_style_pad_column(grid(), row.gap, LV_PART_MAIN);
        lv_obj_set_style_pad_row(grid(), row.gap, LV_PART_MAIN);
    }
    if (row.box_w) {
        resize_grid(row.box_w, row.box_h);
    }

    const GridShape s = shape();
    CHECK(s.visible == row.visible);
    CHECK(s.all_inside);
    if (row.rows) {
        CHECK(s.rows == row.rows);
        CHECK(s.max_columns == row.columns);
    } else {
        CHECK(s.rows * s.max_columns >= row.visible);
    }
    if (row.fills >= 0) {
        CHECK(s.fills_height);
    }
    if (row.captions >= 0) {
        CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "calib_grid_labels")) == row.captions);
        CHECK(bed_mesh_label_shown() == (row.captions == 1));
    }
}

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls Z Calibration steps aside where it would end on one head's own offset",
                 "[controls][calib-grid][per_head]") {
    build();
    show(0, 0, 0, 0, 0);

    set("z_offset_cal_refused", 0);
    settle();
    CHECK_FALSE(hidden_in_panel("btn_z_calibration"));

    set("z_offset_cal_refused", 1);
    settle();
    CHECK(hidden_in_panel("btn_z_calibration"));
    set("z_offset_cal_refused", 0);
}

TEST_CASE_METHOD(ControlsCalibGridFixture,
                 "Controls Nozzle Offset tile shows only once a macro is assigned",
                 "[controls][calib-grid][nozzle_offset_cal]") {
    auto& macros = StandardMacros::instance();
    macros.set_macro(StandardMacroSlot::NozzleOffsetCal, "");
    build();
    show(0, 0, 0, 0, 0);

    settle();
    CHECK(hidden_in_panel("btn_nozzle_offset"));
    const int without = shape().visible;

    macros.set_macro(StandardMacroSlot::NozzleOffsetCal, "CALIBRATE_Z_EDDY");
    settle();
    CHECK_FALSE(hidden_in_panel("btn_nozzle_offset"));
    CHECK(shape().visible == without + 1);

    macros.set_macro(StandardMacroSlot::NozzleOffsetCal, "");
    settle();
    CHECK(hidden_in_panel("btn_nozzle_offset"));
}

// The Controls temperature card's "N more sensors" row, its only sensor output.
// The count is every enabled
// sensor except the chamber one (which has its own row), and tapping the row
// opens the sensors overlay.

using helix::sensors::TemperatureSensorManager;

namespace {

void collect_label_text(lv_obj_t* obj, std::vector<std::string>& out) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char* txt = lv_label_get_text(obj);
        if (txt && txt[0]) {
            out.emplace_back(txt);
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        collect_label_text(lv_obj_get_child(obj, static_cast<int32_t>(i)), out);
    }
}

class ControlsMoreSensorsFixture : public ControlsPanelFixture {
  public:
    ControlsMoreSensorsFixture() {
        auto& tsm = TemperatureSensorManager::instance();
        tsm.deinit_subjects();
        tsm.init_subjects();
    }

    ~ControlsMoreSensorsFixture() override {
        TemperatureSensorManager::instance().discover({});
        TemperatureSensorManager::instance().deinit_subjects();
    }

    lv_obj_t* list() {
        lv_obj_t* l = lv_obj_find_by_name(panel_obj, "secondary_temps_list");
        REQUIRE(l != nullptr);
        return l;
    }

    /// The row's caption, or "" when the row is not shown (the chevron glyph
    /// is not a caption).
    std::string caption() {
        if (lv_obj_is_hidden(list())) {
            return "";
        }
        std::vector<std::string> labels;
        collect_label_text(list(), labels);
        for (const auto& t : labels) {
            if (t.size() > 12 && t.compare(t.size() - 12, 12, "more sensors") == 0) {
                return t;
            }
        }
        return "";
    }
};

} // namespace

TEST_CASE_METHOD(ControlsMoreSensorsFixture,
                 "Controls more-sensors row counts every enabled non-chamber sensor",
                 "[controls][temps][more-sensors]") {
    auto discover = [this](const std::vector<std::string>& objects) {
        TemperatureSensorManager::instance().discover(helix::test::discovery_of(objects));
        if (panel_obj) {
            settle();
        }
    };
    discover({"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
              "temperature_sensor chamber"});
    build_and_activate();
    CHECK(caption() == "2 more sensors");

    discover({"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
              "temperature_fan exhaust_fan", "temperature_sensor chamber"});
    CHECK(caption() == "3 more sensors");

    discover({"temperature_sensor chamber"});
    CHECK(caption().empty());
}

TEST_CASE_METHOD(ControlsMoreSensorsFixture, "Controls more-sensors row follows a language switch",
                 "[controls][temps][more-sensors][i18n]") {
    TemperatureSensorManager::instance().discover(helix::test::discovery_of(
        {"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi"}));
    build_and_activate();
    REQUIRE(caption() == "2 more sensors");

    helix::SystemSettingsManager::instance().set_language("de");
    settle();
    char want[64];
    std::snprintf(want, sizeof(want), helix::ui::tr_plural(nullptr, "%d more sensors", 2), 2);
    REQUIRE(std::string(want) != "2 more sensors");
    lv_obj_t* label = lv_obj_find_by_name(panel_obj, "more_sensors_label");
    REQUIRE(label != nullptr);
    CHECK(std::string(lv_label_get_text(label)) == want);
}

// Controls panel captions in long languages: each stays inside its tile or row.

namespace {

class ControlsCaptionFixture : public ControlsPanelFixture {
  public:
    ControlsCaptionFixture() {
        auto& tsm = TemperatureSensorManager::instance();
        tsm.deinit_subjects();
        tsm.init_subjects();
    }

    ~ControlsCaptionFixture() override {
        TemperatureSensorManager::instance().discover({});
        TemperatureSensorManager::instance().deinit_subjects();
    }
};

lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

int32_t line_height_of(lv_obj_t* label) {
    return lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN));
}

void check_even_split(ControlsCaptionFixture& fx) {
    const int32_t motion = lv_obj_get_width(fx.named("btn_motion"));
    const int32_t motors = lv_obj_get_width(fx.named("motors_slot"));
    CHECK(std::abs(motion - motors) <= 2);
}

void check_motors_whole(ControlsCaptionFixture& fx) {
    lv_obj_t* tile = fx.named("btn_motors");
    lv_obj_t* caption = fx.named("home_tile_caption", tile);
    REQUIRE_FALSE(lv_obj_is_hidden(caption));
    REQUIRE(std::string(lv_label_get_text(caption)) != "Motors Off");

    const lv_area_t box = coords_of(tile);
    const lv_area_t text = coords_of(caption);
    const lv_area_t glyph = coords_of(fx.named("btn_motors_icon", tile));
    CHECK(lv_area_is_in(&text, &box, 0));
    CHECK(lv_area_is_in(&glyph, &box, 0));
    // One line, and the label's own text fits its width.
    CHECK(lv_area_get_height(&text) <= line_height_of(caption));
    CHECK(helix::ui::label_width(caption) <= lv_area_get_width(&text));
}

// The caption is wider than its half: Motors Off takes what it needs, and Motion
// keeps its own content.
void check_motors_widens(ControlsCaptionFixture& fx) {
    lv_obj_t* motion = fx.named("btn_motion");
    CHECK(lv_obj_get_width(fx.named("motors_slot")) > lv_obj_get_width(motion));
    CHECK(lv_obj_get_content_width(motion) >= lv_obj_get_width(lv_obj_get_child(motion, 0)));
    lv_obj_t* caption = fx.named("home_tile_caption", fx.named("btn_motors"));
    CHECK(lv_obj_get_height(caption) <= line_height_of(caption));
}

// A caption longer than any shipped one still lies inside its tile, wrapped.
void check_calib_wraps(ControlsCaptionFixture& fx) {
    lv_obj_t* tile = fx.named("btn_bed_mesh");
    lv_obj_t* caption = fx.named("home_tile_caption", tile);
    REQUIRE_FALSE(lv_obj_is_hidden(caption));
    lv_label_set_text(caption, "Maillage du plateau et vis de réglage");
    lv_obj_update_layout(fx.panel_obj);
    REQUIRE(helix::ui::label_width(caption) > lv_obj_get_content_width(tile));

    const lv_area_t box = coords_of(tile);
    const lv_area_t text = coords_of(caption);
    CHECK(lv_area_is_in(&text, &box, 0));
    CHECK(lv_obj_get_height(caption) > line_height_of(caption));
}

void check_qgl_quick(ControlsCaptionFixture& fx) {
    lv_obj_t* quick = fx.named("btn_qgl_quick");
    lv_obj_t* label = lv_obj_get_child_by_type(quick, 0, &lv_label_class);
    REQUIRE(label != nullptr);
    CHECK(helix::ui::label_width(label) <= lv_obj_get_content_width(quick));
}

void check_fan_speed_word(ControlsCaptionFixture& fx) {
    lv_obj_t* row = lv_obj_get_child(fx.named("secondary_fans_list"), 0);
    lv_obj_t* speed = fx.named("fan_speed_label", row);
    REQUIRE(std::string(lv_label_get_text(speed)) != "Off");
    const lv_area_t s = coords_of(speed);
    CHECK(coords_of(fx.named("fan_name_label", row)).x2 < s.x1);
    CHECK(s.x2 < coords_of(fx.named("fan_indicator", row)).x1);
}

void check_more_sensors(ControlsCaptionFixture& fx) {
    lv_obj_t* chevron = lv_obj_get_child(fx.named("secondary_temps_list"), -1);
    CHECK(coords_of(fx.named("more_sensors_label")).x2 < coords_of(chevron).x1);
}

} // namespace

TEST_CASE_METHOD(ControlsCaptionFixture, "Controls captions stay whole in long languages",
                 "[controls][i18n][motors][calib-grid][fans][more-sensors][slow]") {
    struct Row {
        const char* name;
        int w, h;
        const char* language;
        void (*check)(ControlsCaptionFixture&);
    };
    const Row row =
        GENERATE(Row{"even split where it fits", 800, 480, "en", check_even_split},
                 Row{"Motors Off whole", 800, 480, "ru", check_motors_whole},
                 Row{"Motors Off wider than its half", 724, 480, "ru", check_motors_widens},
                 Row{"calibration tile wraps", 480, 272, "en", check_calib_wraps},
                 Row{"QGL quick action", 480, 272, "es", check_qgl_quick},
                 Row{"fan speed word clear of its icon", 480, 320, "pt", check_fan_speed_word},
                 Row{"more sensors short of its chevron", 480, 320, "fr", check_more_sensors});
    INFO(row.name);
    state().fan_state().init_fans({"fan", "fan_generic exhaust", "heater_fan hotend_fan"});
    TemperatureSensorManager::instance().discover(
        helix::test::discovery_of({"temperature_sensor mcu_temp", "temperature_sensor raspberry_pi",
                                   "temperature_fan exhaust_fan"}));
    std::optional<helix::test::ScopedGeometry> geometry;
    if (row.w != 800) {
        geometry.emplace(row.w, row.h);
    }
    // The dense 480x272 dashboard is the landscape MICRO tier.
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int bp_before = lv_subject_get_int(bp);
    if (row.h == 272) {
        lv_subject_set_int(bp, 0);
    }

    build_and_activate();
    lv_subject_set_int(lv_xml_get_subject(nullptr, "printer_has_qgl"), 1);
    helix::SystemSettingsManager::instance().set_language(row.language);
    settle();
    row.check(*this);
    lv_subject_set_int(bp, bp_before);
}

TEST_CASE_METHOD(ControlsCaptionFixture,
                 "Motion drops its icon, never its label, where the label cannot fit beside it",
                 "[controls][i18n][motors]") {
    helix::test::ScopedGeometry tiny(480, 320);
    build_and_activate();
    lv_obj_t* button = named("btn_motion");
    lv_obj_t* icon = named("btn_motion_icon", button);
    lv_obj_t* label = named("btn_motion_label", button);
    auto label_inside = [&]() {
        lv_area_t box;
        lv_area_t text;
        lv_obj_get_coords(button, &box);
        lv_obj_get_coords(label, &text);
        return lv_area_is_in(&text, &box, 0);
    };

    // English fits beside the icon.
    CHECK_FALSE(lv_obj_is_hidden(icon));
    CHECK(label_inside());

    // French's label does not, so the icon goes and the label stays whole.
    helix::SystemSettingsManager::instance().set_language("fr");
    settle();
    REQUIRE(std::string(lv_label_get_text(label)) != "Motion");
    CHECK(lv_obj_is_hidden(icon));
    CHECK(label_inside());
}
