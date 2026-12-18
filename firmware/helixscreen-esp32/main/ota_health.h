// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>

// Whether the assets this app was built with are mounted. Set once at boot, before the UI
// thread starts; ota_health_confirm() confirms a new image only when they are.
void ota_health_set_assets_ready(bool ready);

// Call once after the UI is up. On a normal boot: logs slot + version, and with the assets mounted
// drops the asset recovery history (asset_recovery_forget_history()).
// On the first boot after an OTA (PENDING_VERIFY): marks the image valid so the bootloader
// won't roll back, provided its assets are mounted. An image booted into the asset recovery
// screen stays pending until the recovery has fetched its assets and booted the app in the same
// run, which calls this again; or the recovery rolls it back after its bounded tries
// (asset_recovery_esp.h). No restart comes between: the bootloader marks a still-pending image
// aborted on the next boot.
// @p restart_follows: the caller restarts right after, before the UI could show anything. An
// update recovery gave back is then left in NVS, with its request, for the next boot to report.
void ota_health_confirm(bool restart_follows);

// Call before the UI starts. A start the bootloader has not seen confirmed lights the panel no
// brighter than the supply-reset cap until ota_health_confirm() confirms it: a sag as the panel
// lights would reset the board with the image still pending, and the recovery app would take
// the update for one that failed to start (prestonbrown/helixscreen#2356).
void ota_health_hold_backlight_until_confirmed(void);

// The assets hash right but do not mount. A pending image rolls back at once; a confirmed one
// has no slot to return to and only logs.
void ota_health_assets_unusable(void);
