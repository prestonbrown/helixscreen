// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_buffer_slider.h"
#include "ui_clog_bar.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/buffer_infos.h"
#include "../test_helpers/registered_backend.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "buffer_status_modal.h"
#include "clog_meter_geometry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

// Test Wrapper — accesses private members via friend declaration

class TestableBufferStatusModal : public BufferStatusModal {
  public:
    using BufferStatusModal::populate;

    // Read subject values for assertions (LVGL getters take non-const pointers)
    int type_value() {
        return lv_subject_get_int(&type_subject_);
    }
    int show_meter_value() {
        return lv_subject_get_int(&show_meter_subject_);
    }
    int show_espooler_value() {
        return lv_subject_get_int(&show_espooler_subject_);
    }
    int show_flow_value() {
        return lv_subject_get_int(&show_flow_subject_);
    }
    int show_distance_value() {
        return lv_subject_get_int(&show_distance_subject_);
    }

    const char* unsupported_value() {
        return lv_subject_get_string(&unsupported_subject_);
    }
    const char* description_value() {
        return lv_subject_get_string(&description_subject_);
    }
    const char* value_value() {
        return lv_subject_get_string(&value_subject_);
    }
    int show_reading_value() {
        return lv_subject_get_int(&show_reading_subject_);
    }
    const char* espooler_value() {
        return lv_subject_get_string(&espooler_value_subject_);
    }
    const char* gear_sync_value() {
        return lv_subject_get_string(&gear_sync_value_subject_);
    }
    const char* flow_value() {
        return lv_subject_get_string(&flow_value_subject_);
    }
    const char* buffer_state_value() {
        return lv_subject_get_string(&state_subject_);
    }
    int show_feedback_value() {
        return lv_subject_get_int(&show_feedback_subject_);
    }
    const char* feedback_value() {
        return lv_subject_get_string(&feedback_value_subject_);
    }
    int flow_help_available_value() {
        return lv_subject_get_int(&flow_help_available_subject_);
    }
};

// Helpers

static helix::AmsSystemInfo make_hh_info() {
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::HAPPY_HARE;
    info.sync_feedback_bias = 0.15f;
    info.espooler_state = "rewind";
    info.spool_motor = helix::SpoolMotorAction::Rewinding;
    info.sync_drive = true;
    info.clog_detection = 2;
    info.sync_feedback_flow_rate = 95.0f;
    info.encoder_flow_rate = -1;
    return info;
}

constexpr const char* kExpandedText =
    "Expanded: the toolhead pulls filament faster than it arrives";
constexpr const char* kCompressedText = "Compressed: filament arrives faster than it is used";

static helix::AmsSystemInfo make_afc_info(int unit_count = 1) {
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::AFC;
    for (int i = 0; i < unit_count; ++i) {
        helix::AmsUnit unit;
        unit.unit_index = i;
        helix::BufferHealth bh;
        bh.fault_detection_enabled = true;
        bh.distance_to_fault = 12.5f;
        bh.state = "Advancing";
        bh.motion = helix::BufferMotion::Expanded;
        unit.buffer_health = bh;
        info.units.push_back(unit);
    }
    return info;
}

