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
 * hands it the user's choice back (timelapse::Recorder::restore_line())
 * whenever the firmware reports a setting, a job ends or the recorder changes,
 * and no job holds the machine. It also feeds the choice from SettingsManager
 * into PrinterState. Lives for the app; main thread only.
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

    IMoonrakerAPI* api_;
    ObserverGuard choice_observer_;
    ObserverGuard print_state_observer_;
    ObserverGuard recorder_observer_;
    ObserverGuard firmware_setting_observer_;
    ui::LvglTimerGuard restore_timer_;
};

} // namespace helix
