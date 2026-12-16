// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_sleep_report_wiring.h"

#include "app_globals.h"
#include "connection_state.h"
#include "display_manager.h"
#include "display_sleep_report.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "klippy_state.h"
#include "led/led_controller.h"
#include "observer_factory.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <string>

namespace helix {

namespace {

bool klippy_ready() {
    return lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) ==
           static_cast<int>(KlippyState::READY);
}

class DisplaySleepReportWiring {
  public:
    DisplaySleepReportWiring() : reporter_(ports()) {}

    void attach(::DisplayManager& display) {
        display.register_sleep_callback(
            [this](bool sleeping) { reporter_.on_display_sleep(sleeping); });
        auto& ps = get_printer_state();
        klippy_observer_ = ui::observe<int>(
            ps.network_state().get_klippy_state_subject(), this,
            [](DisplaySleepReportWiring* self, int state) {
                if (state == static_cast<int>(KlippyState::READY)) {
                    self->reporter_.on_klippy_ready();
                }
            },
            ps.get_subjects_lifetime());
    }

  private:
    static display_report::SleepReporter::Ports ports() {
        return {
            [](bool sleeping) -> std::string {
                IMoonrakerAPI* api = get_moonraker_api();
                if (api == nullptr) {
                    return {};
                }
                return sleeping ? display_report::sleep_gcode(api->hardware())
                                : display_report::wake_gcode(api->hardware());
            },
            [] {
                auto& ps = get_printer_state();
                // A macro started from elsewhere keeps Klipper's idle_timeout in Printing too.
                return job_holds_machine(ps.print_state().get_print_lifecycle()) ||
                       lv_subject_get_int(
                           ps.calibration_state().get_idle_timeout_printing_subject()) != 0;
            },
            [] {
                auto& leds = led::LedController::instance();
                const std::string light = leds.chamber_light();
                return !light.empty() && leds.device_state(light).power == led::PowerState::Off;
            },
            [] { return klippy_ready(); },
            [](const std::string& gcode) {
                IMoonrakerAPI* api = get_moonraker_api();
                IMoonrakerClient* client = get_moonraker_client();
                if (api == nullptr || client == nullptr ||
                    client->get_connection_state() != ConnectionState::CONNECTED) {
                    return false;
                }
                spdlog::info("[DisplaySleep] Reporting to firmware ({}): {}",
                             display_report::provider_name(api->hardware()), gcode);
                // Fire-and-forget: the callbacks only log and capture nothing.
                api->execute_gcode(
                    gcode, nullptr,
                    [](const MoonrakerError& err) {
                        spdlog::warn("[DisplaySleep] Firmware sleep report failed: {}",
                                     err.message);
                    },
                    0, /*silent=*/true, /*on_queued=*/nullptr, /*caller_surfaces_errors=*/false);
                return true;
            },
        };
    }

    display_report::SleepReporter reporter_;
    ObserverGuard klippy_observer_;
};

} // namespace

void wire_display_sleep_report(::DisplayManager& display) {
    // Lives for the process: the display's callback list reaches it.
    static DisplaySleepReportWiring wiring;
    wiring.attach(display);
}

} // namespace helix
