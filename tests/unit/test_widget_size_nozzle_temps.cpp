// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_nozzle_temps.cpp
 * @brief nozzle_temps rows take their label, width and font from the layout
 * subjects on_size_changed publishes — including rows built by a LATE
 * rebuild, which read the current subject values the moment they are created.
 *
 * `on_size_changed` (nozzle_temps_widget.cpp) measures text, computes
 * `decide_nozzle_layout()`, and publishes the whole verdict as three subjects
 * (`<inst>_row_label_mode`, `<inst>_row_columns`, `<inst>_row_compact`).
 * Everything the rows show is bound off them in XML: which of the three
 * spelling labels is hidden, the row width, the container flow, the compact
 * font. `PanelWidgetManager` always calls `on_size_changed()` synchronously
 * right after `attach()`, so a row built at attach() is correct before
 * anything paints. But `rebuild_rows()` also runs later, off
 * `extruder_version_subject` (late tool discovery, a reconnect) — and a real
 * touchscreen never gets a second `on_size_changed` after that. A row built
 * by that second rebuild is what these tests target: it must agree with its
 * siblings because its binds read the still-current subjects, not because
 * anything re-applied a decision to it.
 *
 * Each case resizes the widget with a colspan that *contradicts* the old
 * ">= 2" rule (colspan=1 with a wide grant; colspan=2 with a narrow one), so
 * a span-reading implementation fails here instead of passing by coincidence
 * — same technique as test_widget_size_fan_stack.cpp.
 *
 * The mock `--test` printer backend only ever exposes one extruder, so the
 * 2-row path below is unreachable by driving the real app; these tests
 * populate `ToolState` and `PrinterState` directly to reach it.
 *
 * The last cases cover the value the same way. A row's text and color are
 * bindings off subjects the widget publishes, so they pin the text of each
 * heat state, the tone it draws in, the bed radiator following the bed
 * reading, and the display-sleep hold (lv_subject_hold_obj_observers())
 * skipping all of it and releasing it onto the latest reading.
 */

#include "ui_nav_manager.h"
#include "ui_overlay_temp_graph.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "ams_state.h"
#include "core/temp_unit_subject.h"
#include "core/temperature_units.h"
#include "core/update_queue.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "remote_screen_settings_manager.h"
#include "src/ui/panel_widgets/nozzle_layout.h"
#include "src/ui/panel_widgets/nozzle_temps_widget.h"
#include "target_tool.h"
#include "tool_state.h"

#include <array>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// Fixture teardown for the ToolState singleton: it is not part of
/// LVGLUITestFixture's own init/deinit chain (that fixture only owns
/// PrinterState-family subjects), so a test that populates it must clear it
/// itself or later test files in the same binary inherit stale tools.
///
/// AmsState::instance() is cleared for the same reason: ToolState's short
/// labels are the active AMS backend's lane_noun(), so a backend a prior file
/// left registered would leak into this file's expected "Slot N" strings.
struct NozzleTempsFixture : public LVGLUITestFixture {
    NozzleTempsFixture() {
        AmsState::instance().clear_backends();
        // The layout subjects register on SubjectInitializer's panel-subject
        // phase in the app; the harness builds widgets directly, so drive the
        // same phase by hand (test_widget_size_camera.cpp does the same).
        PanelWidgetManager::instance().init_widget_subjects();
    }
    ~NozzleTempsFixture() override {
        ToolState::instance().deinit_subjects();
        AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

/// One extruder, one tool ("T0" -> "extruder"), matching the real mock
/// printer's single-nozzle topology.
void configure_one_extruder(PrinterState& state) {
    state.temperature_state().init_extruders({"extruder"});

    ToolState::instance().deinit_subjects();
    ToolState::instance().init_subjects(false);
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
    ToolState::instance().init_tools(hw);
}

/// Adds a second physical extruder ("T1" -> "extruder1") behind a
/// toolchanger. ToolState::tools() is updated FIRST so that when
/// PrinterState::init_extruders() bumps extruder_version_subject, the
/// deferred rebuild it triggers reads the already-current tool list rather
/// than racing it. observe<int>'s handler is queued via
/// helix::ui::queue_update() (NOT called inline from lv_subject_set_int —
/// "sync" describes when the *handler body* runs relative to the widget's
/// own state, not when it runs relative to this call), so the caller must
/// drain the UpdateQueue for NozzleTempsWidget::version_observer_ to fire.
void add_second_extruder(PrinterState& state) {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "extruder",
                                            "extruder1", "heater_bed", "gcode_move"}));
    ToolState::instance().init_tools(hw);

    state.temperature_state().init_extruders({"extruder", "extruder1"});
    helix::ui::UpdateQueue::instance().drain();
}

