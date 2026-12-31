// SPDX-License-Identifier: GPL-3.0-or-later

#include "z_offset_utils.h"

#include "ui_emergency_stop.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"

#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "core/observer_guard.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/timer_guard.h"
#include "gcode_help.h"
#include "i_moonraker_api.h"
#include "material_z_offset_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "save_config_restart.h"
#include "settings_manager.h"
#include "state/subject_macros.h"
#include "subject_managed_panel.h"
#include "tool_offsets.h"
#include "tool_state.h"
#include "toolhead_homing.h"
#include "tune_change_log.h"
#include "z_offset_persistence.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <lvgl.h>
#include <optional>

namespace helix::zoffset {

void format_delta(int microns, char* buf, size_t buf_size) {
    if (microns == 0) {
        buf[0] = '\0';
        return;
    }
    double mm = static_cast<double>(microns) / 1000.0;
    std::snprintf(buf, buf_size, "%+.3fmm", mm);
}

void format_offset(int microns, char* buf, size_t buf_size) {
    double mm = static_cast<double>(microns) / 1000.0;
    std::snprintf(buf, buf_size, "%+.3fmm", mm);
}

void format_offset_compact(int microns, char* buf, size_t buf_size) {
    // Drop leading zero for |value| < 1mm: "+.050mm" instead of "+0.050mm"
    int abs_microns = microns < 0 ? -microns : microns;
    if (abs_microns < 1000) {
        char sign = microns < 0 ? '-' : '+';
        std::snprintf(buf, buf_size, "%c.%03dmm", sign, abs_microns);
    } else {
        double mm = static_cast<double>(microns) / 1000.0;
        std::snprintf(buf, buf_size, "%+.3fmm", mm);
    }
}

int displayed_z_offset_microns(int live_microns, std::optional<int> persisted_microns,
                               bool print_active, bool per_head) {
    if (print_active || per_head || !persisted_microns.has_value()) {
        return live_microns;
    }
    return *persisted_microns;
}

int displayed_z_offset_microns(helix::PrinterState& state) {
    return displayed_z_offset_microns(
        lv_subject_get_int(state.motion_state().get_gcode_z_offset_subject()),
        state.get_persisted_z_offset_microns(),
        lv_subject_get_int(state.print_state().get_print_active_subject()) != 0,
        state.profile_state().z_offset_reapplied_per_head());
}

std::string build_z_adjust_gcode(int base_microns, int live_microns, int delta_microns,
                                 bool all_homed, bool per_head, bool absolute) {
    // MOVE=1 makes the toolhead take up the new offset immediately, which is what
    // makes baby stepping usable. Klipper errors on it when an axis is unhomed.
    const char* move = all_homed ? " MOVE=1" : "";

    if (!absolute && (per_head || base_microns == live_microns)) {
        return fmt::format("SET_GCODE_OFFSET Z_ADJUST={:.3f}{}",
                           static_cast<double>(delta_microns) / 1000.0, move);
    }
    return fmt::format("SET_GCODE_OFFSET Z={:.3f}{}",
                       static_cast<double>(base_microns + delta_microns) / 1000.0, move);
}

bool adjust_tool_offset(IMoonrakerAPI* api, PrinterState* ps, int tool, double delta_mm) {
    if (!api || !ps) {
        return false;
    }
    auto& ts = ToolState::instance();
    // The offset belongs to the head @p tool prints through, and so does the
    // command: on a lane rig lane T0 in extruder2 moves tool T2's offset.
    const int tool_index = ts.offset_tool_for(tool);
    // Adjust from the value we DISPLAYED: the firmware takes an absolute offset, so a
    // delta applied to anything else would land somewhere the user did not ask for.
    // Without a reported value there is no base, so refuse rather than assume zero
    // and overwrite whatever the tool actually holds.
    if (!ts.tool_offset_known(tool_index, Axis::Z)) {
        spdlog::warn("[zoffset] No reported offset for tool {} - refusing to adjust", tool_index);
        return false;
    }
    const int base_microns =
        static_cast<int>(std::lround(ts.tool_offset_mm(tool_index, Axis::Z) * 1000.0));
    const int new_microns = base_microns + static_cast<int>(std::lround(delta_mm * 1000.0));

    std::string gcode =
        tool_offsets::set_tool_offset_gcode(ps->get_discovery(), Axis::Z, tool_index, new_microns);
    if (gcode.empty()) {
        return false;
    }
    const std::string activate = tool_offsets::activate_mounted_offset_gcode(
        ps->get_discovery(), tool_index, ts.offset_tool_for(ts.active_tool_index()));
    if (!activate.empty()) {
        gcode += "\n" + activate;
    }
    const auto reply =
        tune::ChangeTracker::instance().note_tool_z(tool_index, base_microns, new_microns);
    api->execute_gcode(
        gcode, [reply]() { reply(tune::SendResult::Done); },
        [reply](const MoonrakerError& err) {
            spdlog::error("[zoffset] tool adjust failed: {}", err.message);
            helix::notify_error_tr(TR_NOOP("Z-offset failed: {}"), err);
            reply(tune::send_result(err));
        },
        IMoonrakerAPI::kMacroTimeoutMs);

    // Through ToolState, not straight at the subject: tools_ is what
    // dirty_tool_indices() and the save path read, so a save that starts before the
    // firmware echoes this back must still see it.
    ts.set_tool_offset_local(tool_index, Axis::Z, new_microns);
    return true;
}

namespace {

/// A save took the Z steps, so a Reset in Print Tune must not undo them.
void accept_z_changes() {
    helix::tune::ChangeTracker::instance().edit([](helix::tune::ChangeLog& log) {
        log.z.reset();
        log.tool_z.clear();
    });
}

/// A success callback that first spends @p ps's pending Z-offset delta, so every
/// path that persisted the offset (including a firmware that did it itself)
/// clears it.
helix::SharedCallback<void()> clearing_pending_delta(PrinterState* ps,
                                                     helix::SharedCallback<void()> on_success) {
    return helix::SharedCallback<void()>([ps, on_success = std::move(on_success)]() {
        if (ps) {
            ps->motion_state().clear_pending_z_offset_delta();
            accept_z_changes();
        }
        if (on_success) {
            on_success();
        }
    });
}

/// The error handler of a SAVE_CONFIG that was already applied: logs for
/// developers under @p log_label, then hands the user @p translated_format
/// (one `{}` for Klipper's error) to @p on_error. One place for both the
/// Z-offset and the tool-offset wording, which differ only in the noun.
helix::SharedCallback<void(const std::string&)>
save_failed_handler(const char* log_label, const char* translated_format,
                    helix::SharedCallback<void(const std::string& error)> on_error) {
    return helix::SharedCallback<void(const std::string&)>(
        [log_label, translated_format, on_error = std::move(on_error)](const std::string& err) {
            spdlog::error("[ZOffsetUtils] {} failed: {}", log_label, err);
            if (on_error) {
                on_error(fmt::format(fmt::runtime(translated_format), err));
            }
        });
}

/// SAVE_CONFIG through the watch, callable from the WebSocket thread.
void begin_save_config(IMoonrakerAPI* api, helix::ui::SaveConfigWatch& save_watch,
                       helix::SharedCallback<void()> on_saved,
                       helix::SharedCallback<void(const std::string& error)> on_error) {
    save_watch.begin_from_background(
        api, "Saving config... Klipper will restart.", std::move(on_saved),
        save_failed_handler(
            "SAVE_CONFIG",
            lv_tr("SAVE_CONFIG failed: {}. Z-offset was applied but not saved. Run SAVE_CONFIG "
                  "manually or the offset will be lost on restart."),
            std::move(on_error)));
}

/// apply_and_save(), with what happens when the firmware never registered the
/// apply command left to the caller: @p on_apply_missing runs on the main thread
/// with the user-facing reason, and when it is empty that reason goes to
/// @p on_error.
void apply_and_save_or(IMoonrakerAPI* api, helix::ui::SaveConfigWatch& save_watch,
                       ZOffsetCalibrationStrategy strategy,
                       helix::SharedCallback<void()> on_success,
                       helix::SharedCallback<void(const std::string& error)> on_error,
                       PrinterState* ps,
                       helix::SharedCallback<void(const std::string& reason)> on_apply_missing,
                       std::string pre_apply = {}) {
    auto on_saved = clearing_pending_delta(ps, std::move(on_success));
    if (!api) {
        spdlog::error("[ZOffsetUtils] apply_and_save called with null API");
        if (on_error)
            on_error("No printer connection");
        return;
    }

    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        // Firmware/macros handle persistence — nothing for us to do
        spdlog::debug("[ZOffsetUtils] apply_and_save: firmware_managed strategy — auto-saved");
        on_saved();
        return;
    }

