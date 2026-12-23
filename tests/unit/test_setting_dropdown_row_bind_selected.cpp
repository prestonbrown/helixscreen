// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_setting_dropdown_row_bind_selected.cpp
 * @brief setting_dropdown_row must open on the persisted option, not option 0.
 *
 * The component wraps an lv_dropdown, and the engine implements bind_selected on
 * that inner widget. A binding attribute written on the component instance
 * therefore reaches the dropdown only if setting_dropdown_row declares it in
 * <api> and forwards it, the way setting_action_row forwards bind_description to
 * its label's bind_text. An attribute the <api> does not declare is dropped at
 * the component boundary with no parse error, so the row still builds and the
 * dropdown still reads index 0 — indistinguishable from a working binding unless
 * the selection itself is asserted.
 *
 * None of the rows here have a C++ seeding fallback, so the binding is the only
 * thing putting the saved value on screen.
 *
 * bind_selected is one-way on purpose. The rows' value_changed callbacks already
 * write their subject through the settings managers, and AboutSettingsOverlay's
 * channel handler vetoes an unconfigured Dev channel by restoring the previous
 * value it reads back from that subject — which only works while nothing else
 * writes the subject ahead of it.
 */

#include "ui_settings_safety.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "audio_settings_manager.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "safety_settings_manager.h"
#include "settings_manager.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

/// Reads back the selection of the lv_dropdown inside a setting_dropdown_row.
uint32_t row_selection(lv_obj_t* root, const char* row_name) {
    REQUIRE(root != nullptr);
    lv_obj_t* row = lv_obj_find_by_name(root, row_name);
    REQUIRE(row != nullptr);
    lv_obj_t* dropdown = lv_obj_find_by_name(row, "dropdown");
    REQUIRE(dropdown != nullptr);
    return lv_dropdown_get_selected(dropdown);
}

lv_subject_t* require_subject(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return s;
}

/// Builds the real Safety overlay from production XML.
///
/// SafetySettingsManager and AudioSettingsManager own the settings_* subjects the
/// tree binds and SettingsManager owns filament_auto_cooldown; all must be
/// registered before lv_xml_create() or the bindings resolve to nothing and the
/// tree under assertion is not the production one. None is torn down here: each
/// self-register their deinit with StaticSubjectRegistry, and other cases in this
/// binary share the same process-wide registration. Only the values this fixture
/// writes are restored.
struct SafetyDropdownFixture : public LVGLUITestFixture {
    SafetyDropdownFixture() {
        SettingsManager::instance().init_subjects();
        SafetySettingsManager::instance().init_subjects();
        AudioSettingsManager::instance().init_subjects();
        helix::settings::get_safety_settings_overlay().init_subjects();

        timeout_ = require_subject("settings_cancel_escalation_timeout");
        severity_ = require_subject("settings_min_toast_severity");
        saved_timeout_ = lv_subject_get_int(timeout_);
        completion_ = require_subject("settings_completion_alert");
        saved_severity_ = lv_subject_get_int(severity_);
        saved_completion_ = lv_subject_get_int(completion_);
    }

    ~SafetyDropdownFixture() override {
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
        lv_subject_set_int(timeout_, saved_timeout_);
        lv_subject_set_int(severity_, saved_severity_);
        lv_subject_set_int(completion_, saved_completion_);
        UpdateQueue::instance().drain();
    }

    /// Creation is deliberately not in the constructor: the binding seeds the
    /// widget when the tree is built, so each case sets its subject first.
    void build() {
        root_ = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "settings_safety_overlay", nullptr));
        REQUIRE(root_ != nullptr);
        process_lvgl(10);
    }

    lv_obj_t* root_ = nullptr;
    lv_subject_t* timeout_ = nullptr;
    lv_subject_t* severity_ = nullptr;
    lv_subject_t* completion_ = nullptr;
    int saved_timeout_ = 0;
    int saved_severity_ = 0;
    int saved_completion_ = 0;
};

} // namespace

TEST_CASE_METHOD(SafetyDropdownFixture, "Safety dropdown rows show the persisted selection",
                 "[settings][safety][dropdown][binding]") {
    // Three different values, none 0 (what an unbound dropdown reads), so a subject
    // name leaking across rows shows.
    lv_subject_set_int(timeout_, 3);
    lv_subject_set_int(severity_, 2);
    lv_subject_set_int(completion_, 1);
    build();
    CHECK(row_selection(root_, "row_cancel_escalation_timeout") == 3u);
    CHECK(row_selection(root_, "row_min_toast_severity") == 2u);
    CHECK(row_selection(root_, "row_completion_alert") == 1u);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "setting_dropdown_row shows the bound selection of a bound option list",
                 "[setting_dropdown_row][web_setup]") {
    // Static: the XML registry keeps the pointers after the test.
    static char buf[64];
    static helix::Subject options;
    static helix::Subject selected;
    options.init_string(buf, "alpha\nbeta\ngamma");
    selected.init_int(2);
    lv_xml_register_subject(nullptr, "test_dd_options", &options);
    lv_xml_register_subject(nullptr, "test_dd_selected", &selected);

    const char* attrs[] = {"name",          "row_test",         "label",
                           "Pick",          "bind_options",     "test_dd_options",
                           "bind_selected", "test_dd_selected", nullptr};
    auto* row =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "setting_dropdown_row", attrs));
    REQUIRE(row != nullptr);
    lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
    REQUIRE(dd != nullptr);
    CHECK(lv_dropdown_get_option_count(dd) == 3);
    // Selected at creation, not reset by the list arriving after it.
    CHECK(lv_dropdown_get_selected(dd) == 2);

    // A new list keeps the selection; a new selection moves it.
    lv_subject_set_string(&options, "alpha\nbeta\ngamma\ndelta");
    CHECK(lv_dropdown_get_option_count(dd) == 4);
    CHECK(lv_dropdown_get_selected(dd) == 2);
    lv_subject_set_int(&selected, 3);
    CHECK(lv_dropdown_get_selected(dd) == 3);

    lv_obj_delete(row);
    helix::ui::UpdateQueue::instance().drain();
}
