// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/light_hold.h"

#include "klippy_state.h"
#include "printer_discovery.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace helix::light_hold {

using led::PowerState;

namespace {

/// One firmware that switches the light by itself. Empty strings where it has no
/// such command.
struct Provider {
    const char* name;
    bool (*detect)(const PrinterDiscovery& hw);
    /// Suspends the firmware's idle light timer for the Klipper session.
    const char* hold_gcode;
    /// Gives the timer back. May switch the light on.
    const char* release_gcode;
    /// Reports that the display went to sleep. May switch the light off.
    const char* display_sleep_gcode;
    /// Reports that the display woke. May switch the light on.
    const char* display_wake_gcode;
    /// The firmware's idle light timer, as the Chamber Light picker drives it. Empty
    /// idle_status_object means the firmware has none.
    const char* idle_status_object;
    const char* idle_set_timeout_gcode_prefix;
    const char* idle_enable_gcode;
    const char* idle_disable_gcode;
};

bool has_object(const PrinterDiscovery& hw, const char* name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

// Jacob10383's K2 community firmware: extras/led_idle_manager.py switches the light
// off 300 s after the last user command whenever print_stats is not "printing", so a
// paused or failed print counts as idle. LED_IDLE_MANAGER_OFF disables it for the
// session and leaves the light as it is; LED_IDLE_MANAGER_ON re-enables it and
// switches the light on when no print is running. Its `timeout` (seconds) and `enabled`
// status fields are what the picker reads; SET_LED_IDLE_MANAGER TIMEOUT=<s> and ENABLE=0|1
// write them and the firmware persists both. The _OFF/_ON pair above flips `enabled`
// too, so a reading taken while the hold has the timer suspended is not the user's.
bool detect_led_idle_manager(const PrinterDiscovery& hw) {
    return has_object(hw, "led_idle_manager");
}

bool has_object_prefix(const PrinterDiscovery& hw, const char* prefix) {
    const auto& objects = hw.printer_objects();
    return std::any_of(objects.begin(), objects.end(),
                       [prefix](const std::string& o) { return o.rfind(prefix, 0) == 0; });
}

// QIDI stock firmware (Q2 and its siblings). gcode_macro SMART_STATUS stores the
// screen state and raises the "ui:sleep" event. Two modules listen: smart_output_pin's
// caselight switches the chamber light off on SCREEN=0 unless a print needs it (AI
// detection or timelapse), and on with SCREEN=1; neopixel switches the status strip
// off on SCREEN=0 while idle. Both leave the light alone in QIDI's manual light mode.
// It has no idle timer: the light goes off only on a sleep report.
// The macro alone is not enough: without smart_output_pin nothing listens.
bool detect_qidi_smart_status(const PrinterDiscovery& hw) {
    return hw.has_macro("SMART_STATUS") && has_object_prefix(hw, "smart_output_pin ");
}

const Provider kProviders[] = {
    {"led_idle_manager", detect_led_idle_manager, "LED_IDLE_MANAGER_OFF", "LED_IDLE_MANAGER_ON", "",
     "", "led_idle_manager", "SET_LED_IDLE_MANAGER TIMEOUT=", "SET_LED_IDLE_MANAGER ENABLE=1",
     "SET_LED_IDLE_MANAGER ENABLE=0"},
    {"QIDI SMART_STATUS", detect_qidi_smart_status, "", "", "SMART_STATUS SCREEN=0",
     "SMART_STATUS SCREEN=1", "", "", "", ""},
};

const Provider* match(const PrinterDiscovery& hw) {
    for (const auto& p : kProviders) {
        if (p.detect(hw)) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

std::string hold_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->hold_gcode : "";
}

std::string release_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->release_gcode : "";
}

std::string display_sleep_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->display_sleep_gcode : "";
}

std::string display_wake_gcode(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->display_wake_gcode : "";
}

std::optional<IdleTimer> idle_timer(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    if (p == nullptr || p->idle_status_object[0] == '\0') {
        return std::nullopt;
    }
    return IdleTimer{p->idle_status_object, p->idle_set_timeout_gcode_prefix, p->idle_enable_gcode,
                     p->idle_disable_gcode};
}

std::string provider_name(const PrinterDiscovery& hw) {
    const Provider* p = match(hw);
    return p != nullptr ? p->name : "";
}

Trigger lifecycle_trigger(PrintState prev, PrintState now) {
    if (prev == now) {
        return Trigger::None;
    }
    if (now == PrintState::Preparing || now == PrintState::Printing) {
        return Trigger::Release;
    }
    const bool stopped =
        now == PrintState::Paused || now == PrintState::Error || now == PrintState::Cancelled;
    return stopped && job_holds_machine(prev) ? Trigger::Hold : Trigger::None;
}

LightHoldController::LightHoldController(Ports ports) : ports_(std::move(ports)) {}

void LightHoldController::on_lifecycle(PrintState prev, PrintState now) {
    switch (lifecycle_trigger(prev, now)) {
    case Trigger::Hold:
        if (ports_.enabled()) {
            hold(Reason::Failure);
        }
        break;
    case Trigger::Release:
        if (held()) {
            spdlog::info("[LightHold] A print is starting; releasing {}", held_light_);
        }
        failure_held_ = false;
        service_held_ = false;
        // While printing the firmware's resume command cannot switch the light on. With
        // the setting on it goes out whether or not this session suspended the timer,
        // since a suspend outlives a Moonraker restart or this app's.
        if (now == PrintState::Printing && (firmware_suspended_ || ports_.enabled())) {
            set_firmware_suspended(false);
            send_release();
        }
        break;
    case Trigger::None:
        break;
    }
}

void LightHoldController::on_klippy_state(KlippyState state) {
    if (state == KlippyState::SHUTDOWN || state == KlippyState::ERROR) {
        if (!failure_held_ && ports_.enabled() && ports_.job_active()) {
            hold(Reason::Failure);
        }
        return;
    }
    if (state == KlippyState::READY && held()) {
        spdlog::info("[LightHold] Klipper ready; holding {} again", held_light_);
        assert_hold();
    }
}

void LightHoldController::on_light_state() {
    if (held()) {
        const PowerState p = ports_.power(held_light_);
        if (p == PowerState::On) {
            seen_on_ = true;
        } else if (p == PowerState::Off && seen_on_) {
            spdlog::info("[LightHold] {} was switched off; ending the hold", held_light_);
            failure_held_ = false;
            service_held_ = false;
            // The firmware's resume command would switch the light straight back on, so
            // the suspend stays until the light is on again or a print runs.
        }
        return;
    }
    if (firmware_suspended_ && !held_light_.empty() &&
        ports_.power(held_light_) == PowerState::On) {
        release_firmware();
    }
}

void LightHoldController::on_setting_changed() {
    if (failure_held_ && !ports_.enabled()) {
        release(Reason::Failure);
    }
}

void LightHoldController::hold(Reason reason) {
    bool& flag = reason == Reason::Service ? service_held_ : failure_held_;
    if (flag) {
        return;
    }
    if (held()) {
        flag = true;
        return;
    }
    const std::string light = ports_.light();
    if (light.empty()) {
        return;
    }
    spdlog::info("[LightHold] Holding {} on ({})", light,
                 reason == Reason::Service ? "service mode" : "print stopped");
    flag = true;
    held_light_ = light;
    assert_hold();
}

void LightHoldController::release(Reason reason) {
    bool& flag = reason == Reason::Service ? service_held_ : failure_held_;
    if (!flag) {
        return;
    }
    flag = false;
    if (held()) {
        return;
    }
    spdlog::info("[LightHold] Releasing {}", held_light_);
    release_firmware();
}

void LightHoldController::before_disconnect() {
    release_firmware();
}

void LightHoldController::assert_hold() {
    seen_on_ = false;
    if (const std::string g = ports_.hold_gcode(); !g.empty()) {
        ports_.send_gcode(g);
        set_firmware_suspended(true);
    }
    if (ports_.power(held_light_) == PowerState::On) {
        seen_on_ = true;
    } else {
        ports_.switch_on(held_light_);
    }
}

void LightHoldController::release_firmware() {
    if (!firmware_suspended_) {
        return;
    }
    set_firmware_suspended(false);
    send_release();
}

void LightHoldController::send_release() {
    // The resume command re-enables the timer, which would undo a Never the user picked.
    if (ports_.timer_user_disabled && ports_.timer_user_disabled()) {
        return;
    }
    if (const std::string g = ports_.release_gcode(); !g.empty()) {
        ports_.send_gcode(g);
    }
}

void LightHoldController::set_firmware_suspended(bool suspended) {
    firmware_suspended_ = suspended;
    if (ports_.on_timer_suspended) {
        ports_.on_timer_suspended(suspended);
    }
}

SleepReporter::SleepReporter(Ports ports) : ports_(std::move(ports)) {}

void SleepReporter::on_display_sleep(bool sleeping) {
    display_asleep_ = sleeping;
    if (!sleeping) {
        report_wake();
        return;
    }
    if (firmware_dark_ || ports_.printer_busy() || ports_.light_held() || ports_.light_off() ||
        !ports_.klippy_ready()) {
        return;
    }
    const std::string gcode = ports_.gcode(true);
    if (!gcode.empty() && ports_.send(gcode)) {
        firmware_dark_ = true;
    }
}

void SleepReporter::on_printer_ready() {
    if (!display_asleep_) {
        report_wake();
    }
}

void SleepReporter::on_printer_changed(const std::string& printer_id) {
    if (printer_id != printer_id_) {
        firmware_dark_ = false;
        printer_id_ = printer_id;
    }
}

void SleepReporter::report_wake() {
    if (!firmware_dark_ || !ports_.klippy_ready()) {
        return;
    }
    const std::string gcode = ports_.gcode(false);
    // No wake G-code yet: discovery has not named the printer's firmware. The wake
    // stays owed until it has.
    if (!gcode.empty() && ports_.send(gcode)) {
        firmware_dark_ = false;
    }
}

} // namespace helix::light_hold
