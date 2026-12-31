// SPDX-License-Identifier: GPL-3.0-or-later
#include "toolhead_homing.h"

#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "hv/json.hpp"

namespace helix {

namespace {

/// The status object @p name in a `printer.objects.query` reply, or nullptr.
const nlohmann::json* status_object(const nlohmann::json& response, const char* name) {
    const auto* result = json_util::find_member(response, "result");
    const auto* status = result ? json_util::find_member(*result, "status") : nullptr;
    return status ? json_util::find_member(*status, name) : nullptr;
}

/// Why the printer is not homed after a G28 it answered without an error, from the
/// `toolhead` and `load_cell_probe` status in @p response; empty when it is homed or the
/// answer does not say.
std::string unhomed_reason(const nlohmann::json& response) {
    const auto* toolhead = status_object(response, "toolhead");
    const auto axes =
        toolhead ? json_util::read_field<std::string>(*toolhead, "homed_axes") : std::nullopt;
    if (!axes || (axes->find('x') != std::string::npos && axes->find('y') != std::string::npos &&
                  axes->find('z') != std::string::npos)) {
        return {};
    }
    const auto* probe = status_object(response, "load_cell_probe");
    if (probe && json_util::read_field<bool>(*probe, "is_calibrated") == false) {
        return lv_tr("The printer's load cell is not calibrated, so Z cannot home. Calibrate it, "
                     "then try again.");
    }
    return lv_tr("The printer did not home every axis. Its console says why.");
}

MoonrakerError connection_gone() {
    MoonrakerError err;
    err.type = MoonrakerErrorType::CONNECTION_LOST;
    err.message = "IMoonrakerAPI unavailable";
    return err;
}

/// Runs @p then once the printer says every axis is homed. A homing macro can refuse with a
/// console message and still end without an error (Simple AF's does while the load cell is
/// uncalibrated). An unanswered query counts as homed: the G28 itself did succeed.
void proceed_if_homed(IMoonrakerAPI* api, AsyncLifetimeGuard& guard,
                      const helix::SharedCallback<void()>& then,
                      const helix::SharedCallback<void(const MoonrakerError&)>& on_error) {
    const auto proceed = [then] {
        // Restarts the ownership lapse, which a long homing macro would otherwise run out.
        get_printer_state().app_motion_activity().note_still_active();
        if (then) {
            then();
        }
    };
    api->get_client().send_jsonrpc(
        "printer.objects.query",
        nlohmann::json{{"objects",
                        {{"toolhead", nlohmann::json::array({"homed_axes"})},
                         {"load_cell_probe", nlohmann::json::array({"is_calibrated"})}}}},
        guard.bg_cb("ensure_homed_then::homed",
                    [proceed, on_error](const nlohmann::json& response) {
                        const std::string reason = unhomed_reason(response);
                        if (reason.empty()) {
                            spdlog::info("[ensure_homed_then] Homed, proceeding");
                            proceed();
                            return;
                        }
                        spdlog::warn("[ensure_homed_then] Not homed after G28: {}", reason);
                        if (on_error) {
                            MoonrakerError err;
                            err.type = MoonrakerErrorType::VALIDATION_ERROR;
                            err.message = reason;
                            on_error(err);
                        }
                    }),
        guard.bg_cb("ensure_homed_then::homed_unknown", [proceed](const MoonrakerError& err) {
            spdlog::warn("[ensure_homed_then] Could not read homed axes: {}", err.message);
            proceed();
        }));
}

} // namespace

bool toolhead_is_homed(const PrinterState& ps) {
    // get_homed_axes_subject() is non-const (it mirrors PrinterState's other
    // subject accessors, none of which are const), but this call only reads
    // the subject's string value and never mutates it, so the const_cast is
    // safe here despite @p ps being a const reference.
    //
    // Klipper reports homed_axes as a subset of "xyz". Anything short of all
    // three is not homed for our purposes: every caller needs full XYZ before
    // it can move the toolhead safely.
    const char* axes = lv_subject_get_string(
        const_cast<PrinterState&>(ps).motion_state().get_homed_axes_subject());
    if (axes == nullptr) {
        return false;
    }
    const std::string s(axes);
    return s.find('x') != std::string::npos && s.find('y') != std::string::npos &&
           s.find('z') != std::string::npos;
}

bool axis_is_homed(const PrinterState& ps, Axis axis) {
    // Same const_cast as toolhead_is_homed() directly above: the subject
    // accessors are all non-const, but this only reads the string value.
    const char* axes = lv_subject_get_string(
        const_cast<PrinterState&>(ps).motion_state().get_homed_axes_subject());
    if (axes == nullptr) {
        return false;
    }
    const char c = (axis == Axis::X) ? 'x' : (axis == Axis::Y) ? 'y' : 'z';
    return std::string(axes).find(c) != std::string::npos;
}

bool declares_z_home_position(const PrinterDiscovery& hw) {
    const auto& objects = hw.printer_objects();
    return std::any_of(objects.begin(), objects.end(), [](const std::string& name) {
        return name == "safe_z_home" || name == "homing_override";
    });
}

const char* homing_gcode(HomingPolicy policy, bool all_homed, bool z_home_declared) {
    switch (policy) {
    case HomingPolicy::IfNeeded:
        return all_homed ? nullptr : "G28";
    case HomingPolicy::Always:
        return "G28";
    case HomingPolicy::RehomeZ:
        // A bare G28 Z homes where the toolhead stands. Only a declared Z home
        // position (safe_z_home, homing_override) moves it over the bed first.
        return all_homed && z_home_declared ? "G28 Z" : "G28";
    }
    return "G28";
}

void ensure_homed_then(IMoonrakerAPI* api, AsyncLifetimeGuard& guard, std::function<void()> then,
                       std::function<void(const MoonrakerError&)> on_error, HomingPolicy policy) {
    const char* gcode = homing_gcode(policy, toolhead_is_homed(get_printer_state()),
                                     declares_z_home_position(get_printer_state().get_discovery()));
    if (gcode == nullptr) {
        spdlog::debug("[ensure_homed_then] Already homed, proceeding");
        if (then) {
            then();
        }
        return;
    }

    if (!api) {
        spdlog::error(
            "[ensure_homed_then] Homing needed and no IMoonrakerAPI available — cannot send G28");
        if (on_error) {
            on_error(connection_gone());
        }
        return;
    }

    spdlog::info("[ensure_homed_then] {}, sending {}",
                 policy == HomingPolicy::IfNeeded ? "Not fully homed" : "Homing required", gcode);

    // Capture the caller's error-reporting intent BEFORE on_error is moved into
    // the wrapper below. The wrapper is non-null for every call — including the
    // many that pass on_error == nullptr — so intent derived after the move
    // reads our own logging as a promise the caller never made, and silences
    // Klipper's `!!` broadcast for a G28 failure nobody else reports. See
    // include/rpc_error_policy.h.
    const bool caller_surfaces = (on_error != nullptr);

    // A homing macro can still be moving when G28 acks, so idle_timeout reads
    // "Printing" into the continuation. That episode is ours: without this the
    // motion guard refuses the continuation's move as an external operation.
    get_printer_state().app_motion_activity().note_episode_send();
    api->execute_gcode(
        gcode,
        guard.bg_cb("ensure_homed_then::g28_done",
                    [api, api_alive = api->lifetime_token(), &guard, then, on_error]() {
                        if (!api_alive.expired()) {
                            proceed_if_homed(api, guard, then, on_error);
                            return;
                        }
                        spdlog::warn("[ensure_homed_then] The printer connection closed while "
                                     "homing");
                        if (on_error) {
                            on_error(connection_gone());
                        }
                    }),
        guard.bg_cb("ensure_homed_then::g28_error",
                    [on_error](const MoonrakerError& err) {
                        spdlog::warn("[ensure_homed_then] G28 failed: {}", err.message);
                        if (on_error) {
                            on_error(err);
                        }
                    }),
        IMoonrakerAPI::kHomingTimeoutMs, /*silent=*/false,
        /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/caller_surfaces);
}

} // namespace helix
