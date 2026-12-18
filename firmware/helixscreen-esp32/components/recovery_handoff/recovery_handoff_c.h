// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The handoff calls the HelixScreen app's C code makes (main/ota_health.c).

#ifdef __cplusplus
extern "C" {
#endif

/// Drops any install request left in NVS. A confirmed app calls it: a request that outlived its
/// install (a power cut between writing it and restarting, or before recovery cleared it) would
/// otherwise run the next time recovery starts, perhaps over a release flashed since by USB.
void recovery_handoff_clear_request(void);

#ifdef __cplusplus
}
#endif
