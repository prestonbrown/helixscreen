// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace helix::wifi_backend_wpa_supplicant_detail {
/// The process table the daemon scans read: HELIX_WPA_PROC_ROOT, else /proc.
std::string wpa_proc_root();
/// The `-c <conf>` path of the running wpa_supplicant, "" if none.
std::string detect_wpa_conf_path_from_proc();
/// Ownership and mode of the config at @p path against our own ids, log-safe.
std::string describe_conf_access(const std::string& path);
} // namespace helix::wifi_backend_wpa_supplicant_detail