    const char* apply_cmd = (strategy == ZOffsetCalibrationStrategy::PROBE_CALIBRATE)
                                ? "Z_OFFSET_APPLY_PROBE"
                                : "Z_OFFSET_APPLY_ENDSTOP";

    const char* strategy_name =
        (strategy == ZOffsetCalibrationStrategy::PROBE_CALIBRATE) ? "probe_calibrate" : "endstop";

    spdlog::info("[ZOffsetUtils] Applying Z-offset with {} strategy (cmd: {})", strategy_name,
                 apply_cmd);

    // One script, so nothing can land between the offset the apply folds and
    // the apply itself.
    std::string apply_script =
        pre_apply.empty() ? std::string(apply_cmd) : pre_apply + "\n" + apply_cmd;
    // A fold of the pending delta has spent it once the apply lands: the probe's
    // staged z_offset now holds it. Clearing it there rather than after the
    // restart means a SAVE_CONFIG reported failed (a restart outlasting the watch)
    // cannot leave a Save up that would fold the same delta a second time.
    const bool spends_pending_delta = ps && !pre_apply.empty();
    // The pre-apply replaced the live offset with the adjustment alone. An apply
    // that fails puts the live offset back, so the print keeps the offset the user
    // set and a retry folds the same adjustment.
    std::string restore_live;
    if (ps && !pre_apply.empty()) {
        restore_live = fmt::format("SET_GCODE_OFFSET Z={:.3f}",
                                   static_cast<double>(lv_subject_get_int(
                                       ps->motion_state().get_gcode_z_offset_subject())) /
                                       1000.0);
    }
    auto send_apply = [api, apply_cmd, apply_script, &save_watch, on_saved, on_error, ps,
                       spends_pending_delta, restore_live]() {
        // ERROR_OWNERSHIP_OK: the error callback forwards to on_error, which every
        // caller surfaces (a toast in ControlsPanel and PrintTuneOverlay, the
        // calibration result in ZOffsetCalibrationPanel). The gate reads only the
        // callback body, where that hand-off looks like logging and nothing else.
        api->execute_gcode(
            apply_script,
            [api, apply_cmd, &save_watch, on_saved, on_error, ps, spends_pending_delta]() {
                spdlog::info("[ZOffsetUtils] {} success, executing SAVE_CONFIG", apply_cmd);
                if (spends_pending_delta) {
                    helix::ui::run_on_main("ZOffsetUtils::spend_pending_delta", [ps]() {
                        ps->motion_state().clear_pending_z_offset_delta();
                        accept_z_changes();
                    });
                }
                begin_save_config(api, save_watch, on_saved, on_error);
            },
            [api, apply_cmd, on_error, restore_live](const MoonrakerError& err) {
                spdlog::error("[ZOffsetUtils] {} failed: {}", apply_cmd, err.message);
                if (!restore_live.empty()) {
                    helix::ui::run_on_main("ZOffsetUtils::restore_live", [api, restore_live]() {
                        spdlog::info("[ZOffsetUtils] Restoring the live offset: {}", restore_live);
                        api->execute_gcode(restore_live, nullptr, nullptr);
                    });
                }
                if (!on_error)
                    return;
                // Klipper's reply arrives on the WebSocket thread; on_error is UI-facing.
                helix::ui::run_on_main("ZOffsetUtils::apply_error", [on_error, apply_cmd, err]() {
                    on_error(fmt::format(fmt::runtime(lv_tr("{} failed: {}")), apply_cmd,
                                         err.localized_message()));
                });
            });
    };

    // A firmware that never registered the apply command (Creality's Klipper
    // with BTT's Eddy module) cannot fold the offset into its config, and a bare
    // SAVE_CONFIG would report a save that kept nothing. An unreadable command
    // list sends the apply as usual.
    //
    // Both replies arrive on the WebSocket thread. The apply goes out from the
    // main thread, where execute_gcode()'s gates read their subjects.
    auto report_missing = [apply_cmd, on_error, on_apply_missing = std::move(on_apply_missing)]() {
        spdlog::warn("[ZOffsetUtils] {} is not registered; the offset cannot be saved", apply_cmd);
        const std::string reason = fmt::format(
            fmt::runtime(lv_tr("This printer has no {} command, so the Z-offset cannot be saved.")),
            apply_cmd);
        if (on_apply_missing) {
            on_apply_missing(reason);
        } else if (on_error) {
            on_error(reason);
        }
    };
    api->get_client().send_jsonrpc(
        "printer.gcode.help", nlohmann::json::object(),
        [apply_cmd, send_apply, report_missing](const nlohmann::json& response) {
            if (helix::gcode_help_lists(response, apply_cmd) != false) {
                helix::ui::run_on_main("ZOffsetUtils::apply", send_apply);
            } else {
                helix::ui::run_on_main("ZOffsetUtils::apply_missing", report_missing);
            }
        },
        [send_apply](const MoonrakerError& err) {
            spdlog::debug("[ZOffsetUtils] Could not list gcode commands ({}); applying as usual",
                          err.message);
            helix::ui::run_on_main("ZOffsetUtils::apply", send_apply);
        },
        0,   // default timeout
        true // silent: a probe; the apply goes ahead without it
    );
}

} // namespace

void apply_and_save(IMoonrakerAPI* api, helix::ui::SaveConfigWatch& save_watch,
                    ZOffsetCalibrationStrategy strategy, helix::SharedCallback<void()> on_success,
                    helix::SharedCallback<void(const std::string& error)> on_error,
                    PrinterState* ps) {
    apply_and_save_or(api, save_watch, strategy, std::move(on_success), std::move(on_error), ps,
                      nullptr);
}

void save_accepted_calibration(IMoonrakerAPI* api, helix::ui::SaveConfigWatch& save_watch,
                               ZOffsetCalibrationStrategy strategy,
                               helix::SharedCallback<void()> on_success,
                               helix::SharedCallback<void(const std::string& error)> on_error,
                               PrinterState* ps) {
    if (!api || strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        apply_and_save(api, save_watch, strategy, std::move(on_success), std::move(on_error), ps);
        return;
    }
    spdlog::info("[ZOffsetUtils] Saving the accepted calibration with SAVE_CONFIG");
    begin_save_config(api, save_watch, clearing_pending_delta(ps, std::move(on_success)),
                      std::move(on_error));
}

