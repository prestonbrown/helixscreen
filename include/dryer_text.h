// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The words every drying surface uses for a preset and a running cycle: the AMS
// dryer page, the chamber dryer row and modal, the bed-drying modal. One source,
// so a preset or a countdown reads the same wherever it appears.

#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace helix {

/// A drying preset's name as the Filament panel names materials. A preset named for
/// a filament compatibility group reads as its members ("ABS_ASA" is "ABS/ASA");
/// any other name, such as a backend's own, is shown as given.
[[nodiscard]] std::string drying_preset_display_name(std::string_view name);

/// "ABS/ASA · 60°C · 4h": a preset as a list offers it. @p temp_c and @p minutes are
/// what the dryer will run, already clamped to its range by the caller.
[[nodiscard]] std::string drying_preset_label(std::string_view name, float temp_c, int minutes);

/// "37/45°C · 3:59 left": a running cycle's chamber temperature against its target and
/// the time left. A target of 0 or below shows the temperature alone, and a cycle with
/// no known end (@p remaining_min 0 or below) drops the time.
[[nodiscard]] std::string drying_cycle_text(float current_c, float target_c, int remaining_min);

/// "3:59 left", or "45 min left" under an hour: the time part of drying_cycle_text().
[[nodiscard]] std::string drying_time_left_text(int remaining_min);

/// The separator between the parts of a drying line.
inline constexpr std::string_view kDryingTextSeparator = " \xC2\xB7 ";

/// @p minutes as the hours a duration field shows: whole hours bare ("4"), anything
/// else to two places with trailing zeros dropped ("4.5", "4.33").
[[nodiscard]] std::string format_duration_hours(int minutes);

/// The minutes a duration field's hours stand for, rounded to the nearest minute.
/// nullopt for a blank, unreadable, zero or negative entry.
[[nodiscard]] std::optional<int> parse_duration_hours(const char* text);

} // namespace helix
