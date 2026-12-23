// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_nav_manager.h"
#include "ui_settings_hardware.h"
#include "ui_settings_machine_limits.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/keypad_reset_key.h"
#include "../test_helpers/widget_in_tree.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "calibration_types.h"
#include "capability_overrides.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "hardware_validator.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "led/led_controller.h"
#include "lvgl/lvgl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_hardware_validation_state.h"
#include "printer_state.h"
#include "setting_group.h"
#include "test_fixtures.h"
#include "theme_manager.h"

#include <array>
#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Recursively find the first lv_label descendant whose text equals `text`.
// Type-guards the get_text() call so non-label nodes don't emit warnings.
static lv_obj_t* find_label_with_text(lv_obj_t* obj, const std::string& text) {
    if (lv_obj_check_type(obj, &lv_label_class) && UITest::get_text(obj) == text)
        return obj;
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* found = find_label_with_text(lv_obj_get_child(obj, i), text);
        if (found)
            return found;
    }
    return nullptr;
}

// Fixture that registers the setting_group widget (mirrors SplitButtonXmlFixture).
class SettingGroupFixture : public XMLTestFixture {
  public:
    SettingGroupFixture() : XMLTestFixture() {
        setting_group_register();
    }
};

TEST_CASE_METHOD(SettingGroupFixture,
                 "setting_group: clips its corners only while a focus ring reaches one",
                 "[setting_group]") {
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_group", nullptr));
    REQUIRE(group != nullptr);
    REQUIRE(lv_obj_get_style_radius(group, LV_PART_MAIN) > 0);
    auto make_row = [](lv_obj_t* parent) {
        lv_obj_t* row = lv_button_create(parent);
        lv_obj_set_size(row, LV_PCT(100), 40);
        return row;
    };
    lv_obj_t* first = make_row(group);
    lv_obj_t* middle = make_row(group);
    lv_obj_t* wrapper = lv_obj_create(group);
    lv_obj_set_size(wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(wrapper, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(wrapper, 0, LV_PART_MAIN);
    lv_obj_t* last_nested = make_row(wrapper);
    lv_obj_update_layout(test_screen());

    auto clips = [group] { return lv_obj_get_style_clip_corner(group, LV_PART_MAIN); };

    lv_obj_add_state(first, LV_STATE_FOCUSED);
    REQUIRE(clips());
    // Focus moving onto a middle row drops the clip.
    lv_obj_add_state(middle, LV_STATE_FOCUSED);
    lv_obj_remove_state(first, LV_STATE_FOCUSED);
    REQUIRE_FALSE(clips());
    // The focused middle row becomes the last one.
    lv_obj_set_hidden(wrapper, true);
    lv_obj_update_layout(test_screen());
    REQUIRE(clips());
    lv_obj_remove_state(middle, LV_STATE_FOCUSED);
    lv_obj_set_hidden(wrapper, false);
    lv_obj_update_layout(test_screen());

    lv_obj_add_state(last_nested, LV_STATE_FOCUSED);
    REQUIRE(clips());
    lv_obj_remove_state(last_nested, LV_STATE_FOCUSED);

    lv_obj_t* late = make_row(group);
    lv_obj_update_layout(test_screen());
    lv_obj_add_state(late, LV_STATE_FOCUSED);
    REQUIRE(clips());
}

TEST_CASE_METHOD(SettingGroupFixture, "setting_group: divider count skips hidden children",
                 "[setting_group]") {
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_group", nullptr));
    REQUIRE(group != nullptr);

    // Three visible children -> two dividers (one above each after the first).
    lv_obj_t* a = lv_obj_create(group);
    lv_obj_t* b = lv_obj_create(group);
    lv_obj_t* c = lv_obj_create(group);
    (void)a;
    (void)c;
    process_lvgl(50);
    REQUIRE(setting_group_divider_count(group) == 2);

    // Hide the middle child -> one divider.
    lv_obj_set_hidden(b, true);
    process_lvgl(50);
    REQUIRE(setting_group_divider_count(group) == 1);

    // Hide all but one -> zero dividers.
    lv_obj_set_hidden(c, true);
    process_lvgl(50);
    REQUIRE(setting_group_divider_count(group) == 0);
}

// A section whose every row is hidden hides its header too, and shows it again
// the moment any row returns (Advanced's sections gate rows on capabilities).
TEST_CASE_METHOD(SettingGroupFixture, "setting_group: header follows whether any row shows",
                 "[setting_group]") {
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_group", nullptr));
    REQUIRE(group != nullptr);
    lv_obj_t* header = lv_obj_create(group);
    lv_obj_set_name(header, "setting_group_header");
    lv_obj_set_height(header, 30);
    lv_obj_t* row_a = lv_obj_create(group);
    lv_obj_set_height(row_a, 40);
    lv_obj_t* row_b = lv_obj_create(group);
    lv_obj_set_height(row_b, 40);
    lv_obj_update_layout(test_screen());
    CHECK_FALSE(lv_obj_is_hidden(header));

    SECTION("one row still showing keeps the header") {
        lv_obj_set_hidden(row_a, true);
        lv_obj_update_layout(test_screen());
        CHECK_FALSE(lv_obj_is_hidden(header));
        CHECK_FALSE(lv_obj_has_state(group, LV_STATE_USER_1));
    }

    SECTION("every row hidden hides the header and collapses the card") {
        lv_obj_set_hidden(row_a, true);
        lv_obj_set_hidden(row_b, true);
        lv_obj_update_layout(test_screen());
        CHECK(lv_obj_is_hidden(header));
        CHECK(lv_obj_has_state(group, LV_STATE_USER_1));
        CHECK(lv_obj_get_style_margin_bottom(group, LV_PART_MAIN) == 0);

        // A row coming back brings the header with it.
        lv_obj_set_hidden(row_b, false);
        lv_obj_update_layout(test_screen());
        CHECK_FALSE(lv_obj_is_hidden(header));
        CHECK_FALSE(lv_obj_has_state(group, LV_STATE_USER_1));
    }

    SECTION("a visible wrapper with nothing inside counts as no row") {
        lv_obj_set_hidden(row_a, true);
        lv_obj_set_height(row_b, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(row_b, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(row_b, 0, LV_PART_MAIN);
        lv_obj_update_layout(test_screen());
        CHECK(lv_obj_is_hidden(header));
    }
}

// The Hardware Health row's live label and severity tint
//
// The row is wired from C++, so a lookup that finds nothing leaves a static row
// that still renders and navigates. Only the bound values reveal the break.

TEST_CASE_METHOD(LVGLUITestFixture, "hardware health row: create() wires the count and the tint",
                 "[hardware][ui]") {
    helix::settings::HardwareSettingsOverlay overlay;
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);

    lv_obj_t* row = lv_obj_find_by_name(root, "row_hardware_health");
    REQUIRE(row != nullptr);
    lv_obj_t* label = lv_obj_find_by_name(row, "label");
    REQUIRE(label != nullptr);
    lv_obj_t* icon = lv_obj_find_by_name(row, "row_icon");
    REQUIRE(icon != nullptr);

    auto publish = [this](const HardwareValidationResult& result) {
        get_printer_state().hardware_validation_state().set_hardware_validation_result(result);
        process_lvgl(5);
    };
    auto tint = [icon] { return lv_obj_get_style_text_color(icon, LV_PART_MAIN); };

    HardwareValidationResult result;
    publish(result);
    const lv_color_t untinted = tint();
    REQUIRE_FALSE(lv_color_eq(untinted, theme_manager_get_color("warning")));
    REQUIRE_FALSE(lv_color_eq(untinted, theme_manager_get_color("danger")));

    result.expected_missing.push_back(
        HardwareIssue::warning("neopixel chamber", HardwareType::LED, "Not found"));
    publish(result);
    CHECK(std::string(lv_label_get_text(label)) == "1 Hardware Issue");
    CHECK(lv_color_eq(tint(), theme_manager_get_color("warning")));

    result.critical_missing.push_back(
        HardwareIssue::critical("extruder", HardwareType::HEATER, "Missing"));
    publish(result);
    CHECK(std::string(lv_label_get_text(label)).find("2") != std::string::npos);
    CHECK(lv_color_eq(tint(), theme_manager_get_color("danger")));

    publish(HardwareValidationResult{});
    CHECK(lv_color_eq(tint(), untinted));
}

// The Devices page's conditional rows and its "Chamber light fitted" toggle
//
// The Camera row needs a webcam and a build with the camera view
// (HELIX_HAS_CAMERA). A preset can turn the led capability off for a printer whose
// firmware declares a light the hardware does not wire; the toggle turns it back
// on, so it shows whenever Klipper reports a light object.

namespace {

struct LightRowFixture : public LVGLUITestFixture {
    LightRowFixture() {
        helix::settings::get_hardware_settings_overlay().register_callbacks();
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_hardware_overlay", nullptr));
    }

    ~LightRowFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
    }

    static lv_subject_t* subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return s;
    }

    static std::string saved_led_override() {
        Config* cfg = Config::get_instance();
        return cfg->get<std::string>(cfg->df() + "capability_overrides/led", "");
    }

    lv_obj_t* root_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(LightRowFixture,
                 "Devices page: the chamber light toggle saves the override and applies it live",
                 "[settings][led]") {
    REQUIRE(root_ != nullptr);
    auto& ps = get_printer_state();
    helix::PrinterDiscovery discovery;
    discovery.parse_objects(nlohmann::json::array({"led chamber_light", "extruder"}));
    ps.set_hardware(discovery);
    ps.set_led_override(OverrideState::DISABLE);

    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    ctrl.set_lights_disabled(ps.get_capability_overrides().lights_disabled());
    ctrl.discover_from_hardware(discovery);
    lv_subject_t* has_led = subject("printer_has_led");
    lv_subject_t* controllable = ctrl.get_led_controllable_subject();
    REQUIRE(lv_subject_get_int(has_led) == 0);
    REQUIRE(lv_subject_get_int(controllable) == 0);
    process_lvgl(5);

    lv_obj_t* row = lv_obj_find_by_name(root_, "row_chamber_light_fitted");
    REQUIRE(row != nullptr);
    lv_obj_t* toggle = lv_obj_find_by_name(row, "toggle");
    REQUIRE(toggle != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));
    CHECK_FALSE(lv_obj_has_state(toggle, LV_STATE_CHECKED));

    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    process_lvgl(5);
    CHECK(saved_led_override() == "enable");
    CHECK(lv_subject_get_int(has_led) == 1);
    CHECK(lv_subject_get_int(controllable) == 1);

    lv_obj_remove_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    process_lvgl(5);
    CHECK(saved_led_override() == "disable");
    CHECK(lv_subject_get_int(has_led) == 0);
    CHECK(lv_subject_get_int(controllable) == 0);

    ps.set_led_override(OverrideState::AUTO);
    ps.set_hardware(helix::PrinterDiscovery{});
    ctrl.deinit();
}

// MachineLimits validity and equality
//
// The Machine Limits overlay gates its Apply on is_valid() and decides
// whether a reset changed anything with operator==, so both predicates are
// behaviour, not accessors. Display formatting goes through
// helix::format::format_speed_mm_s / format_accel_mm_s2, covered in
// test_format_utils.cpp. The overlay case checks the printer's read-only Z
// limits reach their rows.
//
// @see include/calibration_types.h - MachineLimits
// @see src/ui/settings/ui_settings_machine_limits.cpp - MachineLimitsOverlay

namespace {

MachineLimits typical_limits() {
    MachineLimits limits;
    limits.max_velocity = 300.0;
    limits.max_accel = 3000.0;
    limits.max_accel_to_decel = 1500.0;
    limits.square_corner_velocity = 5.0;
    limits.max_z_velocity = 15.0;
    limits.max_z_accel = 100.0;
    return limits;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Machine Limits: the Z rows show the printer's reported limits",
                 "[calibration][machine_limits]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());

    PrinterState state;
    state.init_subjects(false);
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::GENERIC_COREXY);
    MoonrakerAPI api(client, state);

    auto& overlay = helix::settings::get_machine_limits_overlay();
    overlay.set_api(&api);
    REQUIRE(overlay.show(lv_screen_active()));
    for (int i = 0; i < 5; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    auto row_value = [](const char* row_name) {
        lv_obj_t* row = lv_obj_find_by_name(lv_screen_active(), row_name);
        REQUIRE(row != nullptr);
        lv_obj_t* value = lv_obj_find_by_name(row, "value");
        REQUIRE(value != nullptr);
        return std::string(lv_label_get_text(value));
    };
    // The mock toolhead reports max_z_velocity 40 and max_z_accel 1000.
    CHECK(row_value("row_max_z_velocity").rfind("40", 0) == 0);
    CHECK(row_value("row_max_z_accel").rfind("1000", 0) == 0);

    // Closing drops the tree; the rebuilt one asks the printer again on open.
    NavigationManager::instance().go_back();
    for (int i = 0; i < 5; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
    }
    const int queries = client.call_count("printer.objects.query");
    REQUIRE(overlay.show(lv_screen_active()));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(client.call_count("printer.objects.query") > queries);

    // Only the app's own extrude speed has a shipped value; the printer owns the limits.
    ui_keypad_init(lv_screen_active());
    helix::test::keypad_open_from("extrude_speed_field");
    CHECK(helix::test::keypad_press_reset() == "5");
    helix::test::keypad_open_from("max_velocity_field");
    CHECK_FALSE(helix::test::keypad_reset_key_shown());
    ui_keypad_hide();

    overlay.set_api(nullptr);
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
}

// TEST_MIRROR_OK: instantiates the shipped ui_xml/setting_*_row.xml components
//                 through lv_xml_create() and asserts on real LVGL geometry.
//                 ../lvgl_ui_test_fixture.h pulls in include/moonraker_api.h.
//
// Setting rows wrap long text inside the row; setting_toggle_row's `disabled` prop.
//
// A label left at content width lays out on one line and is clipped by its parent.
// Wrapping needs width="100%" + long_mode="wrap" on the label and width="0" on the
// flex_grow column above it.

namespace {

void no_op_cb(lv_event_t*) {}

/// Longest description actually shipped on a setting_toggle_row
/// (ui_xml/settings_safety_overlay.xml, row_allow_cold_extrude).
constexpr const char* kLongToggleDesc =
    "Run filament load/unload even when the nozzle is cold (for macros that heat the nozzle "
    "themselves)";

/// Width of the settings column the rows live in. Every consumer nests the row
/// under `<lv_obj width="100%" flex_flow="column" flex_grow="1" scrollable="true">`,
/// so a fixed-width column is a faithful stand-in. 380px is roughly what a
/// 480px-wide panel leaves after the setting_group margins.
constexpr int32_t kColumnW = 380;

class SettingRowWrapFixture : public LVGLUITestFixture {
  public:
    helix::Subject val_subject;
    helix::Subject dis_subject;

    SettingRowWrapFixture() {
        lv_xml_register_event_cb(nullptr, "test_row_wrap_noop", no_op_cb);
        val_subject.init_int(0);
        lv_xml_register_subject(nullptr, "test_row_wrap_val", &val_subject);
        dis_subject.init_int(0);
        lv_xml_register_subject(nullptr, "test_row_wrap_dis", &dis_subject);
    }

    ~SettingRowWrapFixture() override {
        val_subject.reset();
        dis_subject.reset();
    }

    /// A fixed-width, content-height column standing in for a settings list.
    lv_obj_t* make_column() {
        lv_obj_t* col = lv_obj_create(lv_screen_active());
        lv_obj_set_width(col, kColumnW);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_all(col, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(col, 0, LV_PART_MAIN);
        lv_obj_set_scrollable(col, false);
        return col;
    }

    static int32_t line_height(lv_obj_t* label) {
        const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
        REQUIRE(font != nullptr);
        return lv_font_get_line_height(font);
    }
};

/// Absolute screen coords. lv_obj_get_x2()/y2() are measured from the object's
/// OWN parent, so they cannot be compared between a label and the row above it.
lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

} // namespace

TEST_CASE_METHOD(SettingRowWrapFixture,
                 "setting_toggle_row (i) reveals the hidden description at a small breakpoint",
                 "[xml][settings][layout]") {
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int32_t saved_bp = lv_subject_get_int(bp);
    lv_subject_set_int(bp, 1); // small: description hidden, (i) shown

    lv_obj_t* col = make_column();
    const char* attrs[] = {"name",     "row_info",           "label",       "Switch spools",
                           "subject",  "test_row_wrap_val",  "disabled",    "test_row_wrap_dis",
                           "callback", "test_row_wrap_noop", "description", kLongToggleDesc,
                           nullptr};
    lv_obj_t* row = static_cast<lv_obj_t*>(lv_xml_create(col, "setting_toggle_row", attrs));
    REQUIRE(row != nullptr);
    lv_obj_update_layout(col);

    lv_obj_t* desc = lv_obj_find_by_name(row, "description");
    lv_obj_t* info_btn = lv_obj_find_by_name(row, "info_btn");
    REQUIRE(desc != nullptr);
    REQUIRE(info_btn != nullptr);
    REQUIRE(lv_obj_is_hidden(desc));
    REQUIRE_FALSE(lv_obj_is_hidden(info_btn));
    const int32_t closed_h = lv_obj_get_height(row);

    lv_obj_send_event(info_btn, LV_EVENT_CLICKED, nullptr);
    lv_obj_update_layout(col);

    CHECK_FALSE(lv_obj_is_hidden(desc));
    CHECK(lv_obj_get_height(lv_obj_get_parent(desc)) >= lv_obj_get_height(desc));
    CHECK(lv_obj_get_height(row) > closed_h);
    CHECK(coords_of(desc).y2 <= coords_of(row).y2);

    lv_obj_send_event(info_btn, LV_EVENT_CLICKED, nullptr);
    lv_obj_update_layout(col);
    CHECK(lv_obj_is_hidden(desc));
    CHECK(lv_obj_get_height(row) == closed_h);

    lv_subject_set_int(bp, saved_bp);
}