namespace {

struct StepIndexPublisher {
    SubjectManager subjects;
    helix::Subject z_offset_step_index_{};

    void init() {
        INIT_SUBJECT_INT(z_offset_step_index, persisted_step_index(), subjects, false);
        // SUBJECT_OK: read through get_step_index_subject() by the home tile's observer
    }
};

std::optional<StepIndexPublisher>& step_index_storage() {
    static std::optional<StepIndexPublisher> storage;
    return storage;
}

/// How long idle adjustments must stop before the firmware's store goes out.
/// The store writes the firmware's variables file, so a run of taps is one
/// write rather than one per tap.
constexpr uint32_t kIdleStoreSettleMs = 1500;

/// The pending idle store. Its destructor cancels with lv_timer_cancel_safe(),
/// which is a no-op once LVGL is gone, so the static outliving lv_deinit() is
/// safe; deinit_save_available_subject() cancels it while LVGL is still up.
helix::ui::LvglTimerGuard& idle_store_timer() {
    static helix::ui::LvglTimerGuard timer;
    return timer;
}

/// The live offset, in microns, the pending store was scheduled for.
int g_idle_store_expected_microns = 0;

void cancel_idle_store() {
    if (idle_store_timer()) {
        spdlog::debug("[zoffset] Pending idle Z-offset store cancelled");
    }
    idle_store_timer().reset();
}

void fire_idle_store(lv_timer_t* /*timer*/) {
    // A one-shot timer: LVGL deletes it after this callback returns.
    idle_store_timer().release();
    PrinterState& ps = get_printer_state();
    // A print that began meanwhile has its own start macro applying the stored
    // value, and mid-start the live offset is not the user's: storing it then
    // would overwrite the stored offset.
    // Preparing still stores: adjust() already shows the nudge as saved, and the
    // start macro has to read it. The live check below covers an offset that moved.
    if (lv_subject_get_int(ps.print_state().get_print_active_subject()) != 0) {
        spdlog::info("[zoffset] Idle Z-offset store skipped: a print started");
        return;
    }
    // The store writes whatever the live offset is now. A Klipper restart or
    // reconnect in the window resets it to 0, and a store then would replace
    // the user's offset with that; only the value the taps left is stored.
    if (static_cast<KlippyState>(lv_subject_get_int(
            ps.network_state().get_klippy_state_subject())) != KlippyState::READY) {
        spdlog::info("[zoffset] Idle Z-offset store skipped: Klipper is not ready");
        return;
    }
    const int live = lv_subject_get_int(ps.motion_state().get_gcode_z_offset_subject());
    if (live != g_idle_store_expected_microns) {
        spdlog::info("[zoffset] Idle Z-offset store skipped: live offset {} um, expected {} um",
                     live, g_idle_store_expected_microns);
        return;
    }
    const std::string store = idle_store_gcode(ps.get_discovery());
    IMoonrakerAPI* api = get_moonraker_api();
    if (store.empty() || !api) {
        return;
    }
    spdlog::info("[zoffset] Storing the idle Z-offset adjustment: {}", store);
    api->execute_gcode(
        store, []() { spdlog::debug("[zoffset] idle Z-offset stored"); },
        [](const MoonrakerError& err) {
            spdlog::error("[zoffset] idle Z-offset store failed: {}", err.message);
            helix::notify_error_tr(TR_NOOP("Z-offset failed: {}"), err);
        });
}

/// (Re)start the settle window: the store goes out once adjustments stop, and
/// only if the live offset is then still @p expected_microns.
void schedule_idle_store(int expected_microns) {
    g_idle_store_expected_microns = expected_microns;
    lv_timer_t* timer = lv_timer_create(fire_idle_store, kIdleStoreSettleMs, nullptr);
    if (timer == nullptr) {
        return;
    }
    lv_timer_set_repeat_count(timer, 1);
    idle_store_timer().reset(timer);
}

} // namespace

void init_step_index_subject() {
    auto& storage = step_index_storage();
    if (storage) {
        return;
    }
    storage.emplace();
    storage->init();
    StaticSubjectRegistry::instance().register_deinit("zoffset::step_index",
                                                      deinit_step_index_subject);
}

void deinit_step_index_subject() {
    auto& storage = step_index_storage();
    if (!storage) {
        return;
    }
    storage->subjects.deinit_all();
    storage.reset();
}

lv_subject_t* get_step_index_subject() {
    auto& storage = step_index_storage();
    return storage ? &storage->z_offset_step_index_ : nullptr;
}

SubjectLifetime get_step_index_lifetime() {
    auto& storage = step_index_storage();
    return storage ? storage->subjects.get_subjects_lifetime() : SubjectLifetime{};
}

int persisted_step_index() {
    Config* config = Config::get_instance();
    int idx = config->get<int>(config->df() + "z_offset/step_index", kZStepDefaultIndex);
    if (idx < 0 || idx >= static_cast<int>(std::size(kZStepAmountsMm))) {
        return kZStepDefaultIndex;
    }
    return idx;
}

void set_persisted_step_index(int idx) {
    if (idx < 0 || idx >= static_cast<int>(std::size(kZStepAmountsMm))) {
        // Reject rather than clamp-and-write: the read path (persisted_step_index())
        // already fully defends against a corrupt on-disk value, so clamping here
        // buys no safety — it would just give a future caller bug a way to silently
        // overwrite the user's real setting with the default.
        spdlog::warn("[zoffset] rejecting out-of-range step index {} — leaving persisted "
                     "value unchanged",
                     idx);
        return;
    }
    Config* config = Config::get_instance();
    config->set<int>(config->df() + "z_offset/step_index", idx);
    config->save();
    if (lv_subject_t* subject = get_step_index_subject()) {
        lv_subject_set_int(subject, idx);
    }
}