// Happy Hare populate

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal shows each Happy Hare field in its row",
                 "[modals][buffer_status]") {
    using Motor = helix::SpoolMotorAction;
    using Feedback = helix::BufferFeedback;
    struct Row {
        const char* state;
        Motor motor;
        bool sync_drive;
        float sync_flow;
        int encoder_flow;
        Feedback feedback;
        // nullptr: the row is hidden.
        const char *espooler, *gear_sync, *flow, *feedback_text;
        bool flow_help; // only the sync-feedback flow figure is explained
    };
    const Row row = GENERATE(Row{"rewind", Motor::Rewinding, true, 95, 80, Feedback::Expanded,
                                 "Rewinding", "Active", "95%", "Expanded", true},
                             Row{"assist", Motor::Assisting, false, -1, 80, Feedback::Inactive,
                                 "Assisting", "Inactive", "80%", "Inactive", false},
                             Row{"custom_state", Motor::Other, true, -1, -1, Feedback::None,
                                 "custom_state", "Active", nullptr, nullptr, false},
                             Row{"", Motor::None, true, 95, -1, Feedback::None, nullptr, "Active",
                                 "95%", nullptr, true});
    CAPTURE(row.state);
    TestableBufferStatusModal modal;
    auto info = make_hh_info();
    info.espooler_state = row.state;
    info.spool_motor = row.motor;
    info.sync_drive = row.sync_drive;
    info.sync_feedback_flow_rate = row.sync_flow;
    info.encoder_flow_rate = row.encoder_flow;
    info.buffer_feedback = row.feedback;
    modal.populate(info, 0);

    CHECK(modal.show_espooler_value() == (row.espooler != nullptr));
    CHECK(modal.show_flow_value() == (row.flow != nullptr));
    CHECK(modal.show_feedback_value() == (row.feedback_text != nullptr));
    CHECK(modal.flow_help_available_value() == row.flow_help);
    CHECK(std::string(modal.gear_sync_value()) == row.gear_sync);
    if (row.espooler) {
        CHECK(std::string(modal.espooler_value()) == row.espooler);
    }
    if (row.flow) {
        CHECK(std::string(modal.flow_value()) == row.flow);
    }
    if (row.feedback_text) {
        CHECK(std::string(modal.feedback_value()) == row.feedback_text);
    }
}

// AFC populate

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal shows an AFC buffer's state",
                 "[modals][buffer_status]") {
    using Motion = helix::BufferMotion;
    struct Row {
        const char* name;
        const char* state; // nullptr: no buffer health at all
        Motion motion;
        bool fault_detection, fps;
        int unit;
        const char* state_text;
        bool distance;
        const char* description;
    };
    const char* no_data = "No buffer data available";
    const Row row = GENERATE_COPY(
        Row{"advancing", "Advancing", Motion::Expanded, true, false, 0, kExpandedText, true, ""},
        Row{"trailing", "Trailing", Motion::Compressed, true, false, 0, kCompressedText, true, ""},
        Row{"unknown state", "Idle", Motion::Unknown, true, false, 0, "State: Idle", true, ""},
        Row{"empty state", "", Motion::Unknown, true, false, 0, "", true, ""},
        Row{"fault detection off", "Advancing", Motion::Expanded, false, false, 0, kExpandedText,
            false, ""},
        Row{"no buffer health", nullptr, Motion::Unknown, false, false, 0, no_data, false, ""},
        Row{"unit past the end", "Advancing", Motion::Expanded, true, false, 5, no_data, false, ""},
        Row{"no unit reads the first", "Advancing", Motion::Expanded, true, false, -1,
            kExpandedText, true, ""},
        // An FPS_PSF buffer gets the description Happy Hare does, beside AFC's own rows.
        Row{"FPS_PSF", "Advancing", Motion::Expanded, true, true, 0, kExpandedText, true,
            "Balanced"});
    INFO(row.name);
    TestableBufferStatusModal modal;
    auto info = make_afc_info(1);
    if (row.state) {
        auto& bh = *info.units[0].buffer_health;
        bh.state = row.state;
        bh.motion = row.motion;
        bh.fault_detection_enabled = row.fault_detection;
        if (row.fps) {
            bh.fps_value = bh.smoothed_fps = 0.505f;
            bh.fps_set_point = 0.5f;
            bh.fps_reported = true;
        }
    } else {
        info.units[0].buffer_health.reset();
    }
    modal.populate(info, row.unit);

    CHECK(std::string(modal.buffer_state_value()) == row.state_text);
    CHECK(modal.show_distance_value() == row.distance);
    if (row.unit <= 0 && row.state) {
        CHECK(modal.type_value() == 2);
        CHECK(modal.show_meter_value() == 1); // a switched buffer's three places
        CHECK(std::string(modal.description_value()) == row.description);
    }
    if (row.unit == -1) {
        CHECK(modal.show_reading_value() == 1);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "BufferStatusModal with no unit reads the lane feeding the toolhead",
                 "[modals][buffer_status]") {
    TestableBufferStatusModal modal;
    helix::AmsSystemInfo info = helix::test::fps_units({0.9f, 0.3f}, 0.5f, 5);
    info.type = helix::AmsType::OPENAMS;
    modal.populate(info, -1);
    CHECK(modal.type_value() == 3);
    CHECK(std::string(modal.value_value()) == "FPS 30%");
    CHECK(std::string(modal.description_value()) == "Running tight");
}

// Unknown AMS type

// Systems with no buffer hardware at all

TEST_CASE_METHOD(LVGLTestFixture, "BufferStatusModal explains itself on a system with no buffer",
                 "[modals][buffer_status]") {
    // Stock CFS (and AD5X IFS, tool changers, ACE, Snapmaker, QIDI) report no
    // buffer or flow data whatsoever. Every body section in the XML binds hidden
    // unless buf_type is 1, 2 or 3, so without a message the dialog renders as a
    // title and a button row over an empty box - which is exactly what a K2 Plus
    // owner saw. The modal is reachable from the AMS panel as well as the home
    // tile, so it has to answer for itself rather than lean on the tile's gate.
    TestableBufferStatusModal modal;
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::CFS;

    modal.populate(info, 0);

    CHECK(modal.type_value() == 0);
    CHECK(modal.show_meter_value() == 0);
    CHECK(std::string(modal.unsupported_value()).empty() == false);

    // The subjects outlive one modal, so a real buffer has to clear the notice.
    modal.populate(make_hh_info(), 0);
    CHECK(std::string(modal.unsupported_value()).empty());
}

using namespace helix;

namespace {

void publish(int mode, int value, int danger, int peak) {
    auto& ams = AmsState::instance();
    lv_subject_set_int(ams.get_clog_meter_mode_subject(), mode);
    lv_subject_set_int(ams.get_clog_meter_value_subject(), value);
    lv_subject_set_int(ams.get_clog_meter_danger_pct_subject(), danger);
    lv_subject_set_int(ams.get_clog_meter_peak_pct_subject(), peak);
}

/// Build the dialog the way Modal::show does, minus the stack plumbing.
lv_obj_t* build_modal(lv_obj_t* parent) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "buffer_status_modal", nullptr));
}

} // namespace