/// Adds a third physical extruder, so a rebuild can be provoked after the
/// widget has already settled into its two-column layout. Same ordering rule as
/// add_second_extruder(): ToolState first, then the version bump, then drain.
void add_third_extruder(PrinterState& state) {
    PrinterDiscovery hw;
    hw.parse_objects(
        nlohmann::json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "extruder",
                               "extruder1", "extruder2", "heater_bed", "gcode_move"}));
    ToolState::instance().init_tools(hw);

    state.temperature_state().init_extruders({"extruder", "extruder1", "extruder2"});
    helix::ui::UpdateQueue::instance().drain();
}

/// The nth row's declared width. Two-column layout resolves to lv_pct(48) via
/// the bound nozzle_row_half style; one-column to 100%.
int32_t nth_row_width(lv_obj_t* container, int index) {
    lv_obj_t* row = lv_obj_get_child(container, index);
    REQUIRE(row != nullptr);
    return lv_obj_get_style_width(row, LV_PART_MAIN);
}

/// One of the nth row's three spelling labels, found by container child index
/// (rows share label names, so a container-wide find_by_name would only ever
/// return the first row's).
lv_obj_t* nth_row_label(lv_obj_t* container, int index, const char* name) {
    lv_obj_t* row = lv_obj_get_child(container, index);
    REQUIRE(row != nullptr);
    lv_obj_t* label = lv_obj_find_by_name(row, name);
    REQUIRE(label != nullptr);
    return label;
}

/// The label-mode subject the first copy publishes.
int label_mode_subject_value() {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, "nozzle_temps_row_label_mode");
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

/// Every spelling label except the one the mode selects must be hidden, and
/// the value's target half hides below the text rungs — the bound outcome,
/// not a cached decision.
void check_one_label_visible(lv_obj_t* container, int index, NozzleLabelMode mode) {
    lv_obj_t* long_lbl = nth_row_label(container, index, "tool_label_long");
    lv_obj_t* short_lbl = nth_row_label(container, index, "tool_label_short");
    lv_obj_t* number_lbl = nth_row_label(container, index, "tool_label_number");
    lv_obj_t* target_lbl = nth_row_label(container, index, "target_label");
    CHECK(lv_obj_is_hidden(long_lbl) == (mode != NozzleLabelMode::Long));
    CHECK(lv_obj_is_hidden(short_lbl) == (mode != NozzleLabelMode::Short));
    CHECK(lv_obj_is_hidden(number_lbl) == (mode != NozzleLabelMode::Number));
    // The number/icon rungs budget the current-only value: the target half
    // is hidden there and drawn at the text rungs.
    const bool text_mode = mode == NozzleLabelMode::Long || mode == NozzleLabelMode::Short;
    CHECK(lv_obj_is_hidden(target_lbl) != text_mode);
}

/// The bed row, the container's last child.
lv_obj_t* bed_row_of(lv_obj_t* container) {
    lv_obj_t* bed_row = lv_obj_get_child(container, lv_obj_get_child_count(container) - 1);
    REQUIRE(bed_row != nullptr);
    return bed_row;
}

lv_obj_t* bed_part(lv_obj_t* container, const char* name) {
    lv_obj_t* part = lv_obj_find_by_name(bed_row_of(container), name);
    REQUIRE(part != nullptr);
    return part;
}

std::string text_of(lv_obj_t* label) {
    return lv_label_get_text(label);
}

lv_color_t text_color_of(lv_obj_t* label) {
    return lv_obj_get_style_text_color(label, LV_PART_MAIN);
}

lv_color_t theme_tone(const char* token) {
    return theme_manager_get_color(token);
}

