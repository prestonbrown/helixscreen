// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_env_ind_unit_cap.cpp
 * @brief Per-unit environment subjects cover real rigs: every name a unit card binds
 *        resolves, and units past AmsState::kMaxUnits read "no environment data".
 */

#include "../lvgl_test_fixture.h"
#include "ams_state.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "src/ui/filament/ui_system_path_plan.h"

#include <lvgl/lvgl.h>

#include <cstdio>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsState;

namespace {

/// The eight environment-indicator subjects a unit card binds, in the order
/// ams_unit_card.xml declares them.
constexpr const char* kEnvIndSuffixes[] = {"temp_text",       "humidity_text",    "humidity",
                                           "humidity_status", "humidity_visible", "visible",
                                           "drying_active",   "drying_text"};

std::string env_ind_name(int unit, const char* suffix) {
    char buf[64];
    snprintf(buf, sizeof(buf), "ams_env_ind_%d_%s", unit, suffix);
    return std::string(buf);
}

/// Re-register AmsState's subjects into LVGL's global XML scope. A previous test
/// may have left the singleton initialized with register_xml = false, in which
/// case init_subjects() alone early-returns and registers nothing.
void reinit_ams_subjects_for_xml() {
    AmsState::instance().deinit_subjects();
    AmsState::instance().init_subjects(true);
}

} // namespace

// The cap is a hard edge: a getter that stops bounds-checking turns a dark badge into a UAF.

TEST_CASE_METHOD(LVGLTestFixture, "Environment-subject lookups past the unit cap return nullptr",
                 "[ams][regression]") {
    reinit_ams_subjects_for_xml();

    auto& ams = AmsState::instance();
    for (int unit : {AmsState::kMaxUnits, AmsState::kMaxUnits + 1, -1}) {
        INFO("unit " << unit);
        CHECK(ams.get_env_ind_temp_text_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_humidity_text_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_humidity_status_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_humidity_visible_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_visible_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_drying_active_subject(unit) == nullptr);
        CHECK(ams.get_env_ind_drying_text_subject(unit) == nullptr);
        CHECK(ams.get_unit_temp_subject(unit) == nullptr);
        CHECK(ams.get_unit_humidity_subject(unit) == nullptr);
    }

    // The registration loop and the array bound must be the same number: an
    // ams_env_ind_<kMaxUnits>_* name resolving here would mean the loop ran past
    // the arrays it indexes.
    for (const char* suffix : kEnvIndSuffixes) {
        const std::string name = env_ind_name(AmsState::kMaxUnits, suffix);
        INFO("subject " << name);
        CHECK(lv_xml_get_subject(nullptr, name.c_str()) == nullptr);
    }

    AmsState::instance().deinit_subjects();
}

// A rig past the cap still gets cards, with the badge bound to placeholders that read
// as "no environment data" instead of to nothing.

TEST_CASE_METHOD(LVGLTestFixture, "Unit cards past the cap bind to the always-off placeholders",
                 "[ams][regression]") {
    reinit_ams_subjects_for_xml();

    // Whatever a backend reports, every name a card binds must resolve.
    for (int unit = 0; unit < AmsState::kMaxUnits + 4; ++unit) {
        const auto names = AmsState::env_indicator_subject_names(unit);
        for (const std::string& name :
             {names.temp_text, names.humidity_text, names.humidity, names.humidity_status,
              names.humidity_visible, names.visible, names.drying_active, names.drying_text}) {
            INFO("unit " << unit << " binds " << name);
            CHECK(lv_xml_get_subject(nullptr, name.c_str()) != nullptr);
        }
    }

    // In range, a card binds its own unit's set — not unit 0's, which is what
    // makes each badge show its own box's readings.
    const auto in_range = AmsState::env_indicator_subject_names(4);
    CHECK(in_range.temp_text == "ams_env_ind_4_temp_text");
    CHECK(in_range.visible == "ams_env_ind_4_visible");

    // Past the cap there is no per-unit set, so the card falls back to the
    // placeholders rather than to unit 0's data or to an unregistered name.
    const std::string off_flag = AmsState::kEnvIndOffFlagSubject;
    const std::string off_text = AmsState::kEnvIndOffTextSubject;
    for (int unit : {AmsState::kMaxUnits, AmsState::kMaxUnits + 3, -1}) {
        INFO("unit " << unit);
        const auto over = AmsState::env_indicator_subject_names(unit);
        CHECK(over.temp_text == off_text);
        CHECK(over.humidity_text == off_text);
        CHECK(over.drying_text == off_text);
        CHECK(over.humidity == off_flag);
        CHECK(over.humidity_status == off_flag);
        CHECK(over.humidity_visible == off_flag);
        CHECK(over.visible == off_flag);
        CHECK(over.drying_active == off_flag);
    }

    // The placeholders only do their job if they read as "nothing to show":
    // ams_environment_indicator.xml hides its root on $visible == 0.
    lv_subject_t* flag = lv_xml_get_subject(nullptr, AmsState::kEnvIndOffFlagSubject);
    REQUIRE(flag != nullptr);
    CHECK(lv_subject_get_int(flag) == 0);

    lv_subject_t* text = lv_xml_get_subject(nullptr, AmsState::kEnvIndOffTextSubject);
    REQUIRE(text != nullptr);
    const char* text_value = lv_subject_get_string(text);
    REQUIRE(text_value != nullptr);
    CHECK(std::string(text_value).empty());

    AmsState::instance().deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState: its XML subjects end with deinit_subjects",
                 "[ams][regression]") {
    reinit_ams_subjects_for_xml();
    std::vector<lv_subject_t*> subjects;
    for (const char* name :
         {"ams_filament_loaded", "ams_supports_bypass", "ams_current_has_weight",
          "ams_slot_0_remaining", "ams_slot_0_name", "ams_slot_0_segment", "ams_env_ind_0_humidity",
          "ams_page_unit_name", "ams_page_unit_logo"}) {
        INFO(name);
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        CHECK(subject->type != LV_SUBJECT_TYPE_INVALID);
        CHECK_FALSE(subject->deinitialized);
        subjects.push_back(subject);
    }
    AmsState::instance().deinit_subjects();
    for (lv_subject_t* subject : subjects) {
        CHECK(subject->deinitialized);
    }
}
