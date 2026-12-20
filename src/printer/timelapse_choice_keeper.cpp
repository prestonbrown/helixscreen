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
/// Long enough for the status frame that follows a print's end to arrive.
constexpr uint32_t kRestoreDelayMs = 5000;
/// How often a printer that has not reported its setting is asked again.
constexpr int kRestoreAttempts = 6;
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
    // RAW_PRINT_STATE_OK: the firmware clears its setting when the printer's job ends.
    print_state_observer_ = ui::observe_print_state(
        state.print_state().get_print_state_enum_subject(), this,
        [](TimelapseChoiceKeeper* self, PrintJobState job) {
            const bool has_job = printer_has_job(job);
            if (self->had_job_ && !has_job) {
                self->restore_attempts_ = 0;
                self->restore_soon();
            }
            self->had_job_ = has_job;
        },
        state.get_subjects_lifetime());
    recorder_observer_ = observe<int>(
        state.timelapse_state().recorder_subject(), this,
        [](TimelapseChoiceKeeper* self, int kind) {
            if (kind != static_cast<int>(timelapse::RecorderKind::None)) {
                self->restore_attempts_ = 0;
                self->restore_soon();
            }
        },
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
            const auto& in = get_printer_state().timelapse_state().inputs();
            if (in.choice && !in.firmware_setting && !in.firmware_option_id.empty() &&
                ++self->restore_attempts_ < kRestoreAttempts) {
                self->restore_soon();
                return;
            }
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
