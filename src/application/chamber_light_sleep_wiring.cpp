// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "chamber_light_sleep_wiring.h"

#include "app_globals.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "led/chamber_light_sleep.h"
#include "led/led_controller.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

namespace helix {

namespace {

constexpr uint32_t kTickPeriodMs = 1000;

led::ChamberLightSleepFollower::Ports live_ports() {
    return {
        [] { return DisplaySettingsManager::instance().get_chamber_light_sleep(); },
        [] {
            return led::chamber_light_sleep_delay_sec(
                DisplaySettingsManager::instance().get_chamber_light_sleep_delay_index());
        },
        [] { return job_holds_machine(get_printer_state().print_state().get_print_lifecycle()); },
        [] { return led::LedController::instance().chamber_light(); },
        [](const std::string& id) { return led::LedController::instance().device_state(id).power; },
        [](const std::string& id, bool on) {
            led::LedController::instance().set_power({id}, on, /*silent=*/true);
        },
    };
}

} // namespace

void wire_chamber_light_sleep(DisplayManager& display) {
    // Lives for the process: the display's callback list and the LVGL timer both reach it,
    // and the timer dies with lv_deinit().
    static led::ChamberLightSleepFollower follower(live_ports());
    display.register_sleep_callback(
        [](bool sleeping) { follower.on_display_sleep(sleeping, lv_tick_get()); });
    lv_timer_create([](lv_timer_t*) { follower.tick(lv_tick_get()); }, kTickPeriodMs, nullptr);
}

} // namespace helix
