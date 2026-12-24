// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_tune_overlay.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "home_edit_mode_test_helpers.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "src/ui/panel_widgets/speed_flow_widget.h"
#include "tune_controller.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct SpeedFlowFixture : public LVGLUITestFixture {
    SpeedFlowFixture() {
        set_physical_units(false);
        set_print_active(false);
        set_percentages(100, 100);
    }
    ~SpeedFlowFixture() override {
        set_physical_units(false);
        set_print_active(false);
        set_percentages(100, 100);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void set_physical_units(bool on) {
        DisplaySettingsManager::instance().set_speed_flow_physical_units(on);
        drain();
    }
    void set_print_active(bool on) {
        lv_subject_set_int(state().print_state().get_print_active_subject(), on ? 1 : 0);
        drain();
    }
    void set_percentages(int speed, int flow) {
        lv_subject_set_int(state().motion_state().get_speed_factor_subject(), speed);
        lv_subject_set_int(state().motion_state().get_flow_factor_subject(), flow);
        drain();
    }
    void set_live(int velocity_mm_s, int extruder_centimm_s) {
        lv_subject_set_int(state().motion_state().get_live_velocity_subject(), velocity_mm_s);
        lv_subject_set_int(state().motion_state().get_live_extruder_velocity_subject(),
                           extruder_centimm_s);
        drain();
    }
    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

int rung_subject() {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, "speed_flow_rung");
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

int subject_int(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}

std::string subject_text(const char* name) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    return lv_subject_get_string(subject);
}

/// A named part of one axis ("speed" or "flow").
lv_obj_t* part(PanelWidgetHarness<SpeedFlowWidget>& h, const char* axis, const char* name) {
    lv_obj_t* axis_part = h.child(std::string("speed_flow_" + std::string(axis) + "_part").c_str());
    REQUIRE(axis_part != nullptr);
    lv_obj_t* obj = lv_obj_find_by_name(axis_part, name);
    REQUIRE(obj != nullptr);
    return obj;
}

bool hidden(lv_obj_t* obj) {
    return lv_obj_is_hidden(obj);
}

/// Whether an object draws: it and every ancestor up to the widget root is unhidden.
bool shown(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o != nullptr; o = lv_obj_get_parent(o)) {
        if (hidden(o))
            return false;
    }
    return true;
}

/// The speed_flow fixture with a mock API installed as the app's, so a stepper tap's
/// gcode can be read back.
struct SpeedFlowActionFixture : public SpeedFlowFixture {
    SpeedFlowActionFixture()
        : mock(MoonrakerClientMock::PrinterType::VORON_24), mock_api(mock, state()) {
        state().set_klippy_state_sync(KlippyState::READY);
        mock.connect("ws://mock/websocket", []() {}, []() {});
        previous_api = get_moonraker_api();
        set_moonraker_api(&mock_api);
        set_print_active(true);
        sentinel();
    }
    ~SpeedFlowActionFixture() override {
        set_moonraker_api(previous_api);
        mock.stop_temperature_simulation();
        mock.disconnect();
    }

    /// A gcode no action sends, so "nothing was sent" is distinguishable.
    void sentinel() {
        helix::tune::set_speed_percent(&mock_api, 77);
        REQUIRE(last_sent() == "M220 S77");
    }
    std::string last_sent() const {
        return mock.last_send_script();
    }
    void tap(lv_obj_t* obj) {
        helix::ui::send_tap(obj);
    }

    MoonrakerClientMock mock;
    MoonrakerAPI mock_api;
    IMoonrakerAPI* previous_api = nullptr;
};

class TuneFixture : public LVGLTestFixture {
  public:
    TuneFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~TuneFixture() override {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    std::string last_sent() const {
        return mock_client.last_send_script();
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;
};

} // namespace

// The speed_flow widget draws what its ladder promises at each rung: which parts
// carry HIDDEN, which text they show, and the re-decision when print_active or the
// physical-units setting changes.
//
// Boxes are the pixel budgets measured on a live grid (55x54, 114x54, 55x113, 114x113 at
// medium; 51x53 / 51x112 / 108x53 at large; 70x64 at micro). The decision is
// speed_flow_layout.h's; these tests pin its wiring to the real fonts and XML.

TEST_CASE_METHOD(SpeedFlowFixture, "speed_flow: a box draws the same parts whatever it was before",
                 "[widget_size][speed_flow]") {
    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());
    CHECK(h.unsettled_boxes(box_sweep(55, 55, 20, 240)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(114, 114, 20, 240)) == std::vector<std::string>{});
    CHECK(h.unsettled_boxes(box_sweep(20, 300, 113, 113)) == std::vector<std::string>{});
}

