// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spool_canvas.h"

#include "../../src/ui/filament/ui_spool_canvas_internal.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_widget_labels.h"
#include "../test_helpers/tile_boxes.h"
#include "ams_state.h"
#include "ams_types.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "panel_widget_manager.h"
#include "panel_widget_size.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/active_spool_widget.h"
#include "src/ui/panel_widgets/clock_widget.h"
#include "src/ui/panel_widgets/maintenance_model.h"
#include "src/ui/panel_widgets/maintenance_widget.h"
#include "theme_manager.h"
#include "xml_registration.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::widget_size;
using json = nlohmann::json;
using test::Box;
using test::kCell;
using test::kFull;
using test::kStrip;
using test::kWide;

namespace {

constexpr uint32_t kTestSpoolColor = 0x00FF00; // distinct green, != kDefaultColor

constexpr uint32_t kDefaultWhite = 0xE0E0E0; // ui_spool_canvas.cpp kDefaultColor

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

/// The clock instance's size-mode subject.
int clock_size_mode(const ClockWidget& widget) {
    auto* subject = lv_xml_get_subject(nullptr, widget.size_subject_name().c_str());
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

/// The time label the tile shows: the full time or the one without its AM/PM marker.
lv_obj_t* shown_time(PanelWidgetHarness<ClockWidget>& h) {
    lv_obj_t* full = h.child("clock_time");
    lv_obj_t* short_time = h.child("clock_time_short");
    REQUIRE(full != nullptr);
    REQUIRE(short_time != nullptr);
    REQUIRE(lv_obj_is_hidden(full) != lv_obj_is_hidden(short_time));
    return lv_obj_is_hidden(full) ? short_time : full;
}

int lines_drawn(lv_obj_t* label) {
    lv_obj_update_layout(label);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    return lv_obj_get_content_height(label) / lv_font_get_line_height(font);
}

struct MaintenanceTileFixture : public LVGLUITestFixture {
    MaintenanceTileFixture() {
        theme_manager_refresh_layout_constants(lv_display_get_default());
        helix::unregister_idle_xml_components();
        StaticSubjectRegistry::instance().deinit_one("MaintenanceModelSubjects");
        PanelWidgetManager::instance().init_widget_subjects();
        identify_printer();
    }
    ~MaintenanceTileFixture() override {
        StaticSubjectRegistry::instance().deinit_one("MaintenanceModelSubjects");
        drain();
    }
    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// A running print's duration, seeded so the first reading only sets the baseline.
    void seed_print(int seconds) {
        lv_subject_t* d = state().print_state().get_print_duration_subject();
        const int base = lv_subject_get_int(d) + 7;
        lv_subject_set_int(d, base);
        drain();
        lv_subject_set_int(d, base + seconds);
        drain();
    }

    /// Discovery has run on an enclosed printer, so the meters take their defaults.
    void identify_printer() {
        PrinterDiscovery hw;
        hw.parse_objects(json::array({"extruder", "controller_fan board"}));
        state().set_hardware(hw);
        state().capabilities_state().set_has_chamber_filter_fan(true);
        drain();
    }
};

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

bool shown(PanelWidgetHarness<MaintenanceWidget>& h, const char* name) {
    lv_obj_t* obj = h.child(name);
    REQUIRE(obj != nullptr);
    return shown(obj);
}

} // namespace

// active_spool picks compact or wide layout from physical pixels, not
// colspan, and keeps it when the instance is recycled (#1109).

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

// clock picks its mode from physical pixels on width and height, not colspan/rowspan.

TEST_CASE_METHOD(LVGLUITestFixture, "clock mode follows pixels on both axes, not spans",
                 "[widget_size][clock]") {
    require_font_tokens_distinct();

    PanelWidgetHarness<ClockWidget> h(test_screen(), "clock");
    lv_obj_t* time_label = h.child("clock_time");
    lv_obj_t* date_label = h.child("clock_date");
    lv_obj_t* uptime_label = h.child("clock_uptime");
    REQUIRE(time_label != nullptr);
    REQUIRE(date_label != nullptr);
    REQUIRE(uptime_label != nullptr);

    // Where the uptime sits: off, on the date's line, below it, or right under it.
    enum class Uptime { Off, Beside, Below, Under };
    struct Row {
        const char* name;
        int colspan, rowspan, width, height, mode;
        const char *time_font, *date_font; // nullptr: not this row's concern
        Uptime uptime;
    };
    const int short_h = h_tall() - 1;
    const Row rows[] = {
        {"time only", 4, 4, 40, short_h, 0, nullptr, "font_body", Uptime::Off},
        {"date wherever it fits", 3, 2, w_normal() - 1, short_h, 1, nullptr, nullptr, Uptime::Off},
        // Width alone cannot promote a short box to mode 3.
        {"wide row", 1, 1, w_wide(), short_h, 4, "font_heading", "font_body", Uptime::Beside},
        {"expanded", 1, 1, w_normal(), h_tall(), 2, "font_heading", "font_body", Uptime::Under},
        {"large", 1, 1, w_wide(), h_tall(), 3, "font_xl", "font_heading", Uptime::Under},
        {"short two columns", 2, 1, w_normal(), short_h, 2, nullptr, nullptr, Uptime::Below},
        {"short one column", 1, 1, w_normal() - 1, short_h, 1, nullptr, nullptr, Uptime::Off},
        {"beside wins over stacking", 2, 1, w_wide(), short_h, 4, nullptr, nullptr, Uptime::Beside},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        h.resize(row.colspan, row.rowspan, row.width, row.height);
        CHECK(clock_size_mode(h.widget()) == row.mode);
        if (row.time_font) {
            CHECK(lv_obj_get_style_text_font(time_label, LV_PART_MAIN) ==
                  theme_manager_get_font(row.time_font));
        }
        if (row.date_font) {
            CHECK(lv_obj_get_style_text_font(date_label, LV_PART_MAIN) ==
                  theme_manager_get_font(row.date_font));
        }
        if (row.mode > 0) {
            CHECK_FALSE(lv_obj_is_hidden(date_label));
        }
        CHECK(lv_obj_is_hidden(uptime_label) == (row.uptime == Uptime::Off));
        if (row.uptime == Uptime::Off) {
            continue;
        }
        lv_area_t date_area, uptime_area, box_area;
        lv_obj_get_coords(date_label, &date_area);
        lv_obj_get_coords(uptime_label, &uptime_area);
        lv_obj_get_coords(h.root(), &box_area);
        if (row.uptime == Uptime::Beside) {
            CHECK(uptime_area.x1 >= date_area.x2);
            CHECK(uptime_area.y1 < date_area.y2);
            CHECK(date_area.y1 < uptime_area.y2);
            CHECK(date_area.x1 >= box_area.x1);
            CHECK(uptime_area.x2 <= box_area.x2);
        } else {
            CHECK(uptime_area.y1 > date_area.y1);
            CHECK(uptime_area.y2 <= box_area.y2);
            if (row.uptime == Uptime::Under) {
                CHECK(uptime_area.y1 == date_area.y2 + 1);
            }
        }
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a compact clock keeps the time on one line, dropping AM/PM only when it must",
                 "[widget_size][clock]") {
    auto& display = DisplaySettingsManager::instance();
    const TimeFormat saved_format = display.get_time_format();
    display.set_time_format(TimeFormat::HOUR_12);
    PanelWidgetHarness<ClockWidget> h(test_screen(), "clock");

    // One grid track at 800x480: "12:58 PM" fits no compact font across it.
    h.resize(1, 1, 54, 54);
    REQUIRE(clock_size_mode(h.widget()) == 0);
    CHECK(shown_time(h) == h.child("clock_time_short"));
    CHECK(lines_drawn(shown_time(h)) == 1);

    // A short box wide enough for the full time keeps its AM/PM marker.
    h.resize(2, 1, 140, 30);
    REQUIRE(clock_size_mode(h.widget()) == 0);
    CHECK(shown_time(h) == h.child("clock_time"));
    CHECK(lines_drawn(shown_time(h)) == 1);

    // A track narrowed by a roomy theme gap still shows the time in a readable
    // font, above the smallest.
    for (int w = 46; w <= 56; w += 2) {
        INFO("track width " << w);
        h.resize(1, 1, w, w);
        REQUIRE(clock_size_mode(h.widget()) == 0);
        CHECK(lv_obj_get_style_text_font(shown_time(h), LV_PART_MAIN) !=
              theme_manager_get_font("font_xs"));
    }

    display.set_time_format(saved_format);
}

// The maintenance tile's wiring of maintenance_tile_layout.h: rung and parts per box, the
// square ring and the total line.

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: each box lands on its rung and shows its own parts",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");