AdjustResult adjust(IMoonrakerAPI* api, PrinterState* ps, double session_base_mm,
                    double current_offset_mm, double delta_mm, bool absolute) {
    // Bound how far one session may travel from the offset it opened on, so a
    // stuck button cannot walk the nozzle into the bed. Clamping the absolute
    // offset instead snapped a legitimately large one down to the limit on the
    // first tap - a nose dive rather than a guard rail. The window is widened to
    // always contain the current offset, so should the base ever go stale the
    // worst outcome is a refused step rather than a jump.
    const double min_offset =
        std::min(session_base_mm - kZOffsetMaxSessionTravelMm, current_offset_mm);
    const double max_offset =
        std::max(session_base_mm + kZOffsetMaxSessionTravelMm, current_offset_mm);

    double new_offset = current_offset_mm + delta_mm;
    if (new_offset < min_offset || new_offset > max_offset) {
        spdlog::warn("[zoffset] {:.3f}mm clamped to [{:.3f}, {:.3f}]", new_offset, min_offset,
                     max_offset);
        new_offset = std::clamp(new_offset, min_offset, max_offset);
        delta_mm = new_offset - current_offset_mm;
        if (std::abs(delta_mm) < 0.0005) {
            return AdjustResult{0.0, current_offset_mm, false, true};
        }
    }

    // Round to the micron so repeated additions cannot drift.
    new_offset = std::round(new_offset * 1000.0) / 1000.0;

    const int delta_microns = static_cast<int>(std::lround(delta_mm * 1000.0));
    const int new_microns = static_cast<int>(std::lround(new_offset * 1000.0));
    const int base_microns = new_microns - delta_microns;
    // Read the live offset before the optimistic write below overwrites it.
    const int live_microns =
        ps ? lv_subject_get_int(ps->motion_state().get_gcode_z_offset_subject()) : 0;
    const bool per_head = ps && ps->profile_state().z_offset_reapplied_per_head();
    const bool adjusting_from_persisted = ps && !per_head && base_microns != live_microns;
    // Firmware whose store skips large offsets keeps the stored value it had,
    // so the stored reading must not move to one it will never hold.
    const std::optional<int> store_limit =
        ps ? idle_store_limit_microns(ps->get_discovery()) : std::nullopt;
    const bool storable = !store_limit || new_microns < *store_limit;

    if (ps) {
        ps->motion_state().add_pending_z_offset_delta(delta_microns);
        // Publish immediately rather than waiting for Moonraker to broadcast.
        if (auto* subj = ps->motion_state().get_gcode_z_offset_subject()) {
            lv_subject_set_int(subj, new_microns);
        }
        // When the base came from the firmware-persisted value we are about to
        // send an absolute Z=, which ZMOD's override stores verbatim. Move the
        // persisted subject with it so the Controls row does not show the stale
        // number until save_variables is broadcast back.
        if (adjusting_from_persisted && storable) {
            if (auto* subj = ps->motion_state().get_persisted_z_offset_subject()) {
                lv_subject_set_int(subj, new_microns);
            }
        }
    }

    if (!api) {
        return AdjustResult{delta_mm, new_offset, false, false};
    }

    const bool all_homed = ps && helix::toolhead_is_homed(*ps);

    // Relative Z_ADJUST resolves against homing_origin, so it is only right when
    // the base we adjusted from IS the live offset. See build_z_adjust_gcode().
    std::string gcode = build_z_adjust_gcode(base_microns, live_microns, delta_microns, all_homed,
                                             per_head, absolute);

    // ZMOD persists the adjustment as `z - _TEST_POINT.temp_z_offset`, and
    // through 1.7.2 that variable survived END_PRINT/CANCEL_PRINT - so while
    // idle it holds the LAST print's probe delta and the stored offset drifts
    // by it (ghzserg/zmod#699; fixed upstream after 1.7.2, where the clear
    // becomes a no-op). Clear it on the same script, before the override reads
    // it. Never mid-print: there the subtraction excludes the live per-print
    // transient and is correct. A job still preparing on the host is not mid-print:
    // the firmware has not probed for it, so the delta is still the last print's.
    if (ps && lv_subject_get_int(ps->print_state().get_print_active_subject()) == 0) {
        const std::string clear = stale_probe_delta_clear_gcode(ps->get_discovery());
        if (!clear.empty()) {
            gcode = clear + "\n" + gcode;
        }
        // Firmware that stores the offset only when a print ends would drop
        // this adjustment at the next print start. The store writes the whole
        // live offset, so it goes out only when the adjustment started from the
        // stored value; from an unknown base it would store the bare delta. It
        // goes out once the taps settle, and stores the live offset then.
        if (!per_head && ps->get_persisted_z_offset_microns().has_value() &&
            !idle_store_gcode(ps->get_discovery()).empty()) {
            if (storable) {
                schedule_idle_store(new_microns);
            } else {
                spdlog::warn("[zoffset] {} um is past what the firmware stores; the stored "
                             "offset stays {} um",
                             new_microns, *ps->get_persisted_z_offset_microns());
                NOTIFY_WARNING(
                    "{}", fmt::format(fmt::runtime(lv_tr("{} cannot be stored on this printer.")),
                                      fmt::format("{:+.3f} mm", new_microns / 1000.0)));
            }
        }
    }

    const double sent_delta = delta_mm;
    const auto reply = tune::ChangeTracker::instance().note_z(base_microns, new_microns);
    api->execute_gcode(
        gcode,
        [sent_delta, reply]() {
            spdlog::debug("[zoffset] adjusted {:+.3f}mm", sent_delta);
            reply(tune::SendResult::Done);
        },
        [reply](const MoonrakerError& err) {
            spdlog::error("[zoffset] adjust failed: {}", err.message);
            helix::notify_error_tr(TR_NOOP("Z-offset failed: {}"), err);
            reply(tune::send_result(err));
        },
        // It waits its turn behind a heat-up, which is no failure.
        IMoonrakerAPI::kMacroTimeoutMs);

    return AdjustResult{delta_mm, new_offset, true, false};
}

void settle_adjustment(PrinterState& ps, int microns) {
    auto& motion = ps.motion_state();
    motion.add_pending_z_offset_delta(microns - motion.get_pending_z_offset_delta());
    tune::ChangeTracker::instance().edit([](tune::ChangeLog& log) { log.z.reset(); });
}

// Save availability

namespace {

/// The firmware sets part of the live offset itself, so only the user's
/// adjustment, the pending delta, is theirs to save: where each pickup
/// re-applies the head's own offset, and where the start macro sets a
/// per-material offset while Z offset by material is off here. The macro's
/// share comes back at every print, so folding the whole live offset would
/// apply it twice (prestonbrown/helixscreen#1401).
bool folds_adjustment_only(PrinterState& ps) {
    if (ps.profile_state().z_offset_reapplied_per_head()) {
        return true;
    }
    const auto& by_material = helix::material_zoffset::MaterialZOffsetState::instance();
    return !by_material.active() && by_material.start_macro_applies();
}

} // namespace

SaveAvailability current_save_availability() {
    PrinterState& ps = get_printer_state();
    SaveAvailability facts;
    // The published form of "the strategy is not FIRMWARE_MANAGED", so the C++
    // answer and the XML bindings are computed from the same input.
    facts.manual_save_supported =
        lv_subject_get_int(ps.profile_state().get_z_offset_can_save_subject()) != 0;
    facts.global_dirty = folded_offset_microns() != 0;
    facts.tools_dirty =
        lv_subject_get_int(helix::ToolState::instance().get_any_tool_offset_dirty_subject()) == 1;
    facts.save_enabled = save_enabled();

    // With Z offset by material on, a save writes one material's entry and the
    // machine-wide save is never the answer: the start macro re-applies the
    // offset every print, so folding it into the probe would double it.
    auto& by_material = helix::material_zoffset::MaterialZOffsetState::instance();
    const int live = lv_subject_get_int(ps.motion_state().get_gcode_z_offset_subject());
    if (by_material.active()) {
        const auto target = by_material.save_target();
        // With the material unreadable there is no stored value to compare, so
        // the user's own steps are what is unsaved. The Save then explains itself.
        const bool unreadable = by_material.material_unreadable();
        facts.manual_save_supported = target.has_value() || unreadable;
        facts.global_dirty =
            target ? live != target->stored.value_or(0)
                   : unreadable && ps.motion_state().get_pending_z_offset_delta() != 0;
    }
    return facts;
}

bool next_print_drops_adjustment() {
    const SaveAvailability facts = current_save_availability();
    // With Z offset by material on, the start macro applies the stored offset again.
    const bool replaced = folds_adjustment_only(get_printer_state()) ||
                          helix::material_zoffset::MaterialZOffsetState::instance().active();
    return replaced && facts.manual_save_supported && facts.global_dirty;
}

bool save_available() {
    return save_available(current_save_availability());
}

namespace {

/// Z offset by material owns the gcode offset: folding it into the probe would
/// double it. Still true when the print's material could not be read.
bool material_owns_gcode_offset() {
    const auto& by_material = helix::material_zoffset::MaterialZOffsetState::instance();
    return by_material.save_target().has_value() || by_material.material_unreadable();
}

} // namespace

bool folds_global(const SaveAvailability& facts) {
    return saves_global(facts) && !material_owns_gcode_offset();
}

