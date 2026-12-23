// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief What the path canvas's buffer box draws: which reading, its label,
 *        and the severity its tint comes from.
 */

#include "ui_ams_detail.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_filament_path_canvas.h"
#include "ui_language_refresh.h"
#include "ui_panel_ams.h"
#include "ui_spool_canvas.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/buffer_infos.h"
#include "../test_helpers/registered_backend.h"
#include "afc_status_parse.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "buffer_reading.h"
#include "core/update_queue.h"
#include "system_settings_manager.h"
#include "test_helpers/afc_wire.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::ams_detail_buffer_box;

TEST_CASE("buffer box: the whole-backend view reads the lane feeding the toolhead",
          "[ams][buffer][path]") {
    AmsSystemInfo info = test::fps_units({0.9f, 0.3f}, 0.5f, /*current_slot=*/5);
    const auto box = ams_detail_buffer_box(info, -1);
    CHECK(box.present);
    CHECK(std::string(box.label) == "FPS");
    CHECK(box.bias == Catch::Approx(-0.4f));
    CHECK(box.fault == 0); // off center is normal operation

    SECTION("a unit's own view reads its own lane") {
        const auto own = ams_detail_buffer_box(info, 0);
        CHECK(own.bias == Catch::Approx(0.8f));
        CHECK(own.fault == 0);
    }
}

TEST_CASE("buffer box: no set point draws the FPS box untinted", "[ams][buffer][path]") {
    const auto box = ams_detail_buffer_box(test::fps_units({0.62f}, -1.0f), -1);
    CHECK(box.present);
    CHECK(std::string(box.label) == "FPS");
    CHECK(box.bias == -2.0f);
    CHECK(box.fault == -1);
}

// distance_to_fault counts DOWN to a fault: small is danger, negative is a
// stopped timer. Values are the HELIX_MOCK_BUFFER_STATE table's.
TEST_CASE("buffer box: the AFC fault countdown tints like the clog meter", "[ams][buffer][path]") {
    struct Row {
        float distance;
        float sensitivity;
        bool detection;
        int fault;
    };
    // The threshold is (11 - sensitivity) * 10 mm: 40mm at 7, 100mm at 1.
    for (const Row& row : {
             Row{-100.0f, 7.0f, true, 0}, // timer stopped
             Row{40.0f, 7.0f, true, 0},   // at the threshold: 0% danger
             Row{25.0f, 7.0f, true, 0},   // 37.5%, below the meter's danger mark
             Row{10.0f, 7.0f, true, 1},   // 75%: on the danger mark
             Row{5.0f, 7.0f, true, 2},    // 87.5%: fault imminent
             Row{60.0f, 7.0f, true, 0},   // just reset, above the threshold
             Row{15.0f, 1.0f, true, 2},   // 100mm threshold: 85% danger
             Row{15.0f, 7.0f, true, 0},   // 40mm threshold: 62.5%
             Row{1.0f, 7.0f, false, 0},   // detection off
         }) {
        CAPTURE(row.distance, row.sensitivity, row.detection);
        AmsSystemInfo info = test::fps_units({0.5f});
        auto& h = *info.units[0].buffer_health;
        h.fault_detection_enabled = row.detection;
        h.error_sensitivity = row.sensitivity;
        h.distance_to_fault = row.distance;
        CHECK(ams_detail_buffer_box(info, -1).fault == row.fault);
    }
}

// A multi-unit AFC whose only sensor is on unit 1: the all-units box takes its
// state from that unit, the same one the modal describes.
static AmsSystemInfo sensor_on_unit_1() {
    AmsSystemInfo info = test::fps_units({0.5f, 0.5f}, 0.5f, /*current_slot=*/5);
    info.type = AmsType::AFC;
    info.units[0].buffer_health.reset();
    info.units[1].buffer_health->state = "Advancing";
    info.units[1].buffer_health->motion = BufferMotion::Expanded;
    return info;
}

TEST_CASE("buffer box: AFC's words draw the buffer's real shape", "[ams][buffer][path][afc]") {
    AmsSystemInfo info = sensor_on_unit_1();
    for (const auto& [word, state] : {std::pair{"Advancing", 2}, {"Trailing", 1}, {"Neutral", 0}}) {
        info.units[1].buffer_health->motion = afc::buffer_motion(word);
        CHECK(ams_detail_buffer_box(info, 1).state == state);
    }
}

TEST_CASE("buffer box: a one-sided pressure places against its set point",
          "[ams][buffer][path][fill]") {
    auto box_of = [](float pressure, bool loaded = true, float set_point = 0.5f) {
        return ams_detail_buffer_box(
            test::fps_units({pressure}, set_point, -1, /*compression_only=*/true, loaded), -1);
    };

    SECTION("inside the rails: placed against the set point, untinted") {
        for (float pressure : {0.2f, 0.5f, 0.8f}) {
            const auto box = box_of(pressure);
            CHECK(box.present);
            CHECK(std::string(box.label) == "FPS");
            CHECK(box.bias == Catch::Approx((pressure - 0.5f) / 0.5f));
            CHECK(box.fault == -1);
        }
    }
    SECTION("the rails warn, and nothing faults") {
        CHECK(box_of(0.90f).bias == Catch::Approx(0.8f));
        CHECK(box_of(0.90f).fault == 1);
        CHECK(box_of(0.03f).fault == 1);
        CHECK(box_of(0.03f, /*loaded=*/false).fault == -1);
    }
    SECTION("no set point still warns at a rail") {
        CHECK(box_of(0.97f, true, -1.0f).fault == 1);
        CHECK(box_of(0.60f, true, -1.0f).fault == -1);
    }
}

