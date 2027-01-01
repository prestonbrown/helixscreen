// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "chamber_light_sleep_wiring.h"

#include "app_globals.h"
#include "config.h"
#include "connection_state.h"
#include "core/observer_factory.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "led/chamber_light_sleep.h"
#include "led/led_controller.h"
#include "led/light_hold.h"
#include "light_hold_service.h"
#include "lvgl.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <utility>

#include "hv/json.hpp"

namespace helix {

namespace {

bool light_held() {
    const LightHoldService* hold = get_light_hold_service();
    return hold != nullptr && hold->light_held();
}

bool printer_busy() {
    auto& ps = get_printer_state();
    // A macro started from elsewhere keeps Klipper's idle_timeout in Printing too.
    return job_holds_machine(ps.print_state().get_print_lifecycle()) ||
           lv_subject_get_int(ps.calibration_state().get_idle_timeout_printing_subject()) != 0;
}

bool takes_gcode_now() {
    return printer_takes_gcode(get_printer_state());
}

bool heating() {
    auto& temps = get_printer_state().temperature_state();
    if (lv_subject_get_int(temps.get_bed_target_subject()) > 0 ||
        lv_subject_get_int(temps.get_chamber_target_subject()) > 0) {
        return true;
    }
    const auto& nozzles = temps.extruders();
    return std::any_of(nozzles.begin(), nozzles.end(),
                       [](const auto& nozzle) { return nozzle.second.target > 0.0f; });
}

bool chamber_light_off() {
    auto& leds = led::LedController::instance();
    const std::string light = leds.chamber_light();
    return !light.empty() && leds.device_state(light).power == led::PowerState::Off;
}

/// Per printer: the light switched off for sleep and not given back yet, with its look.
constexpr const char* kOwedLightPath = "leds/sleep_owed";

void save_owed_light(const std::string& light, const led::LightLook& look) {
    Config* cfg = Config::get_instance();
    nlohmann::json owed;
    if (!light.empty()) {
        json_util::ObjectBuilder builder;
        builder.add("light", light);
        if (look.has_color) {
            builder.add("r", look.r).add("g", look.g).add("b", look.b).add("w", look.w);
        }
        builder.add_strings("effects", look.effects);
        owed = builder.build();
    }
    cfg->set(cfg->df() + kOwedLightPath, owed);
    cfg->save();
}

/// The firmware's own sleep handling (light_hold::SleepReporter) and the follower with its
/// one-shot LVGL timer, which exists only from the screen leaving use until it returns or
/// the light goes off, so a screen in use wakes the main loop for nothing.
class ChamberLightSleepWiring {
  public:
    ChamberLightSleepWiring() : reporter_(reporter_ports()), follower_(ports()) {}

    void attach(DisplayManager& display) {
        // The firmware is told first. The follower reads the light's power as Klipper
        // last reported it, so on a wake it can also switch on a light the firmware is
        // already switching on: both ask for on, which is harmless.
        display.register_sleep_callback(
            [this](bool sleeping) { reporter_.on_display_sleep(sleeping); });
        display.register_screen_in_use_callback(
            [this](bool in_use) { follower_.on_screen_in_use(in_use); });
        auto& settings = DisplaySettingsManager::instance();
        if (settings.are_subjects_initialized()) {
            setting_observer_ = ui::observe<int>(
                settings.subject_chamber_light_sleep(), this,
                [](ChamberLightSleepWiring* self, int) { self->follower_.on_setting_changed(); },
                settings.get_subjects_lifetime());
        }
    }

    void bind(PrinterState& state, const std::string& printer_id) {
        feed_.reset();
        bound_config_ = Config::get_instance()->df();
        owe_saved_light();
        feed_.emplace(reporter_, state, printer_id, [this] { follower_.on_printer_update(); });
        auto& leds = led::LedController::instance();
        light_state_observer_ = ui::observe<int>(
            leds.get_led_state_version_subject(), this,
            [](ChamberLightSleepWiring* self, int) { self->follower_.on_printer_update(); },
            leds.get_subjects_lifetime());
    }

    [[nodiscard]] bool follows(PrinterState& state) const {
        return feed_ && feed_->follows(state);
    }

  private:
    void owe_saved_light() {
        Config* cfg = Config::get_instance();
        const nlohmann::json* owed = cfg->try_get_json(cfg->df() + kOwedLightPath);
        std::string light;
        led::LightLook look;
        if (owed != nullptr && owed->is_object()) {
            light = json_util::safe_string(*owed, "light");
            look.has_color = json_util::find_member(*owed, "w") != nullptr;
            look.r = json_util::safe_double(*owed, "r");
            look.g = json_util::safe_double(*owed, "g");
            look.b = json_util::safe_double(*owed, "b");
            look.w = json_util::safe_double(*owed, "w");
            look.effects = cfg->get_string_array(cfg->df() + kOwedLightPath + "/effects");
        }
        follower_.owe(light, look);
    }