/// One status frame: @p heater at @p temp with @p target (Celsius), applied and
/// settled before the caller reads a label.
void report(PrinterState& state, const char* heater, double temp, double target) {
    state.update_from_status(nlohmann::json{{heater, {{"temperature", temp}, {"target", target}}}});
    helix::ui::UpdateQueue::instance().drain();
}

/// A heater reading and what its row shows for it: the current half, the target
/// half, and the theme token the current half is colored in.
struct ValueLook {
    double temp;
    double target;
    const char* current;
    const char* target_text;
    const char* tone;
};

/// Feed @p look to @p heater and check both halves of its row's value.
void check_value(PrinterState& state, const char* heater, lv_obj_t* temp_label,
                 lv_obj_t* target_label, const ValueLook& look) {
    INFO("reading " << look.temp << " target " << look.target);
    report(state, heater, look.temp, look.target);
    CHECK(text_of(temp_label) == look.current);
    CHECK(text_of(target_label) == look.target_text);
    CHECK(lv_color_eq(text_color_of(temp_label), theme_tone(look.tone)));
}

// A heater in every heat state. The color follows the number on screen, not the
// raw reading: 219.6 prints "220" and is at temperature, 222.9 prints "223" and
// is cooling, and the band's edges are 217.4 (still heating) and 218.0.
constexpr ValueLook kHeaterLooks[] = {
    {23.5, 0.0, "23.5°", "off", "text_muted"},   // off: no target
    {45.3, 220.0, "45.3°", "/ 220°", "danger"},  // heating
    {217.4, 220.0, "217°", "/ 220°", "danger"},  // heating: a tenth under the band
    {218.0, 220.0, "218°", "/ 220°", "success"}, // at temperature: the band's low edge
    {219.6, 220.0, "220°", "/ 220°", "success"}, // at temperature: the reading as printed
    {222.0, 220.0, "222°", "/ 220°", "success"}, // at temperature: the band's high edge
    {222.9, 220.0, "223°", "/ 220°", "info"},    // cooling
    {60.0, 60.0, "60.0°", "/ 60.0°", "success"}, // at temperature: a tenth of a degree below 100
    {230.0, 0.0, "230°", "off", "text_muted"},   // off again: the target cleared
};

/// Ends a hold a failing test left on, so the next test starts released. Same
/// shape as test_subject_obj_observer_hold.cpp.
struct HoldScope {
    HoldScope() {
        lv_subject_hold_obj_observers(true);
    }
    ~HoldScope() {
        lv_subject_hold_obj_observers(false);
    }
    HoldScope(const HoldScope&) = delete;
    HoldScope& operator=(const HoldScope&) = delete;
};

/// Puts the display unit back to Celsius, and publishes it, when a test that
/// switched it ends.
struct CelsiusUnit {
    CelsiusUnit() {
        helix::units::set_display_temp_unit(helix::units::TempUnit::Celsius);
    }
    ~CelsiusUnit() {
        helix::units::set_display_temp_unit(helix::units::TempUnit::Celsius);
        helix::units::publish_temp_unit();
    }
    CelsiusUnit(const CelsiusUnit&) = delete;
    CelsiusUnit& operator=(const CelsiusUnit&) = delete;
};

} // namespace

TEST_CASE_METHOD(
    NozzleTempsFixture,
    "nozzle_temps: a row built by a late rebuild reuses the wide-grant label decision, "
    "not a colspan=1 span",
    "[widget_size][nozzle_temps]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);
    REQUIRE(lv_obj_get_child_count(container) == 2); // 1 extruder row + bed row

    // colspan=1 (old rule: current_colspan_ >= 2 is false -> short label) but
    // generously wide pixels, so decide_nozzle_layout() picks the long form.
    h.resize(1, 1, 600, 300);

    // Sanity: the resize itself drove the subject to Long, and the row that
    // already existed shows it — proves the bind really applied the verdict.
    REQUIRE(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));
    REQUIRE(std::string(lv_label_get_text(nth_row_label(container, 0, "tool_label_long"))) ==
            "Nozzle");
    check_one_label_visible(container, 0, NozzleLabelMode::Long);

    // Late tool discovery: a second extruder appears well after the widget
    // already knows it is wide. No further on_size_changed() call happens —
    // a real touchscreen never gets one after initial layout.
    add_second_extruder(state());
    REQUIRE(lv_obj_get_child_count(container) == 3); // 2 extruder rows + bed row

    // The freshly created second row must show the long form too: its binds
    // read the still-current subjects at creation. A colspan=1 reading
    // implementation shows the short form here instead.
    CHECK(std::string(lv_label_get_text(nth_row_label(container, 1, "tool_label_long"))) ==
          "Nozzle 2");
    check_one_label_visible(container, 1, NozzleLabelMode::Long);

    // Rows occupy distinct cells: at this width the widget is two-column, so
    // the second row sits to the RIGHT of the first, not piled onto it.
    lv_obj_update_layout(container);
    const int32_t x0 = lv_obj_get_x(lv_obj_get_child(container, 0));
    const int32_t x1 = lv_obj_get_x(lv_obj_get_child(container, 1));
    INFO("rows at x " << x0 << " and " << x1);
    CHECK(x1 > x0);
}

