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
    // RAW_PRINT_STATE_OK: the firmware takes the setting only once its job has ended.
    print_state_observer_ = ui::observe_print_state(
        state.print_state().get_print_state_enum_subject(), this,
        [](TimelapseChoiceKeeper* self, PrintJobState) { self->restore_soon(); },
        state.get_subjects_lifetime());
    recorder_observer_ = observe<int>(
        state.timelapse_state().recorder_subject(), this,
        [](TimelapseChoiceKeeper* self, int) { self->restore_soon(); },
        state.get_subjects_lifetime());
    // A firmware that clears the setting at a job's end, or comes back from a
    // restart without it, reports it here.
    firmware_setting_observer_ = observe<int>(
        state.timelapse_state().firmware_setting_subject(), this,
        [](TimelapseChoiceKeeper* self, int) { self->restore_soon(); },
        state.get_subjects_lifetime());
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
    // RAW_PRINT_STATE_OK: the firmware refuses a change while it holds a job.
    if (api_ == nullptr || printer_has_job(state.print_state().get_print_job_state())) {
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
