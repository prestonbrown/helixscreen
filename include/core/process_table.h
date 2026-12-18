// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>
#include <vector>

/**
 * @file process_table.h
 * @brief A one-pass read of the process table under a /proc root.
 *
 * Linux only: on a system without /proc the table is empty. The root is a
 * parameter so tests can point it at a directory of fake <pid>/cmdline files.
 */
namespace helix::proc {

/// One process under a /proc root.
struct ProcMatch {
    long pid = 0;
    std::string cmdline; ///< NULs collapsed to spaces
    std::string exe;     ///< Target of <proc_root>/<pid>/exe ("" when unreadable)
};

/// Collapse a raw /proc/<pid>/cmdline (NUL-separated argv) into one line.
/// Trailing NULs are dropped; embedded ones become single spaces.
std::string decode_proc_cmdline(const std::string& raw);

/// Every process under @p proc_root with a non-empty cmdline (kernel threads
/// have none). Empty on a system without /proc.
std::vector<ProcMatch> read_process_table(const std::string& proc_root = "/proc");

} // namespace helix::proc
