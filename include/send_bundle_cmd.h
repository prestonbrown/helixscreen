// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "json_fwd.h"

#include <string>

namespace helix {

/// The HTTP address of the Moonraker the active printer in @p settings (settings.json)
/// points at; this host's own when it names none.
std::string moonraker_url_from_settings(const nlohmann::json& settings);

/**
 * @brief `--send-debug-bundle`: sends a bundle from the command line and prints its share code
 *
 * For a HelixScreen that does not start. Runs beside a live or dead one: before the
 * instance lock, config, display and LVGL, it only reads files and Moonraker. The logs
 * come from disk, or from the journal or syslog.
 *
 * @return 0 when the bundle was sent, else 1
 */
int run_send_debug_bundle();

} // namespace helix
