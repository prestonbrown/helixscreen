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
 * hands it the user's choice back once a print ends and once the printer
 * connects (timelapse::Recorder::restore_line()), and feeds the choice from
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
    /// Restores once the firmware has had time to report; a printer that has
    /// not reported yet is asked again a few times.
    void restore_soon();

    IMoonrakerAPI* api_;
    ObserverGuard choice_observer_;
    ObserverGuard print_state_observer_;
    ObserverGuard recorder_observer_;
    ui::LvglTimerGuard restore_timer_;
    int restore_attempts_ = 0;
    bool had_job_ = false;
};

} // namespace helix
