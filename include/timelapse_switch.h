// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "i_moonraker_api.h"

namespace helix {
class PrinterState;
}

namespace helix::timelapse {

/// Turns timelapse recording on or off for the prints that follow, through
/// whatever records them on this printer: the firmware's own setting where the
/// printer database declares one (Snapmaker U1), else the moonraker-timelapse
/// plugin. Every timelapse switch in the UI goes through here, so they all show
/// and change one setting. The result reaches `timelapse_enabled` when the
/// printer confirms it. Calls on_error with no system able to record.
void set_recording(IMoonrakerAPI& api, PrinterState& state, bool on,
                   IMoonrakerAPI::SuccessCallback on_done, IMoonrakerAPI::ErrorCallback on_error);

} // namespace helix::timelapse
