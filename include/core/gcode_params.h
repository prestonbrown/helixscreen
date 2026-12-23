// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace helix::gcode {

/// An optional sign, then digits with at most one decimal point, and at least
/// one digit: what Klipper keeps whole as a traditional parameter's value.
inline bool is_plain_number(std::string_view value) {
    size_t i = 0;
    if (i < value.size() && (value[i] == '-' || value[i] == '+')) {
        ++i;
    }
    bool digit = false;
    bool dot = false;
    for (; i < value.size(); ++i) {
        const char c = value[i];
        if (std::isdigit(static_cast<unsigned char>(c))) {
            digit = true;
        } else if (c == '.' && !dot) {
            dot = true;
        } else {
            return false;
        }
    }
    return digit;
}

/// True when @p command is a traditional G-code command (a letter, then a
/// number: G28, M604, T0), as Klipper's is_traditional_gcode() decides.
/// Klipper reads a traditional command's parameters as letter + value, so
/// they are written S250, never S=250.
inline bool is_traditional_gcode(std::string_view command) {
    const size_t end = command.find_first_of(" \t");
    const std::string_view cmd = command.substr(0, end);
    if (cmd.size() < 2 || !std::isalpha(static_cast<unsigned char>(cmd[0])) ||
        !std::isdigit(static_cast<unsigned char>(cmd[1]))) {
        return false;
    }
    bool seen_dot = false;
    for (size_t i = 2; i < cmd.size(); ++i) {
        const char c = cmd[i];
        if (c == '.' && !seen_dot) {
            seen_dot = true;
        } else if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }
    return true;
}

/// One parameter of @p command written the way Klipper parses it for that
/// command: KEYVALUE for a traditional command, KEY=VALUE otherwise. nullopt
/// when a traditional command cannot carry @p value: Klipper splits its
/// parameters at letters and spaces, so only a plain number survives (S250,
/// X-1.5); 5X100, 1E5 and 220C would each become more than one parameter.
inline std::optional<std::string> gcode_param_arg(std::string_view command, std::string_view key,
                                                  std::string_view value) {
    std::string arg(key);
    if (!is_traditional_gcode(command)) {
        arg += '=';
    } else {
        if (!is_plain_number(value)) {
            return std::nullopt;
        }
    }
    arg += value;
    return arg;
}

/// Where the comment of an extended command (a macro call) starts, or npos:
/// Klipper reads such a line shell-style, so the first `;` or `#` outside
/// quotes ends it and one inside NAME="a;b" is part of the value.
inline size_t gcode_comment_pos(std::string_view line) {
    char quote = '\0';
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '\\' && quote != '\'') {
            ++i; // the next character is taken as it is
        } else if (quote != '\0') {
            quote = c == quote ? '\0' : quote;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == ';' || c == '#') {
            return i;
        }
    }
    return std::string_view::npos;
}

} // namespace helix::gcode
