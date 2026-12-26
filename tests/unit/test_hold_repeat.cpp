// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_hold_repeat.cpp
 * @brief Hold-to-repeat: timing decisions, the shared LVGL binding, and the
 *        blocked-jog stop at panel level.
 *
 * The pure HoldRepeat tests run without LVGL on purpose: the unit-test
 * harness only executes one-shot timers, never the periodic lv_timer a real
 * hold runs on, so everything time-based is driven with explicit
 * elapsed-millisecond values through HoldRepeat::on_elapsed() and
 * HoldRepeatTimer::poll().
 */

#include "hold_repeat.h"
#include "hold_repeat_timer.h"
#include "printer_capabilities_state.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"

#include "../catch_amalgamated.hpp"

using helix::HoldRepeat;

// Panel level: jogs, limits and the hold repeat

#include "ui_nav_manager.h"
#include "ui_panel_motion.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "settings_manager.h"
#include "toolhead_homing.h"

#include <array>
#include <lvgl.h>
#include <string>
#include <vector>

namespace {

/// The motion panel on a homed, idle, Klipper-ready printer (X/Y 0..235, Z 0..250)
/// whose API writes to a mock client. Warning toasts are collected.
class MotionJogFixture : public LVGLUITestFixture {
  public:
    MotionJogFixture() {
        // The Z button distances come from SettingsManager; uninitialized, they read
        // as zero and clamp to the 0.01mm floor.
        SettingsManager::instance().init_subjects();
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
        REQUIRE(get_global_motion_panel().show(lv_screen_active()));
        drain();

        get_printer_state().update_from_status({{"toolhead",
                                                 {{"homed_axes", "xyz"},
                                                  {"axis_minimum", {0.0, 0.0, 0.0, 0.0}},
                                                  {"axis_maximum", {235.0, 235.0, 250.0, 0.0}}}}});
        // Processing these rewrites the position subjects, so cases seed positions after.
        get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
        lv_subject_set_int(get_printer_state().network_state().get_nav_buttons_enabled_subject(),
                           1);
        lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        drain();

        previous_api_ = get_moonraker_api();
        set_moonraker_api(&api);
        client.clear_gcode_script_history();
        helix::ui::set_test_notification_warning_hook(
            [this](const std::string& msg) { warnings.push_back(msg); });
    }

    ~MotionJogFixture() override {
        helix::ui::set_test_notification_warning_hook(nullptr);
        set_moonraker_api(previous_api_);
        drain();
        StaticPanelRegistry::instance().destroy_all();
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Commanded position, in hundredths of a millimeter.
    void set_position(char axis, int hundredths) {
        auto& motion = get_printer_state().motion_state();
        lv_subject_set_int(axis == 'x'   ? motion.get_gcode_position_x_subject()
                           : axis == 'y' ? motion.get_gcode_position_y_subject()
                                         : motion.get_gcode_position_z_subject(),
                           hundredths);
        drain();
    }

    lv_obj_t* button(const char* name) {
        lv_obj_t* found = lv_obj_find_by_name(panel.get_root(), name);
        REQUIRE(found != nullptr);
        return found;
    }

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPI api{client, get_printer_state()};
    MotionPanel& panel = get_global_motion_panel();
    std::vector<std::string> warnings;

  private:
    std::array<lv_obj_t*, kUiPanelCount> panels_{};
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(MotionJogFixture, "a Z jog blocked at the ceiling cancels the hold repeat",
                 "[motion][hold_repeat][xml]") {
    lv_obj_t* z_up = button("z_up_large");
    // Parked at the Z ceiling: any z_up jog clamps to zero.
    set_position('z', 25'000); // 250.00mm

    // Press arms the repeat (this is the XML pressed event's whole job).
    lv_obj_send_event(z_up, LV_EVENT_PRESSED, nullptr);
    REQUIRE(panel.jog_hold_timer().ticking());

    // Before the delay: no repeat, no jog attempt, no toast.
    CHECK_FALSE(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS - 1));
    CHECK(warnings.empty());

    // First repeat at the delay is the press's INITIAL jog: a fresh press
    // already at the limit warns every time, and the refusal stops the repeat.
    CHECK(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS));
    CHECK_FALSE(panel.jog_hold_timer().ticking());
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().find("Z is at its limit") != std::string::npos);
    CHECK(warnings.front().find("250.00mm") != std::string::npos);

    // Repeat ticks into the wall can never raise a toast (and none fire: the
    // refusal already stopped the timer).
    CHECK_FALSE(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS + HoldRepeat::kIntervalMs));
    CHECK(warnings.size() == 1);

    // The release click is swallowed (a repeat fired): no extra jog, no toast.
    lv_obj_send_event(z_up, LV_EVENT_RELEASED, nullptr);
    lv_obj_send_event(z_up, LV_EVENT_CLICKED, nullptr);
    CHECK(warnings.size() == 1);
    CHECK_FALSE(panel.jog_hold_timer().ticking());
}

