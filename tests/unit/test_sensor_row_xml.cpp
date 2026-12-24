// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_sensor_row_xml.cpp
 * @brief sensor_row.xml binds every part of a Settings > Sensors row to the
 *        per-index subjects sensor_<section>_row_<field>_<index>.
 */

#include "ui_switch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// No sensor manager or other test uses this section: an owner of the same
// names withdraws them when it goes, and these are registered only once.
constexpr const char* kSection = "rowxml";
constexpr const char* kIndex = "0";

/// Registers the fourteen row subjects for rowxml/0 once for the process: the XML
/// subject registry keeps a name until its owner withdraws it, so the storage
/// must outlive the test.
struct RowSubjects {
    helix::Subject name;
    helix::Subject detail;
    helix::Subject state;
    helix::Subject has_state;
    helix::Subject alert;
    helix::Subject role;
    helix::Subject has_role;
    helix::Subject toggle_kind;
    helix::Subject toggle;
    helix::Subject held_role;
    helix::Subject has_detail;
    helix::Subject has_held_role;
    helix::Subject role_set;
    helix::Subject has_next;
    char name_buf[64] = "Front Door";
    char held_role_buf[32] = "";
    char detail_buf[64] = "detail";
    char state_buf[32] = "Open";

    RowSubjects() {
        name.init_string(name_buf, nullptr, sizeof(name_buf), name_buf);
        detail.init_string(detail_buf, nullptr, sizeof(detail_buf), detail_buf);
        state.init_string(state_buf, nullptr, sizeof(state_buf), state_buf);
        has_state.init_int(1);
        alert.init_int(0);
        role.init_int(0);
        has_role.init_int(1);
        toggle_kind.init_int(0);
        toggle.init_int(0);
        held_role.init_string(held_role_buf, nullptr, sizeof(held_role_buf), "");
        has_held_role.init_int(0);
        has_detail.init_int(1);
        role_set.init_int(1);
        has_next.init_int(1);
        reg("name", &name);
        reg("detail", &detail);
        reg("state", &state);
        reg("has_state", &has_state);
        reg("alert", &alert);
        reg("role", &role);
        reg("has_role", &has_role);
        reg("toggle_kind", &toggle_kind);
        reg("toggle", &toggle);
        reg("held_role", &held_role);
        reg("has_held_role", &has_held_role);
        reg("has_detail", &has_detail);
        reg("role_set", &role_set);
        reg("has_next", &has_next);
    }

    static void reg(const char* field, lv_subject_t* subj) {
        std::string key = std::string("sensor_") + kSection + "_row_" + field + "_" + kIndex;
        lv_xml_register_subject(nullptr, key.c_str(), subj);
    }
};

RowSubjects& subjects() {
    static RowSubjects s;
    return s;
}

class SensorRowFixture : public XMLTestFixture {
  public:
    SensorRowFixture() : XMLTestFixture() {
        ui_switch_register();
        REQUIRE(register_component("sensor_row"));
        auto& s = subjects();
        lv_subject_set_string(&s.name, "Front Door");
        lv_subject_set_string(&s.state, "Open");
        lv_subject_set_int(&s.has_state, 1);
        lv_subject_set_int(&s.alert, 0);
        lv_subject_set_int(&s.role, 0);
        lv_subject_set_int(&s.has_role, 1);
        lv_subject_set_int(&s.toggle_kind, 0);
        lv_subject_set_int(&s.toggle, 0);
        lv_subject_set_string(&s.held_role, "");
        lv_subject_set_int(&s.has_held_role, 0);
        lv_subject_set_int(&s.has_detail, 1);
        lv_subject_set_int(&s.role_set, 1);
        lv_subject_set_int(&s.has_next, 1);
        const char* attrs[] = {"section",     kSection, "index",           kIndex, "role_options",
                               "Other\nDoor", "icon",   "electric_switch", nullptr};
        row_ = create_component("sensor_row", attrs);
        REQUIRE(row_ != nullptr);
        process_lvgl(50);
    }

    lv_obj_t* find(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(row_, name);
        REQUIRE(obj != nullptr);
        return obj;
    }

    bool hidden_in_row(lv_obj_t* obj) const {
        for (; obj && obj != row_; obj = lv_obj_get_parent(obj)) {
            if (lv_obj_is_hidden(obj)) {
                return true;
            }
        }
        return false;
    }

