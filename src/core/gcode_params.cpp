// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/gcode_params.h"

#include <cctype>

namespace helix::gcode {

namespace {

bool is_space(char c) {
    return c == ' ' || c == '\t';
}

} // namespace

std::optional<std::string> gcode_param_value(std::string_view line, std::string_view key) {
    std::string needle(key);
    needle += '=';
    size_t pos = line.find(needle);
    while (pos != std::string_view::npos && pos > 0 && !is_space(line[pos - 1])) {
        pos = line.find(needle, pos + 1);
    }
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    const size_t start = pos + needle.size();
    if (start >= line.size()) {
        return std::nullopt;
    }
    const char quote = line[start];
    if (quote == '"' || quote == '\'') {
        const size_t close = line.find(quote, start + 1);
        if (close == std::string_view::npos || close == start + 1) {
            return std::nullopt;
        }
        return std::string(line.substr(start + 1, close - start - 1));
    }
    const size_t end = line.find_first_of(" \t", start);
    return std::string(
        line.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start));
}

namespace {

/// An optional sign, then digits with at most one decimal point, and at least
/// one digit: what Klipper keeps whole as a traditional parameter's value.
bool is_plain_number(std::string_view value) {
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

} // namespace

bool is_traditional_gcode(std::string_view command) {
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

std::optional<std::string> gcode_param_arg(std::string_view command, std::string_view key,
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

size_t gcode_comment_pos(std::string_view line) {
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
