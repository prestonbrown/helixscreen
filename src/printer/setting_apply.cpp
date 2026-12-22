// SPDX-License-Identifier: GPL-3.0-or-later

#include "setting_apply.h"

#include "app_globals.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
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

/// Whether a calibration has staged a value this change would meet at the next SAVE_CONFIG.
bool staged_clash(const SettingChange& change, const nlohmann::json& items) {
    const nlohmann::json* staged = json_util::find_object(items, change.section.c_str());
    if (!staged || staged->empty()) {
        return false;
    }
    if (change.any_staged_blocks) {
        return true;
    }
    return std::any_of(change.edits.begin(), change.edits.end(),
                       [&](const system::ConfigEdit& e) { return staged->contains(e.key); });
}

/// What configfile.settings must hold after the restart: the change's own list, or the values
/// its edits write.
std::vector<system::ExpectedSetting> expected_after_restart(const SettingChange& change) {
    if (!change.expected.empty()) {
        return change.expected;
    }
    std::vector<system::ExpectedSetting> expected;
    for (const auto& e : change.edits) {
        if (e.type == system::ConfigEdit::Type::ADD_KEY ||
            e.type == system::ConfigEdit::Type::SET_VALUE) {
            expected.push_back({change.section, e.key, e.value});
        }
    }
    return expected;
}

bool klippy_ready() {
    return lv_subject_get_int(get_printer_state().network_state().get_klippy_state_subject()) ==
           static_cast<int>(KlippyState::READY);
}

/// The reason a running job refuses a live change, or nullptr.
const char* job_refusal() {
    return job_holds_machine(get_printer_state().print_state().get_print_lifecycle())
               ? TR_NOOP("Can't change this while a print is running.")
               : nullptr;
}

/// Why a change cannot go out now, or nullptr: Klipper must be ready, and no job may hold
/// the machine.
const char* blocked_now() {
    if (!klippy_ready()) {
        return TR_NOOP("Klipper is not ready.");
    }
    return job_refusal();
}

} // namespace

bool SettingApplier::apply(IMoonrakerAPI& api, SettingChange change, Done done) {
    if (busy_) {
        return false;
    }
    busy_ = true;
    const Route route = route_for(change);
    const auto token = lifetime_.token();
    asked_through_ = get_moonraker_api();
    // Nothing can be saved or sent while Klipper is down.
    if (!klippy_ready()) {
        token.defer("SettingApplier::not_ready", [this, route, done]() {
            spdlog::warn("[SettingApply] Not applied: Klipper is not ready");
            finish(done,
                   result_of(Outcome::Failed, route, lv_tr(TR_NOOP("Klipper is not ready."))));
        });
        return true;
    }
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
        run_restart(api, shared, done);
        return true;
    }
    if (const char* held = job_refusal()) {
        token.defer("SettingApplier::job", [this, done, held]() {
            spdlog::warn("[SettingApply] Not applied: {}", held);
            finish(done, result_of(Outcome::Failed, Route::Live, lv_tr(held)));
        });
        return true;
    }

    // Klipper reads a regular definition over a SAVE_CONFIG one, so that block never needs
    // the restart route. A calibration's staged values do: they would win at the next
    // SAVE_CONFIG, and only a restart drops them.
    api.advanced().get_save_config_pending_items(
        [this, &api, token, shared, done](const nlohmann::json& items) {
            token.defer("SettingApplier::staged", [this, &api, shared, done, items]() {
                continue_live(api, shared, done, staged_clash(*shared, items));
            });
        },
        [this, token, done](const MoonrakerError& err) {
            token.defer("SettingApplier::staged_unknown", [this, done, message = err.message]() {
                // Not knowing what is staged is not a reason to save over it.
                spdlog::warn("[SettingApply] Could not read the staged values: {}", message);
                finish(done, result_of(Outcome::Failed, Route::Live,
                                       lv_tr(TR_NOOP("Could not check for unsaved calibration "
                                                     "results. Try again."))));
            });
        });
    return true;
}