namespace {
/// An FPS buffer's reading, as AFC publishes it on the Box Turtle's buffer object.
template <typename Afc> void set_pressure(Afc& afc, float pressure, float set_point = 0.5f) {
    afc.fire_status(
        {{"AFC_buffer Turtle_1",
          {{"fps_value", pressure}, {"smoothed_fps", pressure}, {"set_point", set_point}}}});
    AmsState::instance().sync_from_backend();
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture, "AmsPanel buffer box follows the reading while open",
                 "[ui_integration][ams][buffer][path]") {
    AmsState::instance().init_subjects(true);
    helix::test::RegisteredAfc<> afc;
    set_pressure(*afc, 0.52f);

    ensure_ams_widgets_registered();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate(); // shown, the way a push shows it
    lv_obj_update_layout(test_screen());
    process_lvgl(50);

    lv_obj_t* canvas = lv_obj_find_by_name(panel.get_panel(), "path_canvas");
    REQUIRE(canvas != nullptr);

    SECTION("a reading that runs tight to the end stop warns") {
        CHECK(ui::filament_path_canvas_buffer_fault_state(canvas) == 0);
        set_pressure(*afc, 0.30f); // off center: normal operation
        process_lvgl(50);
        CHECK(ui::filament_path_canvas_buffer_fault_state(canvas) == 0);
        set_pressure(*afc, 0.04f);
        process_lvgl(50);
        CHECK(ui::filament_path_canvas_buffer_fault_state(canvas) == 1);
    }

    SECTION("a pressure with no set point draws untinted") {
        set_pressure(*afc, 0.32f, -1.0f);
        process_lvgl(50);
        CHECK(ui::filament_path_canvas_buffer_fault_state(canvas) == -1);
    }

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
}

namespace {
bool hidden(lv_obj_t* card, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(card, name);
    REQUIRE(obj != nullptr);
    return lv_obj_is_hidden(obj);
}
std::string text(lv_obj_t* card, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(card, name);
    REQUIRE(obj != nullptr);
    return lv_label_get_text(obj);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "loaded card draws the buffer beside the material",
                 "[ams][buffer][loaded_card]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    ensure_ams_widgets_registered();
    auto* card = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_loaded_card", nullptr));
    REQUIRE(card != nullptr);

    SECTION("with a set point: slider and number") {
        AmsStateTestAccess::sync_buffer(ams, test::fps_units({0.32f}), 0);
        CHECK_FALSE(hidden(card, "buffer_mini"));
        CHECK_FALSE(hidden(card, "buffer_mini_slider"));
        CHECK(text(card, "buffer_mini_value") == "32%");
        CHECK(text(card, "buffer_mini_label") == "FPS");
    }

    SECTION("without one: the number alone") {
        AmsStateTestAccess::sync_buffer(ams, test::fps_units({0.32f}, -1.0f), 0);
        CHECK_FALSE(hidden(card, "buffer_mini"));
        CHECK(hidden(card, "buffer_mini_slider"));
        CHECK(text(card, "buffer_mini_value") == "32%");
    }

    SECTION("no reading: nothing") {
        AmsStateTestAccess::sync_buffer(ams, AmsSystemInfo{}, 0);
        CHECK(hidden(card, "buffer_mini"));
    }

    AmsStateTestAccess::sync_buffer(ams, AmsSystemInfo{}, 0);
    AmsStateTestAccess::clear_buffer_traces(ams);
}

namespace {

/// The traces and the buffer_* subjects are the singleton's, read by later tests.
struct ResetBuffer {
    AmsState& ams;
    ~ResetBuffer() {
        AmsStateTestAccess::sync_buffer(ams, AmsSystemInfo{}, 0);
        AmsStateTestAccess::clear_buffer_traces(ams);
    }
};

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

TEST_CASE_METHOD(LVGLTestFixture, "AmsState current-material label carries a full Spoolman name",
                 "[ams][ams_state][label]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<AmsBackendMock>(4);
    auto* backend = mock.get();
    ams.set_backend(std::move(mock));
    // The mock boots with slot 0 loaded.
    REQUIRE(backend->get_current_slot() == 0);

    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = 42;
    slot.spool_name = "Polymaker PolyTerra Dual Sakura Pink & Cotton White";
    slot.brand.clear();
    slot.color_name.clear();
    slot.material = "PLA";
    helix::test::apply_edit(*backend, 0, slot);
    ams.sync_current_loaded_from_backend();

    CHECK(std::string(lv_subject_get_string(ams.get_current_material_text_subject())) ==
          "Polymaker PolyTerra Dual Sakura Pink & Cotton White PLA");

    ams.clear_backends();
    ams.deinit_subjects();
}