bool save_enabled() {
    const auto mode = static_cast<SaveMode>(SettingsManager::instance().get_z_offset_save_mode());
    const bool per_tool_z =
        lv_subject_get_int(
            helix::ToolState::instance().get_per_tool_axis_supported_subject(Axis::Z)) == 1;
    return save_enabled(mode, per_tool_z);
}

std::optional<SavedOffsetLine> saved_offset_line(const SaveAvailability& facts, bool per_tool_z,
                                                 std::optional<int> saved_microns,
                                                 int folded_microns) {
    if (!facts.manual_save_supported || !facts.save_enabled || per_tool_z || !saved_microns) {
        return std::nullopt;
    }
    return SavedOffsetLine{*saved_microns, *saved_microns - folded_microns};
}

std::optional<SavedOffsetLine> saved_offset_line() {
    PrinterState& ps = get_printer_state();
    // With Z offset by material on, a save writes the material's variable and the
    // probe never changes, so a projection of the probe would be a false promise.
    if (material_owns_gcode_offset()) {
        return std::nullopt;
    }
    // 0 is "nothing read": the endstop's unset default, and the probe reading of
    // a probe whose config carries no z_offset (Beacon and Cartographer keep
    // theirs in their own models). The probe subject's -1 is "no Z probe".
    std::optional<int> saved;
    const int configured = ps.get_configured_z_offset_microns();
    const bool probe = ps.z_offset_reference_is_probe();
    if (configured != 0 && !(probe && configured == -1)) {
        saved = configured;
    }
    // A firmware that re-applies each head's own offset at pickup saves the
    // babystep into the offset every head shares, so the line compares the
    // saved value with the babystep, not with the mounted head's live offset.
    const bool per_tool_z =
        lv_subject_get_int(
            helix::ToolState::instance().get_per_tool_axis_supported_subject(Axis::Z)) == 1;
    return saved_offset_line(current_save_availability(), per_tool_z, saved,
                             folded_offset_microns());
}

int folded_offset_microns() {
    return folded_offset_microns(get_printer_state());
}

int folded_offset_microns(PrinterState& ps) {
    return folded_offset_microns(folds_adjustment_only(ps),
                                 lv_subject_get_int(ps.motion_state().get_gcode_z_offset_subject()),
                                 ps.motion_state().get_pending_z_offset_delta());
}

bool headline_is_babystep() {
    return get_printer_state().profile_state().z_offset_reapplied_per_head();
}

int headline_offset_microns(int live_microns) {
    return headline_offset_microns(headline_is_babystep(), live_microns,
                                   get_printer_state().motion_state().get_pending_z_offset_delta());
}

std::string format_saved_offset_line(const SavedOffsetLine& line) {
    const std::string saved = fmt::format("{:.3f}", line.saved_microns / 1000.0);
    if (line.after_save_microns == line.saved_microns) {
        return fmt::format(fmt::runtime(lv_tr("Saved {} mm")), saved);
    }
    return fmt::format(fmt::runtime(lv_tr("Saved {} mm, {} mm after Save")), saved,
                       fmt::format("{:.3f}", line.after_save_microns / 1000.0));
}

void set_save_enabled(bool enabled) {
    spdlog::info("[zoffset] Z-offset save {} for this printer", enabled ? "enabled" : "disabled");
    SettingsManager::instance().set_z_offset_save_mode(
        static_cast<int>(enabled ? SaveMode::Show : SaveMode::Hide));
}

namespace {

void republish_save_available(lv_observer_t*, lv_subject_t*);
void drop_unsaved_delta_at_print_start(lv_observer_t*, lv_subject_t* subject);

bool machine_motion_blocked_now() {
    return lv_subject_get_int(
               get_printer_state().print_state().get_machine_motion_blocked_subject()) != 0;
}

/// A filament system is loading, unloading or otherwise mid-operation. No Save
/// goes out then: a confirmation raised mid-spool-change reads as the spool
/// change's own, and the machine-wide save restarts Klipper under the load.
bool filament_operation_active() {
    auto& ams = helix::AmsState::instance();
    if (!ams.are_subjects_initialized()) {
        return false;
    }
    return helix::ams_action_holds_system(
        static_cast<helix::AmsAction>(lv_subject_get_int(ams.get_ams_action_subject())));
}

/// Publishes `z_offset_save_available` and holds the observers that keep it
/// current.
///
/// A `<subject_expr>` cannot express this rule: it resolves its operands when
/// the component is REGISTERED, and `any_tool_offset_dirty` does not exist until
/// ToolState::init_subjects(). Publishing the answer from C++ is what lets every
/// surface bind one name instead of repeating the expression at each site
/// (docs/devel/LVGL9_XML_GUIDE.md § "Expression Conditionals").
///
/// Held in an optional rather than as plain statics so the observers are dropped
/// from a StaticSubjectRegistry deinit, while LVGL is still up.
struct SaveAvailabilityPublisher {
    SubjectManager subjects;
    helix::Subject z_offset_save_available_{};
    helix::Subject z_offset_save_enabled_{};
    helix::Subject z_offset_save_motion_blocked_{};
    ObserverGuard global_offset_obs;
    ObserverGuard motion_blocked_obs;
    ObserverGuard pending_delta_obs;
    ObserverGuard per_head_obs;
    ObserverGuard print_active_obs;
    /// print_active as last seen, so only a start (0 to 1) drops the delta.
    int last_print_active = 0;
    ObserverGuard tools_dirty_obs;
    ObserverGuard can_save_obs;
    ObserverGuard per_tool_z_obs;
    ObserverGuard save_mode_obs;
    ObserverGuard by_material_obs;
    ObserverGuard filament_action_obs;

    void init(bool register_xml) {
        INIT_SUBJECT_INT(z_offset_save_available, 0, subjects, register_xml);
        INIT_SUBJECT_INT(z_offset_save_enabled, 1, subjects, register_xml);
        INIT_SUBJECT_INT(z_offset_save_motion_blocked, 0, subjects, register_xml);

        PrinterState& ps = get_printer_state();
        auto& ts = helix::ToolState::instance();
        observe(global_offset_obs, ps.motion_state().get_gcode_z_offset_subject(),
                ps.get_subjects_lifetime());
        observe(pending_delta_obs, ps.motion_state().get_pending_z_offset_delta_subject(),
                ps.get_subjects_lifetime());
        observe(per_head_obs, ps.profile_state().get_z_offset_reapplied_per_head_subject(),
                ps.get_subjects_lifetime());
        if (lv_subject_t* active = ps.print_state().get_print_active_subject()) {
            last_print_active = lv_subject_get_int(active);
            print_active_obs = ObserverGuard(active, drop_unsaved_delta_at_print_start, nullptr);
            print_active_obs.set_alive_token(ps.get_subjects_lifetime());
        }
        observe(can_save_obs, ps.profile_state().get_z_offset_can_save_subject(),
                ps.get_subjects_lifetime());
        observe(motion_blocked_obs, ps.print_state().get_machine_motion_blocked_subject(),
                ps.get_subjects_lifetime());
        observe(tools_dirty_obs, ts.get_any_tool_offset_dirty_subject(),
                ts.get_subjects_lifetime());
        observe(per_tool_z_obs, ts.get_per_tool_axis_supported_subject(Axis::Z),
                ts.get_subjects_lifetime());
        auto& by_material = helix::material_zoffset::MaterialZOffsetState::instance();
        observe(by_material_obs, by_material.rev_subject(), by_material.rev_lifetime());
        auto& ams = helix::AmsState::instance();
        if (ams.are_subjects_initialized()) {
            observe(filament_action_obs, ams.get_ams_action_subject(), ams.get_subjects_lifetime());
        }
        // The settings toggle writes this subject. A printer switch needs nothing
        // here: its soft restart re-initialises these subjects for the new printer.
        auto& settings = SettingsManager::instance();
        if (settings.are_subjects_initialized()) {
            observe(save_mode_obs, settings.subject_z_offset_save_mode(),
                    settings.get_subjects_lifetime());
        }
    }

