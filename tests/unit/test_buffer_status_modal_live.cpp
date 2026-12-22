// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_buffer_status_modal_live.cpp
 * @brief The Buffer Status modal follows the backend while it is open.
 */

#include "ui_buffer_slider.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "buffer_status_modal.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

std::string subject_text(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_string(s);
}

int subject_int(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

void set_pressure(AmsBackendMock& mock, float pressure) {
    BufferHealth fps;
    fps.fps_value = fps.smoothed_fps = pressure;
    fps.fps_set_point = 0.5f;
    fps.fps_reported = true;
    mock.set_unit_buffer_health(0, fps);
}

void set_compression_only(AmsBackendMock& mock, float pressure, float set_point = 0.5f) {
    BufferHealth fps;
    fps.fps_value = fps.smoothed_fps = pressure;
    fps.fps_set_point = set_point;
    fps.fps_reported = true;
    fps.compression_only = true;
    fps.filament_loaded = true;
    mock.set_unit_buffer_health(0, fps);
}

/// What a backend event does: sync, then announce it.
void land_backend_update() {
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_data_revision();
    ui::UpdateQueue::instance().drain();
}

} // namespace

/// Reaches the open modal's slider.
class BufferStatusModalProbe : public BufferStatusModal {
  public:
    const ui::UiBufferSlider* slider() const {
        return slider_.get();
    }
};

TEST_CASE_METHOD(LVGLUITestFixture, "Buffer Status modal follows the backend while open",
                 "[modals][buffer_status][live][fill]") {
    const bool one_sided = GENERATE(false, true);
    CAPTURE(one_sided);
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<AmsBackendMock> mock(4);
    // A type with no buffer rows of its own, neither Happy Hare nor AFC: the
    // modal's own filament-pressure view.
    mock->set_ace_identity();
    one_sided ? set_compression_only(*mock, 0.32f) : set_pressure(*mock, 0.32f);
    land_backend_update();

    BufferStatusModalProbe modal;
    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();

    REQUIRE(subject_int("buf_type") == 3);
    CHECK(subject_int("buf_show_meter") == 1);
    CHECK(subject_int("buf_status") == static_cast<int>(ui::ClogMeterStatus::Ok));
    CHECK(subject_text("buf_value") == "FPS 32%");
    CHECK(subject_text("buf_target") == "target 50%");
    CHECK(subject_text("buf_description") == (one_sided ? "Below target" : "Running tight"));
    REQUIRE(modal.slider() != nullptr);
    CHECK((modal.slider()->gauge() == BufferGauge::Fill) == one_sided);

    if (!one_sided) {
        set_pressure(*mock, 0.71f);
        land_backend_update();
        CHECK(subject_text("buf_value") == "FPS 71%");
        CHECK(subject_text("buf_description") == "Running loose");

        // The trace has its own panel, clear of the slider, and the X is the only way out.
        lv_obj_update_layout(modal.dialog());
        lv_area_t slider;
        lv_area_t trace;
        lv_obj_get_coords(lv_obj_find_by_name(modal.dialog(), "buf_slider"), &slider);
        lv_obj_get_coords(lv_obj_find_by_name(modal.dialog(), "buf_trace"), &trace);
        CHECK(trace.x1 > slider.x2 + 1);
        CHECK(lv_obj_find_by_name(modal.dialog(), "btn_close") != nullptr);
        CHECK(lv_obj_find_by_name(modal.dialog(), "btn_primary") == nullptr);
        CHECK(lv_obj_find_by_name(modal.dialog(), "btn_secondary") == nullptr);

        AmsState::instance().clear_backends();
        ui::UpdateQueue::instance().drain();
        CHECK(subject_int("buf_type") == 0);
        CHECK_FALSE(subject_text("buf_unsupported").empty());
    } else {
        CHECK(subject_text("buf_trace_caption") == "last 60 s · pressure, target dashed");
        CHECK(modal.slider()->value_pct() == 32);
        CHECK(modal.slider()->bias() == 0.0f);
        struct Row {
            float pressure, set_point;
            const char *value, *target, *description;
            ui::ClogMeterStatus status;
        };
        constexpr auto ok = ui::ClogMeterStatus::Ok;
        constexpr auto warn = ui::ClogMeterStatus::Warning;
        // Near full is a warning, never a fault; with no set point, the pressure alone.
        for (const Row& row : {Row{0.52f, 0.5f, "FPS 52%", "target 50%", "At target", ok},
                               Row{0.71f, 0.5f, "FPS 71%", "target 50%", "Above target", ok},
                               Row{0.97f, 0.5f, "FPS 97%", "target 50%", "Above target", warn},
                               Row{0.53f, -1.0f, "Pressure: 53%", "", "", ok}}) {
            CAPTURE(row.pressure, row.set_point);
            set_compression_only(*mock, row.pressure, row.set_point);
            land_backend_update();
            CHECK(subject_text("buf_value") == row.value);
            CHECK(subject_text("buf_target") == row.target);
            CHECK(subject_text("buf_description") == row.description);
            CHECK(subject_int("buf_status") == static_cast<int>(row.status));
            CHECK(subject_int("buf_show_meter") == 1);
        }
    }

    modal.hide();
    ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Buffer Status modal trace keeps scrolling while open",
                 "[modals][buffer_status][live]") {
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<AmsBackendMock> mock(4);
    mock->set_ace_identity();
    set_pressure(*mock, 0.32f);
    land_backend_update();

    BufferStatusModalProbe modal;
    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();
    REQUIRE(modal.slider() != nullptr);
    CHECK(modal.slider()->bias() == Catch::Approx(-0.36f));

    // The harness only runs timers with a finite repeat count.
    lv_timer_set_repeat_count(modal.slider()->timer_for_test(), 100);
    process_lvgl(2100);
    CHECK(modal.slider()->trace_ticks() == 2);

    modal.hide();
    ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Buffer Status modal opens with the flow explanation closed",
                 "[modals][buffer_status][live][flow_help]") {
    AmsState::instance().init_subjects(true);
    test::RegisteredBackend<AmsBackendMock> mock(4);
    mock->set_ace_identity();
    land_backend_update();

    BufferStatusModalProbe modal;
    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();

    // The flow (i) was left open when the modal was dismissed.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "buf_flow_help_open"), 1);
    modal.hide();
    ui::UpdateQueue::instance().drain();

    REQUIRE(modal.show(test_screen()));
    ui::UpdateQueue::instance().drain();
    CHECK(subject_int("buf_flow_help_open") == 0);

    modal.hide();
    ui::UpdateQueue::instance().drain();
}