// The modal is reachable on a printer whose only filament sensor is the buffer, so the bar
// gates on clog_meter_mode, live, and not on the modal being open.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "buffer_status_modal shows the clog bar only with a detection source",
                 "[modals][buffer_status][clog][1017]") {
    AmsState::instance().init_subjects(true);
    publish(static_cast<int>(ui::ClogMeterMode::None), 0, 0, 0);

    lv_obj_t* dialog = build_modal(test_screen());
    REQUIRE(dialog != nullptr);
    lv_obj_t* bar_root = lv_obj_find_by_name(dialog, "clog_bar");
    REQUIRE(bar_root != nullptr); // built, but not shown
    lv_obj_update_layout(dialog);
    CHECK(lv_obj_is_hidden(bar_root));

    publish(static_cast<int>(ui::ClogMeterMode::Flowguard), /*value=*/60, /*danger=*/80,
            /*peak=*/70);
    lv_obj_update_layout(dialog);
    CHECK_FALSE(lv_obj_is_hidden(bar_root));

    // The component resolved and brought its named objects with it.
    lv_obj_t* track = lv_obj_find_by_name(dialog, "clog_bar_track");
    REQUIRE(track != nullptr);
    ui::UiClogBar bar(dialog);
    REQUIRE(bar.is_valid());
    lv_obj_update_layout(dialog);
    bar.relayout();
    const int track_w = lv_obj_get_content_width(track);
    REQUIRE(track_w > 0);
    lv_obj_t* fill = lv_obj_find_by_name(track, "clog_bar_fill");
    REQUIRE(fill != nullptr);
    const auto g =
        ui::clog_bar_geometry(static_cast<int>(ui::ClogMeterMode::Flowguard), 60, 80, 70, track_w);
    // Read off the modal's own track: fails at a width that makes the bar useless too.
    CHECK(lv_obj_get_width(fill) == g.fill_w);
    CHECK(g.fill_w > 0);
}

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