    void publish(bool enabled, bool available, bool motion_blocked) {
        lv_subject_set_int(&z_offset_save_enabled_, enabled ? 1 : 0);
        lv_subject_set_int(&z_offset_save_available_, available ? 1 : 0);
        lv_subject_set_int(&z_offset_save_motion_blocked_, motion_blocked ? 1 : 0);
    }

  private:
    /// Observe @p subject under @p owner's lifetime token, so which of the two
    /// tears down first cannot matter.
    static void observe(ObserverGuard& guard, lv_subject_t* subject, const SubjectLifetime& owner) {
        if (!subject) {
            return;
        }
        guard = ObserverGuard(subject, republish_save_available, nullptr);
        guard.set_alive_token(owner);
    }
};

std::optional<SaveAvailabilityPublisher>& save_available_storage() {
    static std::optional<SaveAvailabilityPublisher> storage;
    return storage;
}

/// Where the firmware sets part of the live offset (each pickup re-applying the
/// head's own, or the start macro's absolute per-material offset), it has
/// already dropped an adjustment the user never saved by the time the next print
/// starts, and Print Tune shows that print's offsets. A delta still pending from an
/// earlier print would fold an adjustment nobody can see into every head, so a
/// print start drops it.
void drop_unsaved_delta_at_print_start(lv_observer_t*, lv_subject_t* subject) {
    auto& storage = save_available_storage();
    if (!storage) {
        return;
    }
    const int active = lv_subject_get_int(subject);
    const bool started = storage->last_print_active == 0 && active != 0;
    storage->last_print_active = active;
    if (started) {
        cancel_idle_store();
    }
    PrinterState& ps = get_printer_state();
    if (started && folds_adjustment_only(ps) &&
        ps.motion_state().get_pending_z_offset_delta() != 0) {
        spdlog::info("[ZOffsetUtils] Print started: dropping an unsaved {} um adjustment",
                     ps.motion_state().get_pending_z_offset_delta());
        ps.motion_state().clear_pending_z_offset_delta();
    }
}

void republish_save_available(lv_observer_t*, lv_subject_t*) {
    auto& storage = save_available_storage();
    if (!storage) {
        return;
    }
    const SaveAvailability facts = current_save_availability();
    // Print Tune's hint is one decision in PrinterProfileState; hand it the setting.
    get_printer_state().profile_state().set_z_offset_save_enabled(facts.save_enabled);
    // The guard follows the route a tap would take: machine-wide while a job
    // holds the machine is blocked, and every route while a filament
    // operation runs.
    const bool per_material = material_owns_gcode_offset();
    storage->publish(facts.save_enabled, save_available(facts),
                     (!per_material && machine_motion_blocked_now()) ||
                         filament_operation_active());
}

} // namespace

void init_save_available_subject(bool register_xml) {
    auto& storage = save_available_storage();
    if (storage) {
        spdlog::debug("[zoffset] save-availability subject already initialized, skipping");
        return;
    }

    storage.emplace();
    // Attaching an observer notifies it once, so this also publishes the answer
    // for the state the app is already in. It has to: a printer that reconnects
    // with an offset already set never writes one afterwards, and the subject
    // would sit at its 0 default over an unsaved offset.
    storage->init(register_xml);

    StaticSubjectRegistry::instance().register_deinit("zoffset::save_available",
                                                      deinit_save_available_subject);
}

void deinit_save_available_subject() {
    auto& storage = save_available_storage();
    if (!storage) {
        return;
    }
    cancel_idle_store();
    // Observers first: a notification arriving after deinit_all() would write to
    // a freed subject.
    storage->global_offset_obs.reset();
    storage->can_save_obs.reset();
    storage->tools_dirty_obs.reset();
    storage->per_tool_z_obs.reset();
    storage->save_mode_obs.reset();
    storage->by_material_obs.reset();
    storage->filament_action_obs.reset();
    storage->motion_blocked_obs.reset();
    storage->subjects.deinit_all();
    storage.reset();
}

lv_subject_t* get_save_motion_blocked_subject() {
    auto& storage = save_available_storage();
    return storage ? &storage->z_offset_save_motion_blocked_ : nullptr;
}

lv_subject_t* get_save_available_subject() {
    auto& storage = save_available_storage();
    return storage ? &storage->z_offset_save_available_ : nullptr;
}

SubjectLifetime get_save_available_lifetime() {
    auto& storage = save_available_storage();
    return storage ? storage->subjects.get_subjects_lifetime() : SubjectLifetime{};
}

namespace {

/// Owns the header button's SaveConfigWatch. Not a function-local static of the
/// watch itself: its destructor resets an ObserverGuard, which at process exit
/// would run after lv_deinit() had freed the subject it observes (#705). Held
/// in an optional and destroyed from a StaticSubjectRegistry deinit instead,
/// which runs while LVGL is still up.
std::optional<helix::ui::SaveConfigWatch>& shared_save_watch_storage() {
    static std::optional<helix::ui::SaveConfigWatch> storage;
    return storage;
}

/// How long a shared save counts as running. SAVE_CONFIG restarts Klipper, and
/// the resulting disconnect drops the rpc, so neither callback is guaranteed to
/// fire; the window is what keeps the button from staying dead. It covers
/// Z_OFFSET_APPLY_* plus SAVE_CONFIG plus the restart, with headroom for stock
/// code that chains a second config write (Creality K2 + CFS writes CFS Tn_data
/// via CXSAVE_CONFIG ~50s later).
constexpr uint32_t kSharedSaveWindowMs = 90000;

std::atomic<bool> g_shared_save_running{false};
std::atomic<uint32_t> g_shared_save_started_ms{0};
/// A Save tap is waiting to learn whether its save restarts Klipper. Main thread only.
bool g_restart_query_pending = false;

void end_shared_save() {
    g_shared_save_running = false;
}

/// The watch, constructing it on first use and registering the teardown that
/// destroys it while LVGL is still up. Deliberately NOT reached through the
/// same call that re-creates it: the deinit callback touches the storage
/// directly, or resetting it here would immediately construct a fresh one.
helix::ui::SaveConfigWatch& shared_save_watch() {
    auto& storage = shared_save_watch_storage();
    if (!storage) {
        storage.emplace();
        StaticSubjectRegistry::instance().register_deinit("zoffset::shared_save_watch",
                                                          [] { reset_shared_save(); });
    }
    return *storage;
}

} // namespace

bool shared_save_in_flight() {
    return g_shared_save_running && lv_tick_elaps(g_shared_save_started_ms) < kSharedSaveWindowMs;
}

void reset_shared_save() {
    end_shared_save();
    g_restart_query_pending = false;
    shared_save_watch_storage().reset();
}

