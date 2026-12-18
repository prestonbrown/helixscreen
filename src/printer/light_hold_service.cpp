// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "light_hold_service.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "i_moonraker_api.h"
#include "klippy_state.h"
#include "led/led_controller.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_light_idle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/notify_tr.h"
#include "temperature_controller.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

namespace helix {

namespace {

constexpr const char* kRegistryName = "LightHoldService";

LightHoldService* g_light_hold_service = nullptr;

led::LedController& leds() {
    return led::LedController::instance();
}

void send_quiet(const std::string& gcode) {
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        api->execute_gcode(gcode, nullptr, nullptr, 0, /*silent=*/true);
    }
}

} // namespace

LightHoldService* get_light_hold_service() {
    return g_light_hold_service;
}

void set_light_hold_service(LightHoldService* service) {
    g_light_hold_service = service;
}

LightHoldService::LightHoldService(PrinterState& printer_state)
    : printer_state_(printer_state), hold_(hold_ports()), service_(service_ports()) {}

LightHoldService::~LightHoldService() {
    if (subjects_initialized_) {
        deinit_subjects();
        StaticSubjectRegistry::instance().unregister(kRegistryName);
    }
}

light_hold::LightHoldController::Ports LightHoldService::hold_ports() {
    return {
        [] { return leds().get_keep_light_after_failure(); },
        [this] { return job_holds_machine(printer_state_.print_state().get_print_lifecycle()); },
        [] { return leds().chamber_light(); },
        [](const std::string& id) { return leds().device_state(id).power; },
        [](const std::string& id) { leds().set_power({id}, true, /*silent=*/true); },
        [](const std::string& gcode) { send_quiet(gcode); },
        [] {
            IMoonrakerAPI* api = get_moonraker_api();
            return api != nullptr ? light_hold::hold_gcode(api->hardware()) : std::string();
        },
        [] {
            IMoonrakerAPI* api = get_moonraker_api();
            return api != nullptr ? light_hold::release_gcode(api->hardware()) : std::string();
        },
        [this](bool suspended) {
            printer_state_.light_idle_state().set_timer_suspended(suspended);
        },
        [this] { return printer_state_.light_idle_state().reading().user_disabled(); },
    };
}

ServiceMode::Ports LightHoldService::service_ports() {
    return {
        [this] { return printer_state_.print_state().get_print_lifecycle(); },
        [this] {
            return lv_subject_get_int(
                       printer_state_.network_state().get_nav_buttons_enabled_subject()) != 0;
        },
        [this] { hold_.hold(light_hold::Reason::Service); },
        [this] { hold_.release(light_hold::Reason::Service); },
        [] {
            IMoonrakerAPI* api = get_moonraker_api();
            TemperatureController* temps = get_temperature_controller();
            if (api == nullptr || temps == nullptr) {
                return;
            }
            for (const std::string& heater : api->hardware().heaters()) {
                temps->set_target(heater, 0.0, {.toast = false});
            }
        },
        [] {
            if (IMoonrakerAPI* api = get_moonraker_api()) {
                api->execute_gcode("M84", nullptr, [](const MoonrakerError& err) {
                    helix::notify_error_tr(TR_NOOP("Motors disable failed: {}"), err);
                });
            }
        },
        [this](bool active) {
            if (subjects_initialized_) {
                lv_subject_set_int(&service_mode_active_, active ? 1 : 0);
            }
        },
    };
}

void LightHoldService::init_subjects() {
    if (subjects_initialized_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(service_mode_active_, 0, "service_mode_active", subjects_);
    subjects_initialized_ = true;
    StaticSubjectRegistry::instance().register_deinit(kRegistryName,
                                                      [this]() { deinit_subjects(); });

    const SubjectLifetime lifetime = printer_state_.get_subjects_lifetime();
    // Immediate, so the previous state read beside it belongs to this transition; the
    // work itself runs after the notification.
    lifecycle_observer_ = ui::observe_print_lifecycle(
        printer_state_.print_state().get_print_lifecycle_subject(), this,
        [](LightHoldService* self, PrintState now) { self->on_lifecycle(now); }, lifetime,
        ui::Dispatch::Immediate);
    klippy_observer_ = ui::observe<int>(
        printer_state_.network_state().get_klippy_state_subject(), this,
        [](LightHoldService* self, int state) {
            self->hold_.on_klippy_state(static_cast<KlippyState>(state));
        },
        lifetime);
    led_state_observer_ = ui::observe<int>(
        leds().get_led_state_version_subject(), this,
        [](LightHoldService* self, int) { self->hold_.on_light_state(); },
        leds().get_subjects_lifetime());
}

void LightHoldService::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    lifecycle_observer_.reset();
    klippy_observer_.reset();
    led_state_observer_.reset();
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void LightHoldService::on_lifecycle(PrintState now) {
    const PrintState prev = printer_state_.print_state().get_print_lifecycle_prev();
    lifetime_.defer("LightHoldService::on_lifecycle", [this, prev, now]() {
        hold_.on_lifecycle(prev, now);
        service_.on_lifecycle(now);
    });
}

} // namespace helix
