// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

class DisplayManager; // NAMESPACE_OK: DisplayManager is a global class

namespace helix {

/// Reports display sleep and wake to firmware that switches its lights with the
/// screen (display_report::SleepReporter). Once per process, after the display exists.
void wire_display_sleep_report(::DisplayManager& display);

} // namespace helix