TEST_CASE_METHOD(
    NozzleTempsFixture,
    "nozzle_temps: a row built by a late rebuild reuses the narrow-grant label decision, "
    "not a colspan=2 span",
    "[widget_size][nozzle_temps]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);
    REQUIRE(lv_obj_get_child_count(container) == 2);

    // colspan=2 (old rule: long label) but a 100px grant, which no spelling of
    // the label fits beside the value at the normal font — the ladder lands on
    // a narrower rung.
    h.resize(2, 1, 100, 300);

    const int mode = label_mode_subject_value();
    REQUIRE(mode != static_cast<int>(NozzleLabelMode::Long));
    check_one_label_visible(container, 0, static_cast<NozzleLabelMode>(mode));

    add_second_extruder(state());
    REQUIRE(lv_obj_get_child_count(container) == 3);

    // The freshly created row shows the same rung as its sibling. A colspan=2
    // reading implementation leaves the new row's long label visible here.
    CHECK(label_mode_subject_value() == mode);
    check_one_label_visible(container, 1, static_cast<NozzleLabelMode>(mode));
    CHECK(lv_obj_is_hidden(nth_row_label(container, 1, "tool_label_long")));

    // One column at this width, so rows stack DOWNWARD: the second row's Y is
    // past the first's. A container whose bound style never activated a layout
    // leaves every row at y=0, piled onto the first.
    CHECK(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_FLEX);
    lv_obj_update_layout(container);
    const int32_t y0 = lv_obj_get_y(lv_obj_get_child(container, 0));
    const int32_t y1 = lv_obj_get_y(lv_obj_get_child(container, 1));
    INFO("rows at y " << y0 << " and " << y1);
    CHECK(y1 > y0);

    // The bed row follows the same mode subject: its label hides for the icon
    // and number rungs (the radiator glyph already identifies it) and returns
    // for the text rungs.
    lv_obj_t* bed_row = lv_obj_get_child(container, 2);
    lv_obj_t* bed_label = lv_obj_find_by_name(bed_row, "bed_label");
    lv_obj_t* bed_target = lv_obj_find_by_name(bed_row, "bed_target_label");
    REQUIRE(bed_label != nullptr);
    REQUIRE(bed_target != nullptr);
    lv_subject_t* mode_subject = lv_xml_get_subject(nullptr, "nozzle_temps_row_label_mode");
    REQUIRE(mode_subject != nullptr);
    lv_subject_set_int(mode_subject, 0);
    CHECK(lv_obj_is_hidden(bed_label));
    CHECK(lv_obj_is_hidden(bed_target));
    lv_subject_set_int(mode_subject, 1);
    CHECK(lv_obj_is_hidden(bed_label));
    CHECK(lv_obj_is_hidden(bed_target));
    lv_subject_set_int(mode_subject, 2);
    CHECK_FALSE(lv_obj_is_hidden(bed_label));
    CHECK_FALSE(lv_obj_is_hidden(bed_target));
    lv_subject_set_int(mode_subject, 3);
    CHECK_FALSE(lv_obj_is_hidden(bed_label));
    CHECK_FALSE(lv_obj_is_hidden(bed_target));
}