TEST_CASE_METHOD(SpeedFlowFixture, "speed_flow: each rung shows its parts, idle and printing",
                 "[widget_size][speed_flow]") {
    set_live(60, 500);
    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());

    h.resize(1, 1, 55, 54);
    CHECK(hidden(h.child("speed_flow_flow_part")));
    CHECK(shown(part(h, "speed", "speed_flow_icon")));
    CHECK(shown(part(h, "speed", "speed_flow_value")));
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_label")));

    h.resize(1, 1, 114, 54);
    CHECK(shown(h.child("speed_flow_flow_part")));
    CHECK(shown(part(h, "flow", "speed_flow_icon")));
    CHECK_FALSE(shown(part(h, "flow", "speed_flow_label")));

    h.resize(1, 1, 114, 113);
    CHECK(shown(part(h, "speed", "speed_flow_icon")));
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_measured_below"))); // idle

    h.resize(1, 1, 234, 113);
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_icon")));
    CHECK(shown(part(h, "speed", "speed_flow_label")));
    CHECK(shown(part(h, "flow", "speed_flow_label")));
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_measured_right"))); // idle

    h.resize(1, 1, 234, 232);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Full));
    CHECK(shown(part(h, "speed", "speed_flow_full_label")));
    CHECK(shown(part(h, "speed", "speed_flow_full_value")));
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_main")));
    // Idle at Full is read-only.
    CHECK(subject_int("speed_flow_show_steppers") == 0);
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_minus")));
    CHECK_FALSE(shown(part(h, "speed", "speed_flow_plus")));

    // A print starting re-decides the box: steppers and measured readings.
    set_print_active(true);
    CHECK(subject_int("speed_flow_show_steppers") == 1);
    CHECK(shown(part(h, "speed", "speed_flow_minus")));
    CHECK(shown(part(h, "flow", "speed_flow_plus")));
    CHECK(shown(part(h, "speed", "speed_flow_full_measured")));

    h.resize(1, 1, 114, 113);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Cell));
    CHECK(shown(part(h, "speed", "speed_flow_measured_below")));
    CHECK(subject_text("speed_flow_speed_measured").find("mm/s") != std::string::npos);
    CHECK(subject_text("speed_flow_speed_text") == "100%");

    h.resize(1, 1, 234, 113);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Wide));
    CHECK(shown(part(h, "speed", "speed_flow_measured_right")));
    CHECK(shown(part(h, "flow", "speed_flow_measured_right")));

    set_print_active(false);
    CHECK(subject_int("speed_flow_show_steppers") == 0);
}

TEST_CASE_METHOD(SpeedFlowFixture,
                 "speed_flow: physical units swap the value only below Cell, where it fits",
                 "[widget_size][speed_flow]") {
    set_print_active(true);
    set_live(45, 300);
    set_physical_units(true);
    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());

    // The measured reading keeps its unit, so it needs more width than the percentage:
    // a half cell keeps the percentage rather than give up its rung.
    h.resize(1, 1, 55, 54);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Glance));
    CHECK(subject_text("speed_flow_speed_text") == "100%");
    h.resize(1, 1, 114, 54);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Strip));
    CHECK(subject_text("speed_flow_speed_text") == "100");

    // A strip wide enough for both readings swaps, units included.
    h.resize(1, 1, 233, 53);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Strip));
    CHECK(subject_text("speed_flow_speed_text") == "45 mm/s");
    CHECK(subject_text("speed_flow_flow_text").find("mm\xC2\xB3/s") != std::string::npos);

    // With room, the percentage stays primary whatever the setting.
    h.resize(1, 1, 114, 113);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Cell));
    CHECK(subject_text("speed_flow_speed_text") == "100%");

    // Idle never swaps.
    set_print_active(false);
    h.resize(1, 1, 233, 53);
    CHECK(subject_text("speed_flow_speed_text") == "100");
}

