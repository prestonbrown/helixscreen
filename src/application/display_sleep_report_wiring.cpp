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

#include <optional>
#include <string>

namespace helix {

bool printer_takes_gcode(PrinterState& state) {
    auto& net = state.network_state();
    return lv_subject_get_int(net.get_printer_connection_state_subject()) ==
               static_cast<int>(ConnectionState::CONNECTED) &&
           lv_subject_get_int(net.get_klippy_state_subject()) ==
               static_cast<int>(KlippyState::READY);
}

SleepReportFeed::SleepReportFeed(display_report::SleepReporter& reporter, PrinterState& state,
                                 const std::string& printer_id)
    : reporter_(reporter), state_(state), lifetime_(state.get_subjects_lifetime()) {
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
    }
}

namespace {

class DisplaySleepReportWiring {
  public:
    DisplaySleepReportWiring() : reporter_(ports()) {}

    void attach(::DisplayManager& display) {
        display.register_sleep_callback(
            [this](bool sleeping) { reporter_.on_display_sleep(sleeping); });
    }

    void bind(PrinterState& state, const std::string& printer_id) {
        feed_.reset();
        feed_.emplace(reporter_, state, printer_id);
    }

    [[nodiscard]] bool follows(PrinterState& state) const {
        return feed_ && feed_->follows(state);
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
            [] { return printer_takes_gcode(get_printer_state()); },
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
    std::optional<SleepReportFeed> feed_;
};

/// Lives for the process: the display's callback list reaches it.
DisplaySleepReportWiring& wiring() {
    static DisplaySleepReportWiring instance;
    return instance;
}

} // namespace

void wire_display_sleep_report(::DisplayManager& display) {
    wiring().attach(display);
}

void bind_display_sleep_report(PrinterState& state, const std::string& printer_id) {
    wiring().bind(state, printer_id);
}

bool display_sleep_report_follows(PrinterState& state) {
    return wiring().follows(state);
}

} // namespace helix
