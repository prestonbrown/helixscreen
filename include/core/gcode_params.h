// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace helix::gcode {

/// Value of KEY=value in one G-code command line, read the way Klipper's
/// parameter parser reads it: KEY matches a whole word only (OFFSET= is not
/// read out of TIME_OFFSET=), and a quoted value ('a b' or "a b") comes back
/// without its quotes. nullopt when the key is absent or has no value.
std::optional<std::string> gcode_param_value(std::string_view line, std::string_view key);

/// True when @p command is a traditional G-code command (a letter, then a
/// number: G28, M604, T0), as Klipper's is_traditional_gcode() decides.
/// Klipper reads a traditional command's parameters as letter + value, so
/// they are written S250, never S=250.
bool is_traditional_gcode(std::string_view command);

/// One parameter of @p command written the way Klipper parses it for that
/// command: KEYVALUE for a traditional command, KEY=VALUE otherwise. nullopt
/// when a traditional command cannot carry @p value: Klipper splits its
/// parameters at letters and spaces, so only a plain number survives (S250,
/// X-1.5); 5X100, 1E5 and 220C would each become more than one parameter.
std::optional<std::string> gcode_param_arg(std::string_view command, std::string_view key,
                                           std::string_view value);

/// Where the comment of an extended command (a macro call) starts, or npos:
/// Klipper reads such a line shell-style, so the first `;` or `#` outside
/// quotes ends it and one inside NAME="a;b" is part of the value.
size_t gcode_comment_pos(std::string_view line);

} // namespace helix::gcode