/**
 * decide_nozzle_layout()'s columns == 2 branch requires row_count >= 2, which
 * the real `--test` mock printer can never supply — it only ever exposes one
 * extruder. This test proves the branch is still reachable through the widget
 * itself (as opposed to only through decide_nozzle_layout()'s own pure-function
 * tests) by driving ToolState to two extruders the same way the tests above
 * do, then resizing generously enough for two short-label columns to fit.
 */
TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: two extruders reach the two-column layout through the widget",
                 "[widget_size][nozzle_temps]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);

    add_second_extruder(state());
    REQUIRE(lv_obj_get_child_count(container) == 3);

    // Wide enough that even two short-label columns plus the inter-row gap
    // fit (nozzle_layout.h: avail_px >= 2*short_row_px + gap_px).
    h.resize(1, 1, 600, 300);

    lv_subject_t* columns = lv_xml_get_subject(nullptr, "nozzle_temps_row_columns");
    REQUIRE(columns != nullptr);
    REQUIRE(lv_subject_get_int(columns) == 2);
    // The layout must be ACTIVE, not just the flow style value: a style
    // carrying flex_flow without layout="flex" leaves the container with no
    // layout, every row piles onto the first, and get_style_flex_flow still
    // reports the flow. Two-column rows sit side by side, so the second row's
    // X is past the first's.
    CHECK(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_FLEX);
    CHECK(lv_obj_get_style_flex_flow(container, LV_PART_MAIN) == LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_update_layout(container);
    const int32_t x0 = lv_obj_get_x(lv_obj_get_child(container, 0));
    const int32_t x1 = lv_obj_get_x(lv_obj_get_child(container, 1));
    INFO("rows at x " << x0 << " and " << x1);
    CHECK(x1 > x0);
}

/**
 * A two-column layout halves every row's width, and the width is a bound
 * style reading the same columns subject: a row created at any point joins
 * the layout its siblings already have. A row that kept a template default
 * of 100% would span the container and overlap its neighbour
 * (prestonbrown/helixscreen#1490).
 */
TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: a row built by a late rebuild joins the two-column layout",
                 "[widget_size][nozzle_temps][1490]") {
    configure_one_extruder(state());
    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);

    // Two extruders BEFORE the size pass, so the layout really is two-column
    // when the late rebuild lands.
    add_second_extruder(state());
    REQUIRE(lv_obj_get_child_count(container) == 3); // 2 extruders + bed

    h.resize(1, 1, 600, 300);
    REQUIRE(lv_obj_get_style_layout(container, LV_PART_MAIN) == LV_LAYOUT_FLEX);
    REQUIRE(lv_obj_get_style_flex_flow(container, LV_PART_MAIN) == LV_FLEX_FLOW_ROW_WRAP);
    const int32_t half = lv_obj_get_style_width(lv_obj_get_child(container, 0), LV_PART_MAIN);
    REQUIRE(half == lv_pct(48)); // sanity: the two-column width really was applied

    // Late tool discovery. No second on_size_changed() follows, exactly as on a
    // real screen.
    add_third_extruder(state());
    REQUIRE(lv_obj_get_child_count(container) == 4); // 3 extruders + bed

    // Every row, including the one that did not exist when the size arrived,
    // must carry the two-column width. A row that kept a template default of
    // 100% would overlap its neighbour.
    for (int i = 0; i < 4; i++) {
        INFO("row " << i << " width " << nth_row_width(container, i) << " want " << half);
        CHECK(nth_row_width(container, i) == half);
    }
    CHECK(lv_obj_get_style_flex_flow(container, LV_PART_MAIN) == LV_FLEX_FLOW_ROW_WRAP);
}

TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: setting a target re-decides the ladder — the verdict is not frozen "
                 "at the values the tile was sized under",
                 "[widget_size][nozzle_temps][1613]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);

    // Sized while idle: the nozzle-name spelling fits the 137px column at
    // the normal font.
    h.resize(1, 1, 147, 300);
    REQUIRE(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));

    // A print sets an extruder target: the row's value grows by its target
    // half, the spelling no longer fits, and the ladder re-decides to the
    // number rung. Without the re-decide the tile keeps drawing the wide
    // value in the rung chosen for the narrow one.
    state().update_from_status(nlohmann::json{{"extruder", {{"target", 210.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Number));

    // The print ends and the target clears: the value narrows again and the
    // ladder re-decides back. The transition fires both ways.
    state().update_from_status(nlohmann::json{{"extruder", {{"target", 0.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));

    // The bed row's value is part of the same budget, and its observer
    // carries the same duty: with the extruder idle, a wide bed target alone
    // pushes the spelling out.
    h.resize(1, 1, 160, 300);
    REQUIRE(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));
    state().update_from_status(nlohmann::json{{"heater_bed", {{"target", 200.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Number));
}

TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: tapping a row opens the graph on that row's tool",
                 "[nozzle_temps][temp_graph_overlay]") {
    // The tap pushes the real global overlay: seed the navigation panels the
    // way the app does, and tear the overlay down before this screen goes.
    helix::ui::destroy_static_panels();
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels)
        p = lv_obj_create(test_screen());
    NavigationManager::instance().set_panels(panels.data());

    configure_one_extruder(state());
    {
        PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
        lv_obj_t* container = h.child("nozzle_temps_container");
        REQUIRE(container != nullptr);
        add_second_extruder(state());
        REQUIRE(lv_obj_get_child_count(container) == 3); // 2 extruder rows + bed row
        ToolState::instance().update_from_status({{"toolchanger", {{"tool_number", 0}}}});
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ToolState::instance().active_tool_index() == 0); // T0 (extruder) mounted

        // The row's tool becomes the shared target the graph's card shows.
        auto& target = helix::ui::TargetTool::instance();
        target.attach(state());
        lv_obj_send_event(lv_obj_get_child(container, 1), LV_EVENT_CLICKED, nullptr);
        CHECK(target.tool() == 1);

        lv_obj_send_event(lv_obj_get_child(container, 0), LV_EVENT_CLICKED, nullptr);
        CHECK(target.tool() == 0);
        CHECK(target.mounted());
    }
    helix::ui::UpdateQueue::instance().drain();
    NavigationManager::instance().shutdown();
    helix::ui::destroy_static_panels();
}

// --- The value itself: what a row shows for a reading, and in which color. A row's
// labels bind subjects NozzleTempsWidget publishes (<inst>_row_<i>_*, and
// <inst>_bed_* for the bed); no C++ writes a label.

TEST_CASE_METHOD(
    NozzleTempsFixture,
    "nozzle_temps: a row shows the reading and the target, or off, in the heater's color",
    "[nozzle_temps][heater_value]") {
    CelsiusUnit celsius;
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);

    lv_obj_t* temp_label = nth_row_label(container, 0, "temp_label");
    lv_obj_t* target_label = nth_row_label(container, 0, "target_label");
    for (const ValueLook& look : kHeaterLooks)
        check_value(state(), "extruder", temp_label, target_label, look);
}

TEST_CASE_METHOD(
    NozzleTempsFixture,
    "nozzle_temps: the bed row shows its value, and its radiator takes the reading's color",
    "[nozzle_temps][heater_value]") {
    CelsiusUnit celsius;
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);

    lv_obj_t* bed_temp = bed_part(container, "bed_temp_label");
    lv_obj_t* bed_target = bed_part(container, "bed_target_label");
    lv_obj_t* bed_icon = bed_part(container, "bed_icon");
    for (const ValueLook& look : kHeaterLooks) {
        check_value(state(), "heater_bed", bed_temp, bed_target, look);
        // One subject colors the radiator and the reading beside it.
        CHECK(lv_color_eq(text_color_of(bed_icon), text_color_of(bed_temp)));
    }
}

TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: a new temperature unit re-formats every row from its last readings",
                 "[nozzle_temps][heater_value]") {
    CelsiusUnit celsius;
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);
    report(state(), "extruder", 100.0, 220.0);
    report(state(), "heater_bed", 60.0, 0.0);
    lv_obj_t* temp_label = nth_row_label(container, 0, "temp_label");
    lv_obj_t* target_label = nth_row_label(container, 0, "target_label");
    lv_obj_t* bed_temp = bed_part(container, "bed_temp_label");
    REQUIRE(text_of(temp_label) == "100°");
    REQUIRE(text_of(target_label) == "/ 220°");
    REQUIRE(text_of(bed_temp) == "60.0°");

    // The readings did not move; only the unit they print in did.
    helix::units::set_display_temp_unit(helix::units::TempUnit::Fahrenheit);
    helix::units::publish_temp_unit();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(text_of(temp_label) == "212°");
    CHECK(text_of(target_label) == "/ 428°");
    CHECK(text_of(bed_temp) == "140°");
}

TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: a watched screen holds the bed reading through jitter",
                 "[nozzle_temps][heater_value][remote_viewer]") {
    CelsiusUnit celsius;
    configure_one_extruder(state());
    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);
    lv_obj_t* bed_temp = bed_part(container, "bed_temp_label");
    struct Unwatch {
        ~Unwatch() {
            helix::RemoteScreenSettingsManager::instance().set_viewer_watching(false);
        }
    } unwatch;

    report(state(), "heater_bed", 60.0, 60.0);
    report(state(), "heater_bed", 60.2, 60.0);
    REQUIRE(text_of(bed_temp) == "60.2°"); // nobody watching: as it is

    helix::RemoteScreenSettingsManager::instance().set_viewer_watching(true);
    report(state(), "heater_bed", 60.2, 60.0); // the first frame the viewer sees
    report(state(), "heater_bed", 60.0, 60.0);
    CHECK(text_of(bed_temp) == "60.2°");
    report(state(), "heater_bed", 60.7, 60.0);
    CHECK(text_of(bed_temp) == "60.7°");
    report(state(), "heater_bed", 60.5, 60.0); // inside the hold
    REQUIRE(text_of(bed_temp) == "60.7°");

    // The viewer leaves with no new reading: the row shows the reading at once.
    helix::RemoteScreenSettingsManager::instance().set_viewer_watching(false);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(text_of(bed_temp) == "60.5°");
}

// --- The display-sleep hold (prestonbrown/helixscreen#2037). A row's reading
// observers are widget observers, so lv_subject_hold_obj_observers() skips them
// with its XML bindings and the release brings them onto the latest reading.

TEST_CASE_METHOD(
    NozzleTempsFixture,
    "nozzle_temps: while the display sleeps a row's bindings wait, then release onto the "
    "latest reading",
    "[nozzle_temps][observer_hold][sleep]") {
    CelsiusUnit celsius;
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    lv_obj_t* container = h.child("nozzle_temps_container");
    REQUIRE(container != nullptr);

    lv_obj_t* temp_label = nth_row_label(container, 0, "temp_label");
    lv_obj_t* target_label = nth_row_label(container, 0, "target_label");
    lv_obj_t* bed_temp = bed_part(container, "bed_temp_label");
    lv_obj_t* bed_icon = bed_part(container, "bed_icon");
    report(state(), "extruder", 45.3, 220.0);
    const std::string bed_text_before = text_of(bed_temp);
    REQUIRE(text_of(temp_label) == "45.3°");
    REQUIRE(text_of(target_label) == "/ 220°");

    {
        HoldScope hold;
        for (double reading : {100.0, 150.0, 222.9})
            report(state(), "extruder", reading, 220.0);
        report(state(), "extruder", 230.0, 0.0);
        report(state(), "heater_bed", 60.0, 60.0);

        // Neither the text nor the color moved: no label was written while held.
        CHECK(text_of(temp_label) == "45.3°");
        CHECK(text_of(target_label) == "/ 220°");
        CHECK(lv_color_eq(text_color_of(temp_label), theme_tone("danger")));
        CHECK(text_of(bed_temp) == bed_text_before);
        CHECK(lv_color_eq(text_color_of(bed_icon), theme_tone("text_muted")));
    }

    // Released: every binding catches up, onto the latest reading.
    CHECK(text_of(temp_label) == "230°");
    CHECK(text_of(target_label) == "off");
    CHECK(lv_color_eq(text_color_of(temp_label), theme_tone("text_muted")));
    CHECK(text_of(bed_temp) == "60.0°");
    CHECK(text_of(bed_part(container, "bed_target_label")) == "/ 60.0°");
    CHECK(lv_color_eq(text_color_of(bed_icon), theme_tone("success")));

    // And the row is live again.
    report(state(), "extruder", 45.3, 220.0);
    CHECK(text_of(temp_label) == "45.3°");
    CHECK(lv_color_eq(text_color_of(temp_label), theme_tone("danger")));
}