TEST_CASE_METHOD(MotionJogFixture, "a hold that moves then hits the ceiling stops silently",
                 "[motion][limits][xml]") {
    lv_obj_t* z_up = button("z_up_large");

    // 5mm below the ceiling. The first tick (Coarse outer, 10mm) moves the remaining 5 as a silent
    // partial; the second is fully clamped and stops the repeat without a toast.
    set_position('z', 24'500); // 245.00mm

    lv_obj_send_event(z_up, LV_EVENT_PRESSED, nullptr);
    REQUIRE(panel.jog_hold_timer().ticking());

    // Partial first tick: moves 5 of the requested 10, no toast, keeps ticking.
    CHECK(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS));
    CHECK(panel.jog_hold_timer().ticking());
    CHECK(warnings.empty());

    // Repeat tick into the ceiling: fully clamped, stops the repeat, no toast.
    CHECK(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS + HoldRepeat::kIntervalMs));
    CHECK_FALSE(panel.jog_hold_timer().ticking());
    CHECK(warnings.empty());
}

TEST_CASE_METHOD(MotionJogFixture, "Z buttons disable at the ceiling and swap under bed_moves",
                 "[motion][limits][xml]") {
    lv_obj_t* up_large = button("z_up_large");
    lv_obj_t* up_small = button("z_up_small");
    lv_obj_t* down_large = button("z_down_large");

    set_position('z', 10'000); // 100.00mm
    CHECK_FALSE(lv_obj_has_state(up_large, LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(down_large, LV_STATE_DISABLED));

    // Reaching the max disables both up buttons; down still has room.
    set_position('z', 25'000); // 250.00mm
    CHECK(lv_obj_has_state(up_large, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(up_small, LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(down_large, LV_STATE_DISABLED));

    // A bed-moves printer swaps the direction each on-screen arrow drives, so
    // the disabled pair swaps with it.
    lv_subject_set_int(get_printer_state().capabilities_state().subject(Capability::BedMoves), 1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lv_obj_has_state(up_large, LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(down_large, LV_STATE_DISABLED));
}

TEST_CASE_METHOD(MotionJogFixture, "a coordinate tap sends one absolute single-axis move",
                 "[motion][coords][xml]") {
    // The setup reached the branch under test: Y homed with a known envelope,
    // so the tap dispatches immediately with no homing detour.
    REQUIRE(get_printer_state().motion_state().get_axis_bounds().has_y);
    REQUIRE(helix::axis_is_homed(get_printer_state(), helix::Axis::Y));

    panel.request_axis_target('y', 100.0);
    helix::ui::UpdateQueue::instance().drain();

    const auto& history = client.gcode_script_history();
    int move_lines = 0;
    std::string move;
    int homing_lines = 0;
    for (const auto& script : history) {
        if (script.find("G0 Y100") != std::string::npos) {
            ++move_lines;
            move = script;
        }
        if (script.find("G28") != std::string::npos) {
            ++homing_lines;
        }
    }
    REQUIRE(move_lines == 1);
    CHECK(homing_lines == 0);
    // Only Y is commanded: the other axes must not appear as G0 terms.
    CHECK(move.find(" X") == std::string::npos);
    CHECK(move.find(" Z") == std::string::npos);
}

TEST_CASE_METHOD(MotionJogFixture,
                 "a Z button disabled under a hold drops its pressed look and follows commanded Z",
                 "[motion][limits][xml]") {
    lv_obj_t* z_up = button("z_up_large");
    set_position('z', 24'500); // 245.00mm

    // A real finger sets PRESSED through the input device; the test sets it.
    lv_obj_add_state(z_up, LV_STATE_PRESSED);
    lv_obj_send_event(z_up, LV_EVENT_PRESSED, nullptr);
    REQUIRE(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS)); // moves the last 5mm

    // Any recompute before the head reports 250 reads commanded Z, so the up
    // buttons stay live even while the move toward the ceiling is in flight.
    lv_subject_set_int(get_printer_state().capabilities_state().subject(Capability::BedMoves), 1);
    lv_subject_set_int(get_printer_state().capabilities_state().subject(Capability::BedMoves), 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lv_obj_has_state(z_up, LV_STATE_DISABLED));

    // The head reaches the ceiling: the held button disables under the finger,
    // and the next tick's refusal clears the pressed look LVGL would keep.
    set_position('z', 25'000);
    REQUIRE(lv_obj_has_state(z_up, LV_STATE_DISABLED));
    CHECK(panel.jog_hold_timer().poll(HoldRepeat::DELAY_MS + HoldRepeat::kIntervalMs));
    CHECK_FALSE(panel.jog_hold_timer().ticking());
    CHECK_FALSE(lv_obj_has_state(z_up, LV_STATE_PRESSED));
}

TEST_CASE_METHOD(MotionJogFixture, "a diagonal along a wall moves the free axis without warning",
                 "[motion][limits][xml]") {
    set_position('x', 23'500); // X at max
    set_position('y', 10'000); // Y mid

    // NE: X is pinned, Y still moves, so the press is partial travel.
    panel.jog(helix::JogDirection::NE, 10.0f);
    CHECK(warnings.empty());

    // E: nothing can move, so the fresh press warns.
    panel.jog(helix::JogDirection::E, 10.0f);
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().find("X is at its limit (235.00mm)") != std::string::npos);
}