void SettingApplier::continue_live(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> shared,
                                   Done done, bool clash) {
    if (!clash) {
        save_then_apply(api, shared, done);
        return;
    }
    if (!shared->restart_confirmed) {
        spdlog::info("[SettingApply] [{}] has staged values: a restart is needed", shared->section);
        finish(done, result_of(shared->can_ask_to_restart ? Outcome::NeedsRestart : Outcome::Failed,
                               Route::Restart,
                               lv_tr(TR_NOOP("Calibration results are waiting to be saved; "
                                             "saving this restarts Klipper."))));
        return;
    }
    auto restarting = std::make_shared<SettingChange>(*shared);
    restarting->live_gcode.clear();
    run_restart(api, restarting, done);
}

void SettingApplier::run_restart(IMoonrakerAPI& api, std::shared_ptr<const SettingChange> shared,
                                 Done done) {
    const auto token = lifetime_.token();
    auto on_error = [this, token, done](const std::string& error) {
        token.defer("SettingApplier::failed", [this, done, error]() {
            // The edit is on disk and the restart never happened: the next one loads it.
            const bool saved = error == system::kSavedWithoutRestartError;
            spdlog::warn("[SettingApply] {}: {}", saved ? "Saved only" : "Not applied", error);
            finish(done, result_of(saved ? Outcome::SavedForNextRestart : Outcome::Failed,
                                   Route::Restart, error));
        });
    };
    auto restarted = [this, token, done]() {
        token.defer("SettingApplier::restarted",
                    [this, done]() { finish(done, result_of(Outcome::Applied, Route::Restart)); });
    };
    if (!shared->files.empty()) {
        editor_.safe_write_files(api, shared->files, restarted, on_error, restart_timeout_ms_,
                                 expected_after_restart(*shared));
        return;
    }
    editor_.safe_multi_edit(api, shared->section, shared->edits, restarted, on_error,
                            restart_timeout_ms_, expected_after_restart(*shared),
                            system::RestartKind::Klipper);
}

void SettingApplier::save_then_apply(IMoonrakerAPI& api,
                                     std::shared_ptr<const SettingChange> shared, Done done) {
    const auto token = lifetime_.token();
    auto on_error = [this, token, done](const std::string& error) {
        token.defer("SettingApplier::failed", [this, done, error]() {
            spdlog::warn("[SettingApply] Not applied: {}", error);
            finish(done, result_of(Outcome::Failed, Route::Live, error));
        });
    };
    // Save first: a command sent ahead of a save that then fails would leave the printer
    // running a value the config does not hold.
    editor_.safe_multi_edit(
        api, shared->section, shared->edits,
        [this, &api, token, shared, done]() {
            token.defer("SettingApplier::saved",
                        [this, &api, shared, done]() { send_live_command(api, shared, done); });
        },
        on_error, restart_timeout_ms_, {}, system::RestartKind::None);
}

void SettingApplier::send_live_command(IMoonrakerAPI& api,
                                       std::shared_ptr<const SettingChange> change, Done done) {
    const auto token = lifetime_.token();
    // The save took a moment: a print may have started, Klipper may have gone down, or
    // another printer been selected. The file is saved; the next restart reads it.
    const char* blocked = blocked_now();
    if (!blocked && get_moonraker_api() != asked_through_) {
        blocked = TR_NOOP("The printer changed.");
    }
    if (blocked) {
        spdlog::warn("[SettingApply] Saved, not sending '{}': {}", change->live_gcode, blocked);
        finish(done, result_of(Outcome::SavedForNextRestart, Route::Live, lv_tr(blocked)));
        return;
    }
    if (change->live_unproven) {
        spdlog::info(
            "[SettingApply] Saved, not sending '{}': the printer has not shown it knows it",
            change->live_gcode);
        finish(done, result_of(Outcome::SavedForNextRestart, Route::Live));
        return;
    }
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
