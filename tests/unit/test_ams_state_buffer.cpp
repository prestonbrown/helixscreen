// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_state_buffer.cpp
 * @brief AmsState's filament buffer reading subjects.
 */

#include "ui_language_refresh.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/buffer_infos.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "system_settings_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// The traces and the buffer_* subjects are the singleton's, read by later tests.
struct ResetBuffer {
    AmsState& ams;
    ~ResetBuffer() {
        AmsStateTestAccess::sync_buffer(ams, AmsSystemInfo{}, 0);
        AmsStateTestAccess::clear_buffer_traces(ams);
    }
};

} // namespace

namespace {
int subject_int(lv_subject_t* s) {
    return lv_subject_get_int(s);
}
std::string text_of(lv_subject_t* s) {
    return lv_subject_get_string(s);
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AmsState publishes the system-level buffer reading",
                 "[ams][buffer][subjects]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ResetBuffer reset{ams};

    SECTION("a set point that goes away mid-print leaves text and a gap") {
        AmsSystemInfo info = test::fps_units({0.62f});
        AmsStateTestAccess::sync_buffer(ams, info, 1000);
        REQUIRE(subject_int(ams.get_buffer_slider_subject()) == 1);
        CHECK(text_of(ams.get_buffer_target_text_subject()) == "target 50%");

        info.units[0].buffer_health->fps_set_point = -1.0f;
        info.sync_feedback_bias = info.pressure_sensor_bias();
        AmsStateTestAccess::sync_buffer(ams, info, 2000);
        CHECK(subject_int(ams.get_buffer_present_subject()) == 1);
        CHECK(subject_int(ams.get_buffer_slider_subject()) == 0);
        CHECK(subject_int(ams.get_buffer_bias_pct_subject()) == 0);
        CHECK(subject_int(ams.get_buffer_status_subject()) == 0);
        CHECK(text_of(ams.get_buffer_value_text_subject()) == "Pressure: 62%");
        CHECK(text_of(ams.get_buffer_short_text_subject()) == "62%");
        CHECK(text_of(ams.get_buffer_target_text_subject()).empty());
        const auto w = ams.buffer_trace(-1).window(2000);
        REQUIRE(w.size() == 2);
        CHECK_FALSE(w.back().valid);

        SECTION("and comes back") {
            info.units[0].buffer_health->fps_set_point = 0.5f;
            AmsStateTestAccess::sync_buffer(ams, info, 3000);
            CHECK(subject_int(ams.get_buffer_slider_subject()) == 1);
            CHECK(ams.buffer_trace(-1).window(3000).back().valid);
        }
    }

    SECTION("clear_backends takes the reading away") {
        AmsSystemInfo info;
        info.sync_feedback_bias = -0.45f;
        AmsStateTestAccess::sync_buffer(ams, info, 0);
        ams.clear_backends();
        CHECK(subject_int(ams.get_buffer_present_subject()) == 0);
        CHECK(text_of(ams.get_buffer_label_subject()).empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A language switch re-renders the buffer's word with no new frame",
                 "[ams][buffer][subjects][i18n]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    ResetBuffer reset{ams};
    test::RegisteredBackend<AmsBackendMock> mock(4);
    mock->set_sync_feedback_bias(-2.0f); // no sync feedback: the unit's switch is the reading
    mock->set_unit_buffer_health(0, BufferHealth{});
    ams.sync_from_backend();
    REQUIRE(text_of(ams.get_buffer_short_text_subject()) == "Neutral");

    helix::ui::init_language_refresh();
    auto& settings = SystemSettingsManager::instance();
    settings.set_language("ru");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(text_of(ams.get_buffer_short_text_subject()) == "Нейтрален");
    settings.set_language("en");
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(text_of(ams.get_buffer_short_text_subject()) == "Neutral");
}
