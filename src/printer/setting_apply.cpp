// SPDX-License-Identifier: GPL-3.0-or-later

#include "setting_apply.h"

#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <map>

#include "hv/json.hpp"

namespace helix::settings_apply {

Route route_for(const SettingChange& change) {
    return change.live_gcode.empty() ? Route::Restart : Route::Live;
}

const char* saved_for_next_restart_message() {
    return TR_NOOP("Saved. It takes effect at the next Klipper restart.");
}

namespace {

Result result_of(Outcome outcome, Route route, std::string error = {}) {
    Result result;
    result.outcome = outcome;
    result.route = route;
    result.error = std::move(error);
    return result;
}

/// The readbacks' printer.objects.query parameters: each status object once, with the
/// fields asked of it.
nlohmann::json query_params(const std::vector<Readback>& readbacks) {
    std::map<std::string, std::vector<std::string>> fields;
    for (const auto& readback : readbacks) {
        auto& wanted = fields[readback.object];
        if (std::find(wanted.begin(), wanted.end(), readback.field) == wanted.end()) {
            wanted.push_back(readback.field);
        }
    }
    nlohmann::json objects = nlohmann::json::object();
    for (const auto& [object, names] : fields) {
        objects[object] = json_util::string_array(names);
    }
    return {{"objects", objects}};
}

/// Names the first readback the printer's status does not hold, or "" when it holds all.
std::string readback_mismatch(const nlohmann::json& response,
                              const std::vector<Readback>& readbacks) {
    const nlohmann::json* status = json_util::find_path(response, "result", "status");
    for (const auto& readback : readbacks) {
        const nlohmann::json* object =
            status ? json_util::find_member(*status, readback.object.c_str()) : nullptr;
        const auto reported =
            object ? json_util::read_field<double>(*object, readback.field.c_str()) : std::nullopt;
        if (!reported) {
            return readback.object + "." + readback.field + " is not reported";
        }
        if (std::fabs(*reported - readback.value) > readback.tolerance) {
            return fmt::format("{}.{} is {}, not {}", readback.object, readback.field, *reported,
                               readback.value);
        }
    }
    return {};
}

} // namespace

bool SettingApplier::apply(IMoonrakerAPI& api, SettingChange change, Done done) {
    if (busy_) {
        return false;
    }
    busy_ = true;
    const Route route = route_for(change);
    const auto token = lifetime_.token();
    auto shared = std::make_shared<const SettingChange>(std::move(change));
    spdlog::info("[SettingApply] [{}] {} edit(s), {}", shared->section, shared->edits.size(),
                 route == Route::Live ? "live" : "restart");

    auto on_error = [this, token, route, done](const std::string& error) {
        token.defer("SettingApplier::failed", [this, route, done, error]() {
            spdlog::warn("[SettingApply] Not applied: {}", error);
            finish(done, result_of(Outcome::Failed, route, error));
        });
    };

    if (route == Route::Restart) {
        editor_.safe_multi_edit(
            api, shared->section, shared->edits,
            [this, token, route, done]() {
                token.defer("SettingApplier::restarted", [this, route, done]() {
                    finish(done, result_of(Outcome::Applied, route));
                });
            },
            on_error, restart_timeout_ms_, shared->expected, system::RestartKind::Klipper);
        return true;
    }

    // Save first: a command sent ahead of a save that then fails would leave the printer
    // running a value the config does not hold.
    editor_.safe_multi_edit(
        api, shared->section, shared->edits,
        [this, &api, token, shared, done]() {
            token.defer("SettingApplier::saved",
                        [this, &api, shared, done]() { send_live_command(api, shared, done); });
        },
        on_error, restart_timeout_ms_, {}, system::RestartKind::None);
    return true;
}

void SettingApplier::send_live_command(IMoonrakerAPI& api,
                                       std::shared_ptr<const SettingChange> change, Done done) {
    const auto token = lifetime_.token();
    spdlog::info("[SettingApply] {}", change->live_gcode);
    api.execute_gcode(
        change->live_gcode,
        [this, &api, token, change, done]() {
            token.defer("SettingApplier::sent", [this, &api, change, done]() {
                if (change->readbacks.empty()) {
                    finish(done, result_of(Outcome::Applied, Route::Live));
                    return;
                }
                read_back(api, change, done);
            });
        },
        [this, token, done](const MoonrakerError& err) {
            token.defer("SettingApplier::refused", [this, done, message = err.message]() {
                // The file holds the value and the next restart reads it: nothing is undone.
                spdlog::warn("[SettingApply] Saved, but the printer refused it now: {}", message);
                finish(done, result_of(Outcome::SavedForNextRestart, Route::Live, message));
            });
        },
        0, false, nullptr, /*caller_surfaces_errors=*/false);
}

void SettingApplier::read_back(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> change,
                               Done done) {
    const auto token = lifetime_.token();
    api.get_client().send_jsonrpc(
        "printer.objects.query", query_params(change->readbacks),
        [this, token, change, done](const nlohmann::json& response) {
            token.defer("SettingApplier::read_back", [this, change, done, response]() {
                const std::string mismatch = readback_mismatch(response, change->readbacks);
                if (mismatch.empty()) {
                    finish(done, result_of(Outcome::Applied, Route::Live));
                    return;
                }
                spdlog::warn("[SettingApply] Saved, but {}", mismatch);
                finish(done, result_of(Outcome::SavedForNextRestart, Route::Live, mismatch));
            });
        },
        [this, token, done](const MoonrakerError& err) {
            token.defer("SettingApplier::read_back_failed", [this, done, message = err.message]() {
                spdlog::warn("[SettingApply] Saved, but the value could not be read back: {}",
                             message);
                finish(done, result_of(Outcome::SavedForNextRestart, Route::Live, message));
            });
        },
        0, /*silent=*/true);
}

void SettingApplier::finish(Done done, Result result) {
    busy_ = false;
    if (done) {
        done(result);
    }
}

} // namespace helix::settings_apply