    static light_hold::SleepReporter::Ports reporter_ports() {
        return {
            [](bool sleeping) -> std::string {
                IMoonrakerAPI* api = get_moonraker_api();
                if (api == nullptr) {
                    return {};
                }
                return sleeping ? light_hold::display_sleep_gcode(api->hardware())
                                : light_hold::display_wake_gcode(api->hardware());
            },
            // Told once per sleep, so a heat soak keeps the firmware's light on until the next.
            [] { return printer_busy() || heating(); },
            [] { return light_held(); },
            [] { return chamber_light_off(); },
            [] { return takes_gcode_now(); },
            [](const std::string& gcode) {
                IMoonrakerAPI* api = get_moonraker_api();
                IMoonrakerClient* client = get_moonraker_client();
                if (api == nullptr || client == nullptr ||
                    client->get_connection_state() != ConnectionState::CONNECTED) {
                    return false;
                }
                spdlog::info("[ChamberLightSleep] Reporting to firmware ({}): {}",
                             light_hold::provider_name(api->hardware()), gcode);
                // Fire-and-forget: the callbacks only log and capture nothing.
                api->execute_gcode(
                    gcode, nullptr,
                    [](const MoonrakerError& err) {
                        spdlog::warn("[ChamberLightSleep] Firmware sleep report failed: {}",
                                     err.message);
                    },
                    0, /*silent=*/true, /*on_queued=*/nullptr,
                    /*caller_surfaces_errors=*/false);
                return true;
            },
        };
    }

    led::ChamberLightSleepFollower::Ports ports() {
        auto leds = []() -> led::LedController& { return led::LedController::instance(); };
        return {
            [] { return DisplaySettingsManager::instance().get_chamber_light_sleep(); },
            [] {
                return led::chamber_light_sleep_delay_sec(
                    DisplaySettingsManager::instance().get_chamber_light_sleep_delay_index());
            },
            // A printer that takes no command cannot switch the light yet either.
            [] { return printer_busy() || !takes_gcode_now(); },
            [] { return heating(); },
            [] { return light_held(); },
            [leds] { return leds().chamber_light(); },
            [leds](const std::string& id) { return leds().device_state(id).power; },
            // Between a printer switch and the next bind() the owed light is the other printer's.
            [this] { return takes_gcode_now() && Config::get_instance()->df() == bound_config_; },
            [leds](const std::string& id) { return leds().capture_look(id); },
            [leds](const std::string& id) {
                leds().set_power({id}, false, /*silent=*/true, /*fade=*/true);
            },
            [leds](const std::string& id, const led::LightLook& look, bool fade) {
                leds().restore_look(id, look, /*silent=*/true, fade);
            },
            &save_owed_light,
            [this](uint32_t delay_ms) {
                cancel_timer();
                timer_ = lv_timer_create(&ChamberLightSleepWiring::on_timer, delay_ms, this);
                lv_timer_set_repeat_count(timer_, 1);
            },
            [this] { cancel_timer(); },
        };
    }

    void cancel_timer() {
        if (timer_ != nullptr) {
            lv_timer_delete(timer_);
            timer_ = nullptr;
        }
    }

    static void on_timer(lv_timer_t* t) {
        auto* self = static_cast<ChamberLightSleepWiring*>(lv_timer_get_user_data(t));
        // A one-shot deletes itself after this callback.
        self->timer_ = nullptr;
        self->follower_.fire();
    }

    light_hold::SleepReporter reporter_;
    led::ChamberLightSleepFollower follower_;
    lv_timer_t* timer_ = nullptr;
    std::string bound_config_; ///< config path of the printer last bound
    ObserverGuard setting_observer_;
    ObserverGuard light_state_observer_;
    std::optional<SleepReportFeed> feed_;
};

/// Lives for the process: the display's callback list reaches it, and the timer dies
/// with lv_deinit().
ChamberLightSleepWiring& wiring() {
    static ChamberLightSleepWiring instance;
    return instance;
}

} // namespace

bool printer_takes_gcode(PrinterState& state) {
    return state.network_state().takes_gcode();
}

SleepReportFeed::SleepReportFeed(light_hold::SleepReporter& reporter, PrinterState& state,
                                 const std::string& printer_id, std::function<void()> on_ready)
    : reporter_(reporter), state_(state), on_ready_(std::move(on_ready)),
      lifetime_(state.get_subjects_lifetime()) {
    reporter_.on_printer_changed(printer_id);
    // Both observers fire once on registration, which pays a wake owed to this printer.
    auto& net = state.network_state();
    klippy_observer_ = ui::observe<int>(
        net.get_klippy_state_subject(), this, [](SleepReportFeed* self, int) { self->on_change(); },
        state.get_subjects_lifetime());
    connection_observer_ = ui::observe<int>(
        net.get_printer_connection_state_subject(), this,
        [](SleepReportFeed* self, int) { self->on_change(); }, state.get_subjects_lifetime());
}

bool SleepReportFeed::follows(PrinterState& state) const {
    return &state == &state_ && lifetime_ == state.get_subjects_lifetime() && lifetime_ &&
           *lifetime_;
}

void SleepReportFeed::on_change() {
    // A change queued before the session's subjects went away arrives after them.
    if (!lifetime_ || !*lifetime_) {
        return;
    }
    if (printer_takes_gcode(state_)) {
        reporter_.on_printer_ready();
        if (on_ready_) {
            on_ready_();
        }
    }
}

void wire_chamber_light_sleep(DisplayManager& display) {
    wiring().attach(display);
}

void bind_chamber_light_sleep(PrinterState& state, const std::string& printer_id) {
    wiring().bind(state, printer_id);
}

bool chamber_light_sleep_follows(PrinterState& state) {
    return wiring().follows(state);
}

} // namespace helix