namespace {

/// The save itself, once any confirmation has been answered.
void run_shared_save() {
    if (shared_save_in_flight()) {
        spdlog::warn("[ZOffsetUtils] Z-offset save already in progress, ignoring");
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    PrinterState& ps = get_printer_state();
    if (!api) {
        NOTIFY_ERROR("{}", lv_tr("No printer connection"));
        return;
    }
    g_shared_save_started_ms = lv_tick_get();
    g_shared_save_running = true;
    NOTIFY_INFO(lv_tr("Saving Z-offset..."));
    save_dirty_offsets(
        api, shared_save_watch(), ps.profile_state().z_offset_save_strategy(), ps.get_discovery(),
        folds_global(current_save_availability()),
        []() {
            end_shared_save();
            NOTIFY_SUCCESS("{}", lv_tr("Z-offset saved"));
        },
        [](const std::string& error) {
            end_shared_save();
            NOTIFY_ERROR("{}", error);
        },
        &ps);
}

/// Write the live offset into one material's entry, once confirmed. No
/// Z_OFFSET_APPLY_*, no SAVE_CONFIG: the start macro applies the value itself.
/// Dirty tool offsets are left for their own Save: theirs may end in
/// SAVE_CONFIG, and this one never restarts Klipper.
void run_material_save(const std::string& material, int microns) {
    if (shared_save_in_flight()) {
        spdlog::warn("[ZOffsetUtils] Z-offset save already in progress, ignoring");
        return;
    }
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        NOTIFY_ERROR("{}", lv_tr("No printer connection"));
        return;
    }
    g_shared_save_started_ms = lv_tick_get();
    g_shared_save_running = true;
    helix::material_zoffset::MaterialZOffsetState::instance().save_offset(
        material, microns, [](bool ok, const std::string& message) {
            end_shared_save();
            if (ok) {
                get_printer_state().motion_state().clear_pending_z_offset_delta();
                accept_z_changes();
                NOTIFY_SUCCESS("{}", message);
            } else {
                NOTIFY_ERROR("{}", message);
            }
        });
}

} // namespace

SaveRoute current_save_route() {
    return save_route(save_available(current_save_availability()), material_owns_gcode_offset(),
                      machine_motion_blocked_now());
}

void save_dirty_offsets_shared() {
    PrinterState& ps = get_printer_state();
    const SaveAvailability facts = current_save_availability();

    auto& by_material = helix::material_zoffset::MaterialZOffsetState::instance();
    const auto target = by_material.save_target();
    // The rule both surfaces' buttons bind to, so a click that got through
    // cannot mean something different from what the button offered.
    const SaveRoute route = current_save_route();
    if (route == SaveRoute::None) {
        spdlog::debug("[ZOffsetUtils] No Z-offset adjustment to save");
        return;
    }
    if (filament_operation_active()) {
        // The buttons are disabled here; this holds for any other caller.
        spdlog::warn("[ZOffsetUtils] Z-offset save refused while a filament operation runs");
        return;
    }
    if (route == SaveRoute::Refused) {
        // The buttons are disabled here; this holds for any other caller.
        spdlog::warn("[ZOffsetUtils] Machine-wide Z-offset save refused while a job holds the "
                     "machine");
        NOTIFY_WARNING("{}", lv_tr("Save the Z-offset after the print: saving restarts Klipper."));
        return;
    }
    if (shared_save_in_flight()) {
        spdlog::warn("[ZOffsetUtils] Z-offset save already in progress, ignoring");
        return;
    }

    if (route == SaveRoute::PerMaterial) {
        const int live = lv_subject_get_int(ps.motion_state().get_gcode_z_offset_subject());
        if (!target) {
            spdlog::warn("[ZOffsetUtils] Z-offset not saved: the print's material is unknown");
            NOTIFY_WARNING(
                "{}", fmt::format(fmt::runtime(lv_tr(
                                      "This print's file could not be read, so its material is "
                                      "unknown. Enter {} mm for it in Settings > Printing > Z "
                                      "Offset by Material.")),
                                  fmt::format("{:+.3f}", live / 1000.0)));
            return;
        }
        const std::string material = target->material;
        // Naming the material is the point: a Save changes only its entry.
        const std::string message = fmt::format(
            fmt::runtime(lv_tr("Save {} mm for {}? Other materials keep their own offsets.")),
            fmt::format("{:+.3f}", live / 1000.0), material);
        helix::ui::modal_confirm(lv_tr("Save Z-Offset?"), message.c_str(), ModalSeverity::Info,
                                 lv_tr("Save"),
                                 [material, live]() { run_material_save(material, live); });
        return;
    }

    // Only warn when a restart is actually coming, so a confirmation never
    // promises a disconnect that does not happen. The machine-wide save always
    // restarts: the probe's z_offset takes effect only on one. A tool-only save
    // restarts nothing on a firmware that persists immediately, and on one that
    // saves with RESTART=0 only when something else pending needs it.
    const auto confirm_restart = []() {
        // A one-tap button that silently restarts Klipper mid-session is the
        // worse failure.
        helix::ui::modal_confirm(
            lv_tr("Save Z-Offset?"),
            lv_tr("This will save the Z-offset and restart Klipper to write the configuration. "
                  "The printer will briefly disconnect."),
            ModalSeverity::Warning, lv_tr("Save"), []() { run_shared_save(); });
    };
    if (facts.global_dirty) {
        confirm_restart();
        return;
    }
    if (!facts.tools_dirty ||
        !helix::tool_offsets::persist_requires_save_config(ps.get_discovery())) {
        run_shared_save();
        return;
    }
    // Tool offsets are live once staged, so only what is already pending can
    // force the restart. One question at a time: a second tap while it is out
    // would stack a second confirmation.
    if (g_restart_query_pending) {
        return;
    }
    g_restart_query_pending = true;
    shared_save_watch().query_restarts(get_moonraker_api(), [confirm_restart](bool restarts) {
        g_restart_query_pending = false;
        // The machine-wide offset can move while the question is out, and its
        // save always restarts.
        if (restarts || current_save_availability().global_dirty) {
            confirm_restart();
        } else {
            run_shared_save();
        }
    });
}

namespace {

/// Z_OFFSET_APPLY_* folds the whole live offset into the saved one. Where the
/// firmware sets part of the live offset (folds_adjustment_only), folding it
/// would save the head's or the material's own offset into the probe. The returned
/// command sets the live offset to the adjustment alone (the pending delta), for
/// the apply to fold. Empty everywhere else.
std::string adjustment_fold_gcode(PrinterState* ps, ZOffsetCalibrationStrategy strategy) {
    if (!ps || strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED ||
        !folds_adjustment_only(*ps)) {
        return {};
    }
    return fmt::format("SET_GCODE_OFFSET Z={:.3f}",
                       static_cast<double>(folded_offset_microns(*ps)) / 1000.0);
}

/// SAVE_CONFIG for tool parameters already staged in Klipper, from the main thread.
///
/// Through the watch, never a bare execute_gcode(): Klipper's cmd_SAVE_CONFIG
/// calls request_restart() as its last act and never acks, so Moonraker fails
/// the pending rpc with 503 (include/save_config_restart.h). A raw send would
/// leave the restart unsuppressed, drop the rejection, and report success
/// before the command reached the printer (prestonbrown/helixscreen#1359).
/// begin() arms the suppression, sends the save itself, and reports success
/// only once Klipper is back READY.
///
/// The restart also resets the live machine-wide offset. One this save does
/// not persist is put back once Klipper is READY: SET_GCODE_OFFSET is
/// live-only, so this persists nothing.
void commit_staged_tool_offsets(IMoonrakerAPI* api, helix::ui::SaveConfigWatch& save_watch,
                                PrinterState* ps, helix::SharedCallback<void()> on_saved,
                                helix::SharedCallback<void(const std::string& error)> on_error) {
    const int live_microns =
        ps ? lv_subject_get_int(ps->motion_state().get_gcode_z_offset_subject()) : 0;
    // The watch calls this itself, so it outlives the call. Only a restart
    // resets the live offset; a save that keeps Klipper up has nothing to put back.
    auto on_restarted = [api, live_microns, &save_watch, saved = std::move(on_saved)]() {
        if (live_microns != 0 && save_watch.restarts_klipper()) {
            const std::string restore = fmt::format("SET_GCODE_OFFSET Z={:.3f}",
                                                    static_cast<double>(live_microns) / 1000.0);
            spdlog::info("[ZOffsetUtils] Restoring the unsaved live offset: {}", restore);
            api->execute_gcode(restore, nullptr, nullptr);
        }
        saved();
    };
    save_watch.begin(api, "Saving tool offsets... Klipper will restart.", std::move(on_restarted),
                     save_failed_handler(
                         "SAVE_CONFIG (tool offsets)",
                         lv_tr("SAVE_CONFIG failed: {}. Tool offsets were applied but not saved. "
                               "Run SAVE_CONFIG manually or they will be lost on restart."),
                         std::move(on_error)));
}

} // namespace

