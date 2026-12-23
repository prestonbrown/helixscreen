// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_panel_bindings.cpp
 * @brief Tests for XML component subject-to-UI bindings
 *
 * These tests verify that LVGL subjects correctly update UI widgets through
 * declarative XML bindings.
 *
 * Test Categories:
 * - [ui][home_panel] - Home panel bindings
 * - [ui][controls_panel] - Controls panel bindings
 * - [ui][print_status_panel] - Print status panel bindings
 * - [ui][temp_display] - temp_display widget bindings (nozzle + bed subjects)
 * - [bind_text] - Text binding tests
 * - [bind_value] - Value binding tests (bars, sliders)
 * - [bind_flag] - Flag binding tests (visibility)
 * - [bind_style] - Style binding tests (colors, appearance)
 *
 * The XMLTestFixture provides:
 * - LVGL display with fonts and theme initialized
 * - Custom widgets registered (icon, text_*, ui_card, temp_display)
 * - PrinterState subjects registered for XML bindings
 */

#include "ui_panel_controls.h"
#include "ui_panel_print_status.h"
#include "ui_temp_display.h"

#include "../test_fixtures.h"
#include "../ui_test_utils.h"
#include "printer_composite_visibility_state.h"
#include "printer_state.h"
#include "temperature_service.h"
#include "theme_manager.h"
#include "timelapse_recorder.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
// Helper to set values on the XML-registered subject (what temp_display actually reads)
// This is critical for test isolation - other tests may have registered their own
// subjects with the same names, so we must use lv_xml_get_subject to get the
// subject that's ACTUALLY in the registry, not state().get_*_subject().
static void set_xml_subject(const char* name, int value) {
    lv_subject_t* subject = lv_xml_get_subject(NULL, name);
    REQUIRE(subject != nullptr); // Fail fast if subject not registered
    lv_subject_set_int(subject, value);
}

// String counterpart of set_xml_subject, for bind_text targets.
static void set_xml_subject_str(const char* name, const char* value) {
    lv_subject_t* subject = lv_xml_get_subject(NULL, name);
    REQUIRE(subject != nullptr);
    lv_subject_set_string(subject, value);
}

// Look up a named descendant, failing the test with the name if it is absent.
// Panel XML is edited far more often than these tests, so a rename must report
// WHICH widget vanished rather than a bare nullptr deref.
static lv_obj_t* require_named(lv_obj_t* root, const char* name) {
    REQUIRE(root != nullptr);
    lv_obj_t* found = lv_obj_find_by_name(root, name);
    INFO("looking for widget named '" << name << "'");
    REQUIRE(found != nullptr);
    return found;
}

// Visibility bindings are where a silent inversion lives: bind_flag_if_eq with
// the wrong ref_value hides the card that should show, and every other gate is
// happy because both the subject and the flag exist. Drive the subject across
// the boundary and read the resolved flag.
static bool is_hidden(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    return lv_obj_is_hidden(obj);
}

static std::string label_text_of(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    const char* t = lv_label_get_text(obj);
    return t ? std::string(t) : std::string();
}

// Panels own most of the subjects their XML binds to - controls_pos_*,
// controls_*_status and *_homed belong to ControlsPanel; nozzle_status /
// bed_status belong to TemperatureService - so XMLTestFixture does not register
// them. Build the real owner and let it publish: binding against subjects the
// test invented would prove only that lv_xml resolves a name, not that the
// owner and its XML agree on one.
//
// Both ctors are trivial (no setup(), no XML). deinit_subjects() on the way out
// keeps the global XML subject registry from carrying dangling pointers into the
// next test.
template <typename Owner> class SubjectOwner {
  public:
    explicit SubjectOwner(PrinterState& st) : owner_(st, nullptr) {
        owner_.init_subjects();
    }
    ~SubjectOwner() {
        owner_.deinit_subjects();
    }
    SubjectOwner(const SubjectOwner&) = delete;
    SubjectOwner& operator=(const SubjectOwner&) = delete;

  private:
    Owner owner_;
};

