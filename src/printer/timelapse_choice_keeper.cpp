// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_choice_keeper.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "i_moonraker_api.h"
#include "print_job_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_timelapse_state.h"
#include "settings_manager.h"
#include "timelapse_recorder.h"

#include <spdlog/spdlog.h>

namespace helix {

namespace {
/// Long enough for the frames of one change (a job's end, a reconnect) to arrive together.
constexpr uint32_t kRestoreDelayMs = 1000;
/// How long after a job ends a report counts as the firmware's own reset.
constexpr uint32_t kResetWindowMs = 15000;
} // namespace

using ui::observe;

TimelapseChoiceKeeper::TimelapseChoiceKeeper(IMoonrakerAPI* api) : api_(api) {
    auto& state = get_printer_state();
    auto& settings = SettingsManager::instance();
    choice_observer_ = observe<int>(
        settings.subject_timelapse_choice(), this,
        [](TimelapseChoiceKeeper*, int) {
            get_printer_state().set_timelapse_choice(
                SettingsManager::instance().get_timelapse_choice());
        },
        settings.get_subjects_lifetime());
    // RAW_PRINT_STATE_OK: the firmware clears the setting when its job ends.
    print_state_observer_ = ui::observe_print_state(
        state.print_state().get_print_state_enum_subject(), this,
        [](TimelapseChoiceKeeper* self, PrintJobState job) {
            const bool has_job = printer_has_job(job);
            if (self->had_job_ && !has_job) {
                self->in_reset_window_ = true;
                self->reset_window_start_ = lv_tick_get();
                self->restore_soon();
            }
            self->had_job_ = has_job;
        },
        state.get_subjects_lifetime());
    firmware_setting_observer_ = observe<int>(
        state.timelapse_state().firmware_setting_subject(), this,
        [](TimelapseChoiceKeeper* self, int setting) { self->on_firmware_report(setting); },
        state.get_subjects_lifetime());
}

void TimelapseChoiceKeeper::on_firmware_report(int setting) {
    const int previous = last_report_;
    last_report_ = setting;
    if (setting < 0) {
        return;
    }
    const bool after_job = in_reset_window_ && lv_tick_elaps(reset_window_start_) < kResetWindowMs;
    // One report after a job's end is the firmware's reset; the next is someone's choice.
    in_reset_window_ = false;
    // The first report after a connect, or the firmware's own reset after a
    // job: hand it the choice. A report while a job runs is that job's.
    if (previous < 0 || after_job) {
        restore_soon();
        return;
    }
    if (timelapse::machine_busy(get_printer_state())) {
        return;
    }
    auto& settings = SettingsManager::instance();
    const auto choice = settings.get_timelapse_choice();
    if (choice && *choice != (setting == 1)) {
        spdlog::info("[Timelapse] Recording set {} on the printer; keeping that as the choice",
                     setting == 1 ? "on" : "off");
        settings.set_timelapse_choice(setting == 1);
    }
}

TimelapseChoiceKeeper::~TimelapseChoiceKeeper() {
    restore_timer_.reset();
}

void TimelapseChoiceKeeper::restore_soon() {
    restore_timer_.reset(lv_timer_create(
        [](lv_timer_t* t) {
            auto* self = static_cast<TimelapseChoiceKeeper*>(lv_timer_get_user_data(t));
            self->restore_timer_.reset();
            self->restore();
        },
        kRestoreDelayMs, this));
    lv_timer_set_repeat_count(restore_timer_.get(), 1);
}

std::string TimelapseChoiceKeeper::restore() {
    auto& state = get_printer_state();
    if (api_ == nullptr || timelapse::machine_busy(state)) {
        return {};
    }
    const auto& timelapse = state.timelapse_state();
    std::string line = timelapse.recorder().restore_line(state, timelapse.inputs());
    if (line.empty()) {
        return {};
    }
    spdlog::info("[Timelapse] Restoring the user's choice: {}", line);
    api_->execute_gcode(
        line, nullptr,
        [line](const MoonrakerError& err) {
            spdlog::warn("[Timelapse] '{}' refused: {}", line, err.message);
        },
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
    return line;
}

} // namespace helix