TEST_CASE_METHOD(
    NozzleTempsFixture,
    "nozzle_temps: a target set while the display sleeps re-decides the ladder on release",
    "[nozzle_temps][observer_hold][sleep]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    REQUIRE(h.child("nozzle_temps_container") != nullptr);

    // Sized while idle: the nozzle-name spelling fits the column.
    h.resize(1, 1, 147, 300);
    REQUIRE(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));

    {
        HoldScope hold;
        report(state(), "extruder", 210.0, 210.0);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));
    }

    // The value grew by its target half, and the released reading re-decides.
    helix::ui::UpdateQueue::instance().drain();
    CHECK(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Number));
}

// A reading that arrives while awake reaches its row synchronously, as it does
// inside the queue callback that applies a status frame.

TEST_CASE_METHOD(NozzleTempsFixture,
                 "nozzle_temps: a target set while awake re-decides the ladder in the same step",
                 "[widget_size][nozzle_temps]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps", state());
    REQUIRE(h.child("nozzle_temps_container") != nullptr);

    // Sized while idle: the nozzle-name spelling fits the column.
    h.resize(1, 1, 147, 300);
    REQUIRE(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Long));

    // The re-decide rides the step the reading lands in. One queued for a later
    // pass lets a frame draw the wide value in the rung chosen for the narrow.
    lv_subject_t* target = state().temperature_state().get_extruder_target_subject("extruder");
    REQUIRE(target != nullptr);
    lv_subject_set_int(target, 2100);
    CHECK(label_mode_subject_value() == static_cast<int>(NozzleLabelMode::Number));
}

TEST_CASE_METHOD(NozzleTempsFixture, "nozzle_temps: two copies each lay out for their own box",
                 "[widget_size][nozzle_temps][multi_instance]") {
    configure_one_extruder(state());
    add_second_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> wide(test_screen(), "nozzle_temps", state());
    PanelWidgetHarness<NozzleTempsWidget> narrow(test_screen(), "nozzle_temps:2", state());
    lv_obj_t* wide_rows = wide.child("nozzle_temps_container");
    lv_obj_t* narrow_rows = narrow.child("nozzle_temps_container");
    REQUIRE(lv_obj_get_child_count(wide_rows) == 3);
    REQUIRE(lv_obj_get_child_count(narrow_rows) == 3);

    wide.resize(1, 1, 600, 300);
    narrow.resize(1, 1, 147, 300);

    auto subject_int = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };
    CHECK(subject_int("nozzle_temps_row_columns") == 2);
    CHECK(subject_int("nozzle_temps_2_row_columns") == 1);
    // Each copy's rows bind their own copy's verdict.
    CHECK(nth_row_width(wide_rows, 0) == lv_pct(48));
    CHECK(nth_row_width(narrow_rows, 0) == lv_pct(100));

    // Each copy's rows show values off their own subjects.
    lv_subject_t* target = state().temperature_state().get_extruder_target_subject("extruder1");
    REQUIRE(target != nullptr);
    lv_subject_set_int(target, 2100);
    auto target_text = [](lv_obj_t* rows) {
        return std::string(lv_label_get_text(nth_row_label(rows, 1, "target_label")));
    };
    CHECK(target_text(wide_rows) == target_text(narrow_rows));
    CHECK(target_text(narrow_rows).find("210") != std::string::npos);
}

TEST_CASE_METHOD(NozzleTempsFixture, "nozzle_temps: a second copy's bed row reads its own copy",
                 "[widget_size][nozzle_temps][multi_instance]") {
    configure_one_extruder(state());

    PanelWidgetHarness<NozzleTempsWidget> h(test_screen(), "nozzle_temps:2", state());
    state().update_from_status(nlohmann::json{{"heater_bed", {{"temperature", 61.0}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    lv_obj_t* bed_temp = h.child("bed_temp_label");
    REQUIRE(bed_temp != nullptr);
    CHECK(std::string(lv_label_get_text(bed_temp)).find("61") != std::string::npos);
}
