// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file kernel_log.h
 * @brief Reading the kernel's log ring, shared by the debug bundle and the watchdog
 */

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace helix::kernel_log {

/// Since-boot timestamp in seconds from a leading "[    5.140900]" stamp (as dmesg
/// and kmsg_record_to_line() format it). Requires the decimal point, so a task-table
/// PID bracket ("[  4086]") in a stampless log never matches.
std::optional<double> stamp_seconds(std::string_view line);

/// One /dev/kmsg record ("6,339,5140900,-;message") in dmesg's
/// "[    5.140900] message" form; "" for a continuation line.
std::string kmsg_record_to_line(const std::string& record);

/// Stream the whole kernel log ring into @p sink one line at a time, in dmesg's
/// "[seconds.micros] text" form: `dmesg` first, then /dev/kmsg without blocking.
/// Returns the source that answered ("dmesg" or "/dev/kmsg"), or "" when neither
/// is readable here (dmesg_restrict without CAP_SYSLOG, or no kernel log at all).
/// @p discard runs when a `dmesg` that already sent lines then failed: what @p sink
/// took from it is to be dropped before /dev/kmsg sends the ring again.
std::string read_lines(const std::function<void(std::string)>& sink,
                       const std::function<void()>& discard);

} // namespace helix::kernel_log