    struct Row {
        Box box;
        std::vector<const char*> drawn, absent;
    };
    const std::vector<Row> rows = {
        {kStrip, {"mt_strip"}, {"mt_ring", "mt_full"}},
        {kCell, {"mt_ring", "mt_ring_name"}, {"mt_list", "mt_strip"}},
        {kWide, {"mt_ring", "mt_list", "mt_list_row_2"}, {"mt_ring_name"}},
        {kFull, {"mt_full", "mt_row_0", "mt_total"}, {"mt_main"}},
    };
    for (const Row& row : rows) {
        CAPTURE(row.box.w, row.box.h);
        h.resize(1, 1, row.box.w, row.box.h);
        CHECK(subject_int("maintenance_rung") == static_cast<int>(row.box.rung));
        for (const char* name : row.drawn) {
            INFO(name);
            CHECK(shown(h, name));
        }
        for (const char* name : row.absent) {
            INFO(name);
            CHECK_FALSE(shown(h, name));
        }
    }
}

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: a meter turned off leaves its rows, not the rung",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");
    h.resize(1, 1, kWide.w, kWide.h);
    for (int i = 2; i < maintenance::kMeterCount; ++i)
        maintenance_model::set_interval_choice(i, 0);
    drain();
    CHECK_FALSE(shown(h, "mt_list_row_2"));
    CHECK(shown(h, "mt_list_row_0"));
    CHECK(subject_int("maintenance_rung") == static_cast<int>(kWide.rung));
}

TEST_CASE_METHOD(MaintenanceTileFixture,
                 "maintenance tile: ranked rows show the most due, and the rung does not move",
                 "[widget_size][maintenance]") {
    PanelWidgetHarness<MaintenanceWidget> h(test_screen(), "maintenance");
    h.resize(1, 1, kFull.w, kFull.h);
    const int rung = subject_int("maintenance_rung");
    const int nozzle = static_cast<int>(maintenance::MeterId::Nozzle);
    maintenance_model::set_interval_choice(nozzle, maintenance::interval_choice_index(25));
    lv_subject_t* row = lv_xml_get_subject(nullptr, "maintenance_r0_name");
    REQUIRE(row != nullptr);
    seed_print(3600 * 20);
    CHECK(std::string(lv_subject_get_string(row)) == "Nozzle");
    CHECK(subject_int("maintenance_rung") == rung);
}