TEST_CASE_METHOD(SpeedFlowFixture,
                 "speed_flow: velocity ticks only reformat while a measured reading shows",
                 "[widget_size][speed_flow]") {
    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());
    h.resize(1, 1, 114, 113);
    REQUIRE(rung_subject() == static_cast<int>(SizeRung::Cell));
    drain(); // the observers' initial notifications
    const std::string idle_text = subject_text("speed_flow_speed_measured");

    set_live(77, 400); // idle: nothing measured is drawn
    CHECK(subject_text("speed_flow_speed_measured") == idle_text);

    set_print_active(true);
    set_live(78, 400);
    CHECK(subject_text("speed_flow_speed_measured") == "78 mm/s");
}

TEST_CASE_METHOD(
    SpeedFlowActionFixture,
    "speed_flow: speed steppers step 5 percent, flow 1 percent, never against the button",
    "[widget_size][speed_flow][actions]") {
    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());
    h.resize(1, 1, 234, 232);
    REQUIRE(subject_int("speed_flow_show_steppers") == 1);

    set_percentages(100, 100);
    tap(part(h, "speed", "speed_flow_plus"));
    CHECK(last_sent() == "M220 S105");
    tap(part(h, "speed", "speed_flow_minus"));
    CHECK(last_sent() == "M220 S95");
    tap(part(h, "flow", "speed_flow_plus"));
    CHECK(last_sent() == "M221 S101");
    tap(part(h, "flow", "speed_flow_minus"));
    CHECK(last_sent() == "M221 S99");

    // At either edge a step outward sends nothing.
    set_percentages(helix::tune::kSpeedMaxPct, helix::tune::kFlowMaxPct);
    sentinel();
    tap(part(h, "speed", "speed_flow_plus"));
    tap(part(h, "flow", "speed_flow_plus"));
    CHECK(last_sent() == "M220 S77");
    set_percentages(helix::tune::kSpeedMinPct, helix::tune::kFlowMinPct);
    tap(part(h, "speed", "speed_flow_minus"));
    tap(part(h, "flow", "speed_flow_minus"));
    CHECK(last_sent() == "M220 S77");

    // #2302: 30% set by another client steps from 30, not from the range's edge.
    set_percentages(30, 100);
    tap(part(h, "speed", "speed_flow_minus"));
    CHECK(last_sent() == "M220 S25");
    tap(part(h, "speed", "speed_flow_plus"));
    CHECK(last_sent() == "M220 S35");

    // Below the range, plus steps from where it is and minus never speeds the print up.
    set_percentages(5, 70);
    tap(part(h, "speed", "speed_flow_plus"));
    CHECK(last_sent() == "M220 S10");
    tap(part(h, "flow", "speed_flow_plus"));
    CHECK(last_sent() == "M221 S71");
    sentinel();
    tap(part(h, "speed", "speed_flow_minus"));
    tap(part(h, "flow", "speed_flow_minus"));
    CHECK(last_sent() == "M220 S77");
}

TEST_CASE_METHOD(SpeedFlowActionFixture,
                 "speed_flow: a stepper tap does not open the Tune overlay, a tile tap does",
                 "[widget_size][speed_flow][actions]") {
    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());
    h.resize(1, 1, 234, 232);
    set_percentages(100, 100);

    tap(part(h, "speed", "speed_flow_plus"));
    process_lvgl(50);
    CHECK_FALSE(get_print_tune_overlay().is_visible());

    tap(h.root());
    process_lvgl(500);
    CHECK(get_print_tune_overlay().is_visible());
}