void save_dirty_offsets(IMoonrakerAPI* api, helix::ui::SaveConfigWatch& save_watch,
                        ZOffsetCalibrationStrategy strategy, const helix::PrinterDiscovery& hw,
                        bool global_dirty, helix::SharedCallback<void()> on_success,
                        helix::SharedCallback<void(const std::string& error)> on_error,
                        PrinterState* ps) {
    if (!api) {
        if (on_error) {
            on_error("No printer connection");
        }
        return;
    }
    // Every caller that can fold reaches here, so the fold is decided here too,
    // whatever the caller computed.
    std::string fold_gcode = adjustment_fold_gcode(ps, strategy);
    if (global_dirty && material_owns_gcode_offset()) {
        spdlog::warn("[ZOffsetUtils] Not folding the machine-wide offset into the probe: a "
                     "per-material Z offset owns it");
        global_dirty = false;
    }

    auto& ts = helix::ToolState::instance();
    const std::vector<int> dirty_tools = ts.dirty_tool_indices();

    // Tool offsets first: on klipper-toolchanger SAVE_TOOL_PARAMETER only STAGES
    // a config change, which the machine-wide SAVE_CONFIG below then commits in
    // the same restart. Sending them after it would leave them staged until
    // some later save happened to flush them.
    //
    // EVERY dirty axis of a dirty tool, not only Z. SET_TOOL_PARAMETER is
    // runtime-only and SAVE_CONFIG restarts Klipper, so a Z-only save here
    // would silently throw away an unsaved X or Y on the way through.
    for (int tool : dirty_tools) {
        bool wrote = false;
        for (helix::Axis axis : helix::kAllAxes) {
            if (!ts.tool_offset_dirty(tool, axis)) {
                continue;
            }
            const int microns =
                static_cast<int>(std::lround(ts.tool_offset_mm(tool, axis) * 1000.0));
            // A model HelixScreen cannot write has nothing to save by value; it
            // may still need the live value staged for the SAVE_CONFIG below.
            std::string gcode =
                helix::tool_offsets::save_tool_offset_gcode(hw, axis, tool, microns);
            if (gcode.empty()) {
                gcode = helix::tool_offsets::stage_live_offset_gcode(hw, axis, tool);
            }
            if (gcode.empty()) {
                continue;
            }
            api->execute_gcode(gcode, nullptr, nullptr);
            wrote = true;
        }
        // Once per tool, after every axis has landed in the store it reads.
        const std::string activate = helix::tool_offsets::activate_mounted_offset_gcode(
            hw, tool, ts.offset_tool_for(ts.active_tool_index()));
        if (wrote && !activate.empty()) {
            api->execute_gcode(activate, nullptr, nullptr);
        }
    }

    // Marked saved only once the save is ACKNOWLEDGED, never on send.
    //
    // A later status frame cannot be trusted to re-dirty the tool: on
    // klipper-toolchanger the save re-sends the value the tool already holds,
    // so a rejected SAVE_TOOL_PARAMETER produces no status delta. Clearing on
    // send would show "saved" and lose the offset on the next restart with no
    // further signal. Leaving the
    // tool dirty on failure keeps the button up so the user can retry.
    auto mark_saved = [dirty_tools]() {
        auto& tool_state = helix::ToolState::instance();
        for (int tool : dirty_tools) {
            tool_state.mark_tool_offsets_saved(tool);
        }
        helix::tune::ChangeTracker::instance().edit([&](helix::tune::ChangeLog& log) {
            for (int tool : dirty_tools) {
                log.tool_z.erase(tool);
            }
        });
    };
    auto on_saved = [mark_saved, ok = std::move(on_success)]() {
        mark_saved();
        if (ok) {
            ok();
        }
    };

    const bool tools_need_save_config =
        !dirty_tools.empty() && helix::tool_offsets::persist_requires_save_config(hw);

    // SAVE_CONFIG restarts Klipper, which a job holding the machine refuses.
    if ((global_dirty || tools_need_save_config) && ps &&
        lv_subject_get_int(ps->print_state().get_machine_motion_blocked_subject()) != 0) {
        spdlog::warn("[ZOffsetUtils] Save needing SAVE_CONFIG refused while a job holds the "
                     "machine");
        if (on_error) {
            on_error(lv_tr("Save the Z-offset after the print: saving restarts Klipper."));
        }
        return;
    }

    if (global_dirty) {
        // Commits its own change AND any tool parameters staged above. A
        // firmware without the apply command cannot save the global offset, but
        // the staged tool parameters still get their SAVE_CONFIG: left staged,
        // the next restart drops them, and a retry fails the same way.
        helix::SharedCallback<void(const std::string&)> on_apply_missing;
        if (tools_need_save_config) {
            on_apply_missing = [api, &save_watch, ps, mark_saved,
                                on_error](const std::string& reason) {
                commit_staged_tool_offsets(
                    api, save_watch, ps,
                    [mark_saved, on_error, reason]() {
                        mark_saved();
                        if (on_error) {
                            on_error(reason);
                        }
                    },
                    on_error);
            };
        }
        // After SAVE_CONFIG's restart the mounted head's own offset comes back
        // with its next pickup, which every print starts with.
        apply_and_save_or(api, save_watch, strategy, std::move(on_saved), on_error, ps,
                          std::move(on_apply_missing), std::move(fold_gcode));
        return;
    }

    if (tools_need_save_config) {
        // Nothing machine-wide to apply, but the staged tool parameters still
        // need committing — and SAVE_CONFIG restarts Klipper.
        commit_staged_tool_offsets(api, save_watch, ps, std::move(on_saved), std::move(on_error));
        return;
    }

    // No SAVE_CONFIG needed on this firmware — SAVE_VARIABLE lands immediately,
    // so the write IS the acknowledgement.
    on_saved();
}

std::string firmware_managed_offset_gcode(double z_mm, const PrinterDiscovery& hw,
                                          bool print_active, bool stored_value_known) {
    std::string cmd = fmt::format("SET_GCODE_OFFSET Z={:.3f}", z_mm);
    if (!print_active) {
        const std::string clear = stale_probe_delta_clear_gcode(hw);
        if (!clear.empty()) {
            cmd = clear + "\n" + cmd;
        }
        // An absolute Z= sets the whole offset, so the store has a known base.
        const std::string store = idle_store_gcode(hw);
        if (!store.empty() && stored_value_known) {
            cmd += "\n" + store;
        }
    }
    return cmd;
}

} // namespace helix::zoffset