    lv_obj_t* row_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(SensorRowFixture, "sensor_row follows its row subjects", "[sensor_row][xml]") {
    auto& s = subjects();
    auto set = [this](helix::Subject& subject, int value) {
        lv_subject_set_int(&subject, value);
        process_lvgl(10);
    };
    auto text = [this](const char* name) { return std::string(lv_label_get_text(find(name))); };

    CHECK(text("name_label") == "Front Door");
    CHECK(text("state_label") == "Open");
    lv_subject_set_string(&s.state, "Closed");
    process_lvgl(10);
    CHECK(text("state_label") == "Closed");

    lv_obj_t* state = find("state_label");
    const lv_color_t normal = lv_obj_get_style_text_color(state, LV_PART_MAIN);
    set(s.alert, 1);
    CHECK_FALSE(lv_color_eq(normal, lv_obj_get_style_text_color(state, LV_PART_MAIN)));
    set(s.alert, 0);
    CHECK(lv_color_eq(normal, lv_obj_get_style_text_color(state, LV_PART_MAIN)));
    CHECK_FALSE(hidden_in_row(state));
    set(s.has_state, 0);
    CHECK(hidden_in_row(state));

    CHECK_FALSE(hidden_in_row(find("detail_label")));
    set(s.has_detail, 0);
    CHECK(hidden_in_row(find("detail_label")));

    CHECK_FALSE(hidden_in_row(find("row_divider")));
    set(s.has_next, 0);
    CHECK(hidden_in_row(find("row_divider")));

    lv_obj_t* dd = find("role_dropdown");
    CHECK_FALSE(hidden_in_row(dd));
    CHECK(lv_dropdown_get_option_count(dd) == 2);
    CHECK(lv_dropdown_get_selected(dd) == 0);
    set(s.role, 1);
    CHECK(lv_dropdown_get_selected(dd) == 1);

    // Kind 0 has no toggle; 1 is Enabled, 2 is Invert.
    lv_obj_t* toggle = find("row_toggle");
    lv_obj_t* enabled = find("toggle_enabled_label");
    lv_obj_t* invert = find("toggle_invert_label");
    CHECK(hidden_in_row(toggle));
    CHECK(hidden_in_row(enabled));
    CHECK(hidden_in_row(invert));
    set(s.toggle_kind, 1);
    CHECK_FALSE(hidden_in_row(toggle));
    CHECK_FALSE(hidden_in_row(enabled));
    CHECK(hidden_in_row(invert));
    CHECK_FALSE(text("toggle_enabled_label").empty());
    CHECK_FALSE(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    set(s.toggle, 1);
    CHECK(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    set(s.toggle, 0);
    CHECK_FALSE(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    set(s.toggle_kind, 2);
    CHECK(hidden_in_row(enabled));
    CHECK_FALSE(hidden_in_row(invert));
    CHECK_FALSE(text("toggle_invert_label").empty());
    CHECK(text("toggle_invert_label") != text("toggle_enabled_label"));

    // A role that is not among the options selects a trailing "-" in a second dropdown, so no
    // real role reads as chosen and every real option is a change.
    lv_obj_t* unset = find("unset_role_dropdown");
    CHECK(hidden_in_row(unset));
    set(s.role_set, 0);
    set(s.role, 2);
    CHECK(hidden_in_row(dd));
    CHECK_FALSE(hidden_in_row(unset));
    REQUIRE(lv_dropdown_get_option_count(unset) == 3);
    CHECK(lv_dropdown_get_selected(unset) == 2);
    char selected[16] = {};
    lv_dropdown_get_selected_str(unset, selected, sizeof(selected));
    CHECK(std::string(selected) == "-");

    // A held role shows as text; the dropdown stays usable but draws no selection of its own.
    lv_obj_t* held = find("held_role_label");
    CHECK(hidden_in_row(held));
    CHECK(lv_obj_get_style_text_opa(unset, LV_PART_MAIN) == LV_OPA_COVER);
    lv_subject_set_string(&s.held_role, "Z Probe");
    set(s.has_held_role, 1);
    CHECK_FALSE(hidden_in_row(held));
    CHECK(text("held_role_label") == "Z Probe");
    CHECK_FALSE(hidden_in_row(unset));
    CHECK(lv_obj_get_style_text_opa(unset, LV_PART_MAIN) == LV_OPA_TRANSP);
    // With no dropdown, the held role still shows, with its Role: label.
    set(s.has_role, 0);
    CHECK(hidden_in_row(unset));
    CHECK_FALSE(hidden_in_row(held));
    set(s.has_held_role, 0);
    CHECK(hidden_in_row(find("role_group")));
}
