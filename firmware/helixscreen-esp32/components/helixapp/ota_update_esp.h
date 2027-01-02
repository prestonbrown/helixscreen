// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Over-the-air update (prestonbrown/helixscreen#2221). The app runs from the board's only app
// slot, so it cannot write the new image itself: it checks the signed channel manifest, and when
// a newer release is served it leaves an install request for the recovery app
// (components/recovery_handoff) and restarts into it. Recovery downloads, verifies and installs
// the release, then starts it. The decisions live in include/system/ota_update.h.

#ifdef __cplusplus
extern "C" {
#endif

/// Lets ota_update_poll() start updates. Off until the app itself boots: the asset recovery
/// screen runs without the printer state an update's checks read.
void ota_update_set_available(bool available);

/// Asks for an update from channel @p channel_index (0 stable, 1 beta, 2 dev). Any thread.
/// The request is taken by the next ota_update_poll().
void ota_update_request(int channel_index);

/// Starts a requested update unless one is running or the printer is in a job. UI thread only:
/// it reads the print lifecycle.
void ota_update_poll(void);

/// True from the moment an update starts until it fails or the board restarts into recovery.
/// Any thread.
bool ota_update_running(void);

/// Reports, once, an update the recovery app gave back without installing it
/// (recovery::unserved_request()) and clears recovery's note. Call before the request is cleared;
/// the notice shows at the next ota_update_poll().
void ota_update_take_unserved(void);
/// Set by the display glue: told true when an update screen comes up (flash is about to be
/// written) and false when it ends, so the panel can hold steady while the cache is off.
void ota_update_set_screen_hook(void (*hook)(bool update_screen_up));

/// Tells the display an update screen is up (true) or has ended (false); a no-op until the
/// hook is set. UI thread only.
void ota_update_screen(bool up);

#ifdef __cplusplus
}
#endif
