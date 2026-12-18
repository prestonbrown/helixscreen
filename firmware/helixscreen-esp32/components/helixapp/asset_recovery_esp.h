// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The asset partition has no A/B twin, so the app checks at boot that it holds exactly the asset
// image the app was built with (prestonbrown/helixscreen#2221). When it does not (after an
// update, after a rollback, or after an asset write that never finished) the app boots into a
// recovery screen instead of the shell: plain LVGL with the built-in font, since nothing on the
// asset partition can be trusted. On a release build the screen joins the saved WiFi network,
// fetches this version's asset image from the release mirror, checks it against the built-in
// hash while it streams into the partition, and continues the boot without a restart. A dev build's
// assets are published nowhere, so it only asks for a USB reflash (helix::ota::next_recovery_step).

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Whether the `storage` partition's first @p size bytes hash to @p sha256 (lowercase hex).
/// Logs how long the check took.
bool asset_storage_matches(const char* sha256, uint32_t size);

/// Drops the recovery history kept for a confirmed image. ota_health_confirm() calls it whenever
/// the assets are mounted, so a stop the history caused (wrong hashes, too many erases) ends with
/// the next USB flash, and a later app never inherits a count. Writes only when there is a record.
void asset_recovery_forget_history(void);

/// The asset image the recovery screen fetches. Call before asset_recovery_ui().
void asset_recovery_set_image(const char* sha256, uint32_t size);

/// What runs on the UI thread once the fetched assets are written and verified: it mounts
/// them and boots the app in this same run, then asset_recovery_tick() forwards to
/// app_boot_tick(). Call before asset_recovery_ui().
void asset_recovery_set_continue(void (*continue_boot)(void));

/// lvgl_glue_start() hooks for the recovery screen. UI thread only.
void asset_recovery_ui(void);
void asset_recovery_tick(void);

#ifdef __cplusplus
}
#endif
