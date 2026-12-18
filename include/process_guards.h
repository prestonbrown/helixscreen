// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace helix {

/// Snapshot @p path into a fixed static buffer so the SIGTERM handler can
/// unlink(2) the crash-restart marker without constructing anything. Must be
/// called on the main thread at startup, before the handler can fire. A path
/// that does not fit is rejected (the handler then does nothing).
/// @return true if the path was cached.
bool cache_crash_marker_path_for_signal(const std::string& path);

/// Delete the crash-restart marker using only async-signal-safe calls.
/// Callable from a signal handler: no allocation, no std::filesystem, no
/// locking — just unlink(2) on the pre-cached path. A no-op when the path was
/// never cached.
void clear_crash_marker_signal_safe();

/// Delete the crash-restart marker at @p path. Never throws: a marker that is
/// absent is the clean-shutdown norm, and one that cannot be removed (a
/// read-only install, a directory the user cannot write) is logged and left.
void clear_crash_marker(const std::string& path) noexcept;

/// Path of the crash-restart marker, in the writable config dir.
const std::string& crash_marker_path();

/// Starts within kCrashRestartWindowSec of each other that make a crash loop.
inline constexpr size_t kCrashRestartMax = 3;
inline constexpr long long kCrashRestartWindowSec = 120;

/// One recorded start: the kernel boot it ran in and its seconds since that boot.
struct CrashLoopStart {
    std::string boot_id;
    long long since_boot = 0;
};

/// The starts in @p marker_text (one "<boot_id> <seconds since boot>" line each)
/// that count toward a crash loop now: same boot as @p boot_id and at most
/// kCrashRestartWindowSec before @p now_since_boot. A start from another boot, one
/// later than now, and any line that does not parse are dropped. Wall-clock time
/// is never used: boards without an RTC read the same date at every power-on.
std::vector<CrashLoopStart> recent_starts_this_boot(std::string_view marker_text,
                                                    std::string_view boot_id,
                                                    long long now_since_boot);

/// Record a start in boot @p boot_id at @p now_since_boot (seconds since boot) in the
/// marker file at @p marker_path and report whether enough recent starts in this boot
/// accumulated to be a crash loop. A loop removes the marker, sets
/// RuntimeConfig::crash_loop_safe_mode for this run and returns true; otherwise the
/// start is appended.
bool record_start_and_check_crash_loop(const std::string& marker_path, std::string_view boot_id,
                                       long long now_since_boot);

/// record_start_and_check_crash_loop() against the real marker, boot id and boot
/// clock. A no-op in test mode, where automation relaunches the binary rapidly by
/// design.
void crash_loop_detected_and_record();

/// Promote any surviving GPU 3D / GPU blur crash-loop guard file to a persistent
/// block in config, then remove the guard so a later clean run can re-arm it.
void promote_surviving_gpu_guards();

/// Read and delete the watchdog's Safe Mode marker (primary and /tmp fallback
/// paths). @return true if either was present.
bool consume_safe_mode_marker();

} // namespace helix