TEST_CASE_METHOD(SpeedFlowActionFixture,
                 "speed_flow: a held value resets its axis and its release opens nothing",
                 "[widget_size][speed_flow][actions][tap_hold]") {
    // The overlay is a lazily created singleton an earlier case may have left
    // open; drop it so this case starts with none.
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(get_print_tune_overlay().is_visible());

    PanelWidgetHarness<SpeedFlowWidget> h(test_screen(), "speed_flow", state());
    h.resize(1, 1, 234, 232);
    set_percentages(130, 100);
    helix::ui::set_event_bubble_recursive(h.root());
    lv_obj_update_layout(test_screen());

    const auto centre = [](lv_obj_t* obj) {
        lv_area_t a;
        lv_obj_get_coords(obj, &a);
        return lv_point_t{(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
    };
    helix_test::ScopedPointerIndev finger;

    lv_obj_t* value = part(h, "speed", "speed_flow_full_value");
    lv_point_t p = centre(value);
    REQUIRE(lv_indev_search_obj(test_screen(), &p) == value);
    finger.press(p.x, p.y);
    finger.hold(finger.long_press_hold_ms());
    finger.release(p.x, p.y);
    process_lvgl(500);
    CHECK(last_sent() == "M220 S100");
    CHECK_FALSE(get_print_tune_overlay().is_visible());

    // A quick tap on a stepper steps, and stops short of the tile's tap.
    set_percentages(100, 100);
    lv_obj_t* plus = part(h, "speed", "speed_flow_plus");
    p = centre(plus);
    REQUIRE(lv_indev_search_obj(test_screen(), &p) == plus);
    finger.press(p.x, p.y);
    finger.release(p.x, p.y);
    process_lvgl(500);
    CHECK(last_sent() == "M220 S105");
    CHECK_FALSE(get_print_tune_overlay().is_visible());

    // Holding the flow value resets its own axis.
    lv_obj_send_event(part(h, "flow", "speed_flow_full_value"), LV_EVENT_LONG_PRESSED, nullptr);
    CHECK(last_sent() == "M221 S100");
}

TEST_CASE_METHOD(TuneFixture, "set_speed_percent and set_flow_percent send their G-code",
                 "[tune_controller][mock]") {
    const struct {
        bool flow;
        int value;
        const char* sent;
    } rows[] = {
        // A value outside the step range goes as is; S0 is never sent.
        {false, 120, "M220 S120"}, {false, 5, "M220 S5"}, {false, 250, "M220 S250"},
        {false, 0, "M220 S1"},     {true, -3, "M221 S1"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.flow, row.value);
        if (row.flow) {
            helix::tune::set_flow_percent(api.get(), row.value);
        } else {
            helix::tune::set_speed_percent(api.get(), row.value);
        }
        CHECK(last_sent() == row.sent);
    }
}

TEST_CASE("status_speed_flow_text shows override percentages or physical units",
          "[tune_controller][tune_units]") {
    SECTION("percent mode ignores the physical inputs") {
        auto text = helix::tune::status_speed_flow_text(false, 120, 95, 150, 500, 1.75);
        CHECK(text.speed == "120%");
        CHECK(text.flow == "95%");
    }
    SECTION("physical mode shows the measured speed as-is and the volumetric flow") {
        // The measured speed already carries the override; scaling it by
        // speed_pct again would read 216 here.
        auto text = helix::tune::status_speed_flow_text(true, 120, 95, 180, 500, 1.75);
        CHECK(text.speed == "180 mm/s");
        CHECK(text.flow == "12.0 mm\xC2\xB3/s");
        CHECK(helix::tune::status_speed_flow_text(true, 120, 95, 180, 500, 2.85).flow ==
              "31.9 mm\xC2\xB3/s");
    }
    SECTION("physical mode with the toolhead still reads zero") {
        auto text = helix::tune::status_speed_flow_text(true, 100, 100, 0, 0, 1.75);
        CHECK(text.speed == "0 mm/s");
        CHECK(text.flow == "0.0 mm\xC2\xB3/s");
    }
}

TEST_CASE_METHOD(TuneFixture, "set_pressure_advance sends a clamped SET_PRESSURE_ADVANCE",
                 "[tune_controller][pa_tune][mock]") {
    helix::tune::set_pressure_advance(api.get(), "extruder1", 0.0425f);
    REQUIRE(last_sent() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder1 ADVANCE=0.0425");
    helix::tune::set_pressure_advance(api.get(), "extruder", 9.0f);
    REQUIRE(last_sent() == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=2.0000");
}
