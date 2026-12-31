// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file telemetry_manager_internal.h
 * @brief Helpers shared between the TelemetryManager translation units.
 */

#pragma once

#include "json_fwd.h"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>

namespace helix::telemetry_manager_detail {

/// Holds the unsent delta accumulator between hourly saves. Deleted on clean
/// shutdown; present at init() only after an unclean exit.
inline constexpr const char* kAccumulatorFile = "telemetry_snapshot.json";

/// Event kinds that carry a window's activity rather than a point in time.
inline constexpr const char* kDeltaKinds[] = {"panel_usage", "connection_stability",
                                              "screensaver_usage"};

/// Longest screen, dialog or widget id sent; XML component names stay well under it.
inline constexpr size_t kMaxScreenIdLen = 48;

/// A mock printer's sessions describe a printer that does not exist, so counting
/// them would invent devices in the fleet statistics. The user's choice is still
/// saved as made.
bool mock_printer_in_use();

/// The uuid and salt a device identity document holds, or nullopt when it is
/// unreadable or lacks either.
std::optional<std::pair<std::string, std::string>> read_device_identity(const std::string& path);

/// Renames @p path to "<path>.unreadable-<time>" so it is kept and not
/// overwritten. False when it could not be renamed.
bool set_aside_unreadable(const std::string& path);

/// Strip instance suffix for aggregation (e.g., "favorite_macro:2" -> "favorite_macro")
std::string strip_instance_suffix(const std::string& id);

/// [a-z0-9_]{1,max_len}: a value sent as-is that can carry no free text.
bool is_telemetry_identifier(const std::string& value, size_t max_len = 32);

/// Sets printer["detected_model"] to the saved printer type, "user_defined" for a
/// model name the user typed; leaves it unset when no type is known.
void add_detected_model(nlohmann::json& printer);

/// @p id when it is a plain identifier, else "other": a screen, dialog or
/// widget id never carries free text.
std::string screen_key(const std::string& id);

/// The id a home widget is reported under. A plugin's widget is "plugin_widget"
/// (its id is the plugin author's text); an id no built-in widget has is "other".
std::string home_widget_key(const std::string& base_id);

} // namespace helix::telemetry_manager_detail
