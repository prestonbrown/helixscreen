// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_small_host.h"

#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "i_moonraker_api.h"
#include "i_moonraker_sub_apis.h"
#include "lvgl.h"
#include "memory_utils.h"
#include "moonraker_error.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_timelapse_state.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

namespace helix::timelapse {

namespace {

/// Under the active printer's config node, captured when a request starts so a
/// late answer never settles the printer switched to since.
std::string settled_path() {
    Config* config = Config::get_instance();
    return config->df() + "timelapse/autorender_settled";
}

void settle(const std::string& path) {
    Config* config = Config::get_instance();
    config->set<bool>(path, true);
    config->save();
}

bool job_holds_now() {
    return job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

} // namespace

size_t moonraker_host_kb(const PrinterDiscovery& hw, MoonrakerLocality locality) {
    if (hw.host_memory_kb() > 0) {
        return hw.host_memory_kb();
    }
    return locality == MoonrakerLocality::Local ? get_system_memory_info().total_kb : 0;
}

void note_autorender_choice() {
    settle(settled_path());
}

SmallHostAutorender::SmallHostAutorender() {
    auto& state = get_printer_state();
    lifecycle_observer_ = ui::observe_print_lifecycle(
        state.print_state().get_print_lifecycle_subject(), this,
        [](SmallHostAutorender* self, PrintState lifecycle) {
            const bool holds = job_holds_machine(lifecycle);
            if (self->had_job_ && !holds) {
                self->apply_to_printer(false);
            }
            self->had_job_ = holds;
        },
        state.get_subjects_lifetime());
}

void SmallHostAutorender::apply_to_printer(bool job_holds) {
    IMoonrakerAPI* api = get_moonraker_api();
    auto& state = get_printer_state();
    if (api == nullptr || !state.timelapse_state().recorder().has_capture_settings()) {
        return;
    }
    const MoonrakerLocality locality = state.moonraker_locality();
    apply(api->timelapse(), moonraker_host_kb(api->hardware(), locality),
          job_holds || job_holds_now(), locality == MoonrakerLocality::Local);
}

void SmallHostAutorender::apply(ITimelapseAPI& api, size_t host_kb, bool job_holds, bool on_host) {
    const std::string path = settled_path();
    const bool settled = Config::get_instance()->get<bool>(path, false);
    // Asked as if auto-render were on: a no here needs no settings read.
    if (autorender_step(host_kb, true, false, settled, job_holds, on_host) ==
        AutorenderStep::Nothing) {
        return;
    }
    api.get_timelapse_settings(
        lifetime_.bg_cb(
            "SmallHostAutorender::settings",
            [self = this, &api, path, host_kb](const TimelapseSettings& settings) {
                if (path != settled_path()) {
                    return;
                }
                switch (autorender_step(host_kb, settings.autorender, settings.autorender_locked,
                                        Config::get_instance()->get<bool>(path, false),
                                        job_holds_now(), true)) {
                case AutorenderStep::Nothing:
                    return;
                case AutorenderStep::Mark:
                    settle(path);
                    return;
                case AutorenderStep::TurnOff:
                    break;
                }
                spdlog::info("[Timelapse] {} MB printer: turning auto-render off", host_kb / 1024);
                api.set_timelapse_values(
                    {{"autorender", "False"}},
                    self->lifetime_.bg_cb(
                        "SmallHostAutorender::off",
                        [path]() {
                            settle(path);
                            publish_notification(
                                NoticeSeverity::INFO,
                                lv_tr("Auto-render video is now off: this printer is low on "
                                      "memory."));
                        }),
                    [](const MoonrakerError& err) {
                        spdlog::warn("[Timelapse] Auto-render not turned off: {}", err.message);
                    });
            }),
        [](const MoonrakerError& err) {
            spdlog::debug("[Timelapse] Settings unread, auto-render left alone: {}", err.message);
        });
}

SmallHostAutorender& small_host_autorender() {
    return lazy_global<SmallHostAutorender>("SmallHostAutorender");
}

} // namespace helix::timelapse
