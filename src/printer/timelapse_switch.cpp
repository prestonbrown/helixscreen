// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_switch.h"

#include "i_moonraker_sub_apis.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "pre_print_option.h"
#include "printer_composite_visibility_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <variant>

namespace helix::timelapse {
namespace {

/// The printer database's own option for the timelapse capability, when it is
/// one the firmware stores: its pre-start line writes the firmware's setting.
const PrePrintOption* firmware_option(PrinterState& state) {
    for (const auto& opt : state.profile_state().pre_print_option_set().options) {
        if (opt.capability_key() == "timelapse" &&
            std::holds_alternative<PrePrintStrategyPreStartGcode>(opt.strategy)) {
            return &opt;
        }
    }
    return nullptr;
}

} // namespace

void set_recording(IMoonrakerAPI& api, PrinterState& state, bool on,
                   IMoonrakerAPI::SuccessCallback on_done, IMoonrakerAPI::ErrorCallback on_error) {
    const auto owner = static_cast<TimelapseOwner>(
        lv_subject_get_int(state.composite_visibility_state().get_timelapse_owner_subject()));
    const PrePrintOption* opt =
        owner == TimelapseOwner::Firmware ? firmware_option(state) : nullptr;
    if (opt) {
        const std::string line = render_pre_start_gcode(*opt, on);
        spdlog::info("[Timelapse] Recording {} through the firmware: {}", on ? "on" : "off", line);
        // The firmware's status reports the stored setting back, and that
        // report is what moves every switch.
        api.execute_gcode(line, std::move(on_done), std::move(on_error));
        return;
    }
    if (owner == TimelapseOwner::Plugin) {
        spdlog::info("[Timelapse] Recording {} through the plugin", on ? "on" : "off");
        api.timelapse().set_timelapse_enabled(
            on,
            [&state, on, on_done = std::move(on_done)]() {
                // The plugin reports no change, so a write that succeeded is
                // the new setting.
                state.set_timelapse_default_enabled(on);
                if (on_done) {
                    on_done();
                }
            },
            std::move(on_error));
        return;
    }
    spdlog::warn("[Timelapse] Nothing on this printer records timelapses");
    if (on_error) {
        MoonrakerError err;
        err.type = MoonrakerErrorType::UNKNOWN;
        err.message_tag = TR_NOOP("This printer has no timelapse recording");
        err.message = lv_tr(err.message_tag);
        on_error(err);
    }
}

} // namespace helix::timelapse
