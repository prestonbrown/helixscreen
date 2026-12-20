// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "core/timer_guard.h"

#include <string>

namespace helix {

class IMoonrakerAPI;

/**
 * @brief Keeps the user's timelapse choice in force on a recorder that forgets it.
 *
 * A firmware that records timelapses itself and clears its setting when each
 * print ends would record nothing for a print another client starts. This
 * hands it the user's choice back (timelapse::Recorder::restore_line()) after
 * a job ends and when the firmware first reports. A report at any other idle
 * moment is a change made elsewhere (the printer's own screen, another
 * client, another HelixScreen) and becomes the choice, so two screens agree
 * instead of overriding each other. It also feeds the choice from
 * SettingsManager into PrinterState. Lives for the app; main thread only.
 */
class TimelapseChoiceKeeper {
  public:
    explicit TimelapseChoiceKeeper(IMoonrakerAPI* api);
    ~TimelapseChoiceKeeper();

    TimelapseChoiceKeeper(const TimelapseChoiceKeeper&) = delete;
    TimelapseChoiceKeeper& operator=(const TimelapseChoiceKeeper&) = delete;

    /// Sends the line that restores the choice, when the printer holds otherwise
    /// and no print holds the machine. @return the line sent, or empty
    std::string restore();

  private:
    /// Restores once the status frames of one change have settled.
    void restore_soon();
    void on_firmware_report(int setting);

    IMoonrakerAPI* api_;
    ObserverGuard choice_observer_;
    ObserverGuard print_state_observer_;
    ObserverGuard firmware_setting_observer_;
    ui::LvglTimerGuard restore_timer_;
    bool had_job_ = false;
    int last_report_ = -1;
    /// When the last job ended; the report that follows soon after is the firmware's reset.
    uint32_t reset_window_start_ = 0;
    bool in_reset_window_ = false;
};

} // namespace helix