using ControlsPanelSubjects = SubjectOwner<ControlsPanel>;
using TemperatureSubjects = SubjectOwner<TemperatureService>;
using PrintStatusSubjects = SubjectOwner<PrintStatusPanel>;

// controls_panel binds every homing button's background through two bind_style
// rules (see the <consts> block at the top of controls_panel.xml):
//   home_btn_homed   -> bg_color #success
//   home_btn_unhomed -> bg_color #text @ opa 50
// Driving the subject and reading the resolved background is what proves the
// binding is live; asserting on the style NAME would only re-read the XML.
static void check_homing_button_tracks_subject(lv_obj_t* panel, const char* button_name,
                                               const char* subject_name) {
    lv_obj_t* btn = require_named(panel, button_name);

    set_xml_subject(subject_name, 1);
    lv_color_t homed = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);
    CHECK(lv_color_to_u32(homed) == lv_color_to_u32(theme_manager_get_color("success")));

    set_xml_subject(subject_name, 0);
    lv_color_t unhomed = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);
    CHECK(lv_color_to_u32(unhomed) == lv_color_to_u32(theme_manager_get_color("text")));
    CHECK(lv_color_to_u32(unhomed) != lv_color_to_u32(homed));
}

// Temperature panel bindings (nozzle + bed)
//
// lv_timer_handler() hangs when async subject updates are scheduled, so tests
// that use XMLTestFixture cannot call process_lvgl().

TEST_CASE_METHOD(XMLTestFixture, "temp_display: follows its current and target subjects",
                 "[ui][temp_display][bind_current][bind_target][reactive][heater_off]") {
    const struct {
        const char* current_subject;
        const char* target_subject;
        int current_deci;
        int target_deci;
        int current;
        int target;
    } rows[] = {
        {"extruder_temp", "extruder_target", 2000, 2100, 200, 210},
        {"extruder_temp", "extruder_target", 1800, 2200, 180, 220},
        {"extruder_temp", "extruder_target", 250, 0, 25, 0}, // heater off
        {"bed_temp", "bed_target", 600, 700, 60, 70},
    };
    lv_obj_t* temp = nullptr;
    const char* bound = "";
    for (const auto& row : rows) {
        CAPTURE(row.current_subject, row.current_deci, row.target_deci);
        set_xml_subject(row.current_subject, row.current_deci);
        set_xml_subject(row.target_subject, row.target_deci);
        // One widget per heater, built with the subjects already set.
        if (std::string(bound) != row.current_subject) {
            bound = row.current_subject;
            const char* attrs[] = {"bind_current", row.current_subject,
                                   "bind_target",  row.target_subject,
                                   "show_target",  "true",
                                   nullptr};
            temp = create_component("temp_display", attrs);
            REQUIRE(temp != nullptr);
            REQUIRE(ui_temp_display_is_valid(temp));
        }
        CHECK(ui_temp_display_get_current(temp) == row.current);
        CHECK(ui_temp_display_get_target(temp) == row.target);
        // Children: reading, separator, target, unit. A heater that is off draws a dash.
        CHECK(label_text_of(lv_obj_get_child(temp, 2)) ==
              (row.target == 0 ? "\xE2\x80\x94" : std::to_string(row.target)));
    }
}

// Home panel bindings

TEST_CASE_METHOD(XMLTestFixture,
                 "panel_widget_printer_image: disconnected_overlay tracks connection",
                 "[ui][home_panel][bind_flag][.xml_required]") {
    // ref_value=2 is "connected"; anything else must surface the prohibited icon.
    // An inverted ref_value here hides the only indication the printer is gone.
    REQUIRE(register_component("components/panel_widget_printer_image"));
    set_xml_subject("printer_connection_state", 2);
    lv_obj_t* w = create_component("panel_widget_printer_image");
    lv_obj_t* overlay = require_named(w, "disconnected_overlay");
    CHECK(is_hidden(overlay));

    set_xml_subject("printer_connection_state", 0);
    CHECK_FALSE(is_hidden(overlay));

    set_xml_subject("printer_connection_state", 2);
    CHECK(is_hidden(overlay));
}

// Controls panel bindings

TEST_CASE_METHOD(XMLTestFixture, "controls_panel: position and homing follow their subjects",
                 "[ui][controls_panel][bind_text][bind_style][.xml_required]") {
    ControlsPanelSubjects owner(state());
    REQUIRE(register_component("controls_panel"));
    const struct {
        const char* subject;
        const char* label;
    } positions[] = {
        {"controls_pos_x", "pos_x"}, {"controls_pos_y", "pos_y"}, {"controls_pos_z", "pos_z"}};
    for (const auto& row : positions) {
        set_xml_subject_str(row.subject, "12.34");
    }
    lv_obj_t* panel = create_component("controls_panel");
    for (const auto& row : positions) {
        CAPTURE(row.label);
        CHECK(label_text_of(require_named(panel, row.label)) == "12.34");
        // The label follows a later publish, not only what it was built with.
        set_xml_subject_str(row.subject, "-5.00");
        CHECK(label_text_of(require_named(panel, row.label)) == "-5.00");
    }

    const struct {
        const char* button;
        const char* subject;
    } homing[] = {{"btn_home_x", "x_homed"},
                  {"btn_home_y", "y_homed"},
                  {"btn_home_z", "z_homed"},
                  {"btn_home_all", "all_homed"}};
    for (const auto& row : homing) {
        CAPTURE(row.button);
        check_homing_button_tracks_subject(panel, row.button, row.subject);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "controls_panel: part_fan_slider binding updates slider value",
                 "[ui][controls_panel][bind_value][.xml_required]") {
    ControlsPanelSubjects owner(state());
    REQUIRE(register_component("controls_panel"));
    set_xml_subject("controls_fan_pct", 40);
    lv_obj_t* panel = create_component("controls_panel");
    lv_obj_t* slider = require_named(panel, "part_fan_slider");
    CHECK(lv_slider_get_value(slider) == 40);

    set_xml_subject("controls_fan_pct", 100);
    CHECK(lv_slider_get_value(slider) == 100);

    set_xml_subject("controls_fan_pct", 0);
    CHECK(lv_slider_get_value(slider) == 0);
}

// Print status panel bindings (.xml_required: need ui_xml/ on the relative path)

TEST_CASE_METHOD(XMLTestFixture,
                 "print_status_strip: the pre-print line replaces the print line while preparing",
                 "[ui][print_status_panel][bind_flag][.xml_required]") {
    PrintStatusSubjects owner(state());
    REQUIRE(register_component("components/print_status_strip"));
    set_xml_subject("preparing_visible", 0);
    lv_obj_t* strip = create_component("print_status_strip");
    lv_obj_t* prepare = require_named(strip, "ps_strip_prepare_line");
    lv_obj_t* printing = require_named(strip, "ps_strip_print_line");
    CHECK(is_hidden(prepare));
    CHECK_FALSE(is_hidden(printing));

    set_xml_subject("preparing_visible", 1);
    CHECK_FALSE(is_hidden(prepare));
    CHECK(is_hidden(printing));
}

TEST_CASE_METHOD(XMLTestFixture,
                 "print_status_strip: the progress bar gives way to the estimate while preparing",
                 "[ui][print_status_panel][bind_flag][.xml_required]") {
    // Pre-print progress is an estimate that can stall through a long phase,
    // so it has its own bar; the two never show together.
    PrintStatusSubjects owner(state());
    REQUIRE(register_component("components/print_status_strip"));
    set_xml_subject("preparing_visible", 0);
    lv_obj_t* strip = create_component("print_status_strip");
    lv_obj_t* progress = require_named(strip, "print_progress");
    lv_obj_t* estimate = require_named(strip, "preparing_progress_bar");
    CHECK_FALSE(is_hidden(progress));
    CHECK(is_hidden(estimate));

    set_xml_subject("preparing_visible", 1);
    CHECK(is_hidden(progress));
    CHECK_FALSE(is_hidden(estimate));
}

TEST_CASE_METHOD(XMLTestFixture,
                 "print_status_preview_card: print_complete_overlay tracks show_complete_overlay",
                 "[ui][print_status_panel][bind_flag][.xml_required]") {
    // The overlay is authored hidden="true" and revealed by the binding, so an
    // inverted ref_value leaves a finished print with no completion feedback at
    // all - and nothing logs.
    PrintStatusSubjects owner(state());
    REQUIRE(register_component("components/print_status_preview_card"));
    set_xml_subject("show_complete_overlay", 0);
    lv_obj_t* card = create_component("print_status_preview_card");
    lv_obj_t* overlay = require_named(card, "print_complete_overlay");
    CHECK(is_hidden(overlay));

    set_xml_subject("show_complete_overlay", 1);
    CHECK_FALSE(is_hidden(overlay));
}

// There are no nozzle_temp_panel / bed_temp_panel cases here: those panels do not
// exist, and TempGraphOverlay is the single temperature overlay. Per-heater binding
// coverage lives in the temp_display cases above and in
// test_chamber_panel_diagnostics.cpp (temp_graph_overlay).

TEST_CASE_METHOD(XMLTestFixture,
                 "print_status_more_menu: the timelapse entry needs a change to reach the print",
                 "[ui][print_status_panel][bind_flag][.xml_required]") {
    // A recorder that ignores a change until the next print must not offer a
    // mid-print switch; an inverted ref_value here offers an action that cannot work.
    PrintStatusSubjects owner(state());
    REQUIRE(register_component("print_status_more_menu"));
    set_xml_subject("timelapse_mid_print", 0);
    lv_obj_t* menu = create_component("print_status_more_menu");
    lv_obj_t* btn = require_named(menu, "btn_more_timelapse");
    CHECK(is_hidden(btn));
    set_xml_subject("timelapse_mid_print", 1);
    CHECK_FALSE(is_hidden(btn));

    // The settings row wants anything that records; the install row wants nothing that does.
    REQUIRE(register_component("settings_printing_overlay"));
    REQUIRE(register_component("advanced_panel"));
    set_xml_subject("timelapse_recorder", static_cast<int>(timelapse::RecorderKind::Firmware));
    lv_obj_t* settings = require_named(create_component("settings_printing_overlay"),
                                       "container_timelapse_settings");
    lv_obj_t* install =
        lv_obj_get_parent(require_named(create_component("advanced_panel"), "row_timelapse_setup"));
    CHECK_FALSE(is_hidden(settings));
    CHECK(is_hidden(install));
    set_xml_subject("timelapse_recorder", static_cast<int>(timelapse::RecorderKind::Plugin));
    CHECK_FALSE(is_hidden(settings));
    CHECK(is_hidden(install));
    set_xml_subject("timelapse_recorder", static_cast<int>(timelapse::RecorderKind::None));
    CHECK(is_hidden(settings));
    CHECK_FALSE(is_hidden(install));
}

TEST_CASE_METHOD(
    XMLTestFixture,
    "timelapse_settings_overlay: capture settings show only for a recorder that has them",
    "[ui][timelapse][bind_flag][.xml_required]") {
    PrintStatusSubjects owner(state());
    REQUIRE(register_component("timelapse_settings_overlay"));
    set_xml_subject("timelapse_capture_settings", 0);
    lv_obj_t* overlay = create_component("timelapse_settings_overlay");
    lv_obj_t* enable = require_named(overlay, "row_timelapse_enable");
    lv_obj_t* mode = require_named(overlay, "row_timelapse_mode");
    lv_obj_t* framerate = require_named(overlay, "row_timelapse_framerate");
    lv_obj_t* autorender = require_named(overlay, "row_timelapse_autorender");
    CHECK_FALSE(is_hidden(enable));
    CHECK(is_hidden(mode));
    CHECK(is_hidden(framerate));
    CHECK(is_hidden(autorender));

    set_xml_subject("timelapse_capture_settings", 1);
    CHECK_FALSE(is_hidden(enable));
    CHECK_FALSE(is_hidden(mode));
    CHECK_FALSE(is_hidden(framerate));
    CHECK_FALSE(is_hidden(autorender));
}
