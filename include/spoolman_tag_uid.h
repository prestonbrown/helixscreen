// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Spoolman's tag table as a wire format: which servers have it, and the one
// spelling of a tag UID it stores. Header-only, so both the app's pairing
// store and the mock Spoolman read the same rule.

#pragma once

#include "core/text_io.h"

#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

namespace helix::spoolman_tags {

/// The longest UID Spoolman's tag table holds.
inline constexpr std::size_t kMaxUidDigits = 64;

/// A UID as Spoolman stores it: separators (whitespace : _ . -) dropped, an
/// optional 0x prefix dropped, upper case. Empty for a UID that is then empty,
/// not hexadecimal, or longer than kMaxUidDigits, which Spoolman refuses.
[[nodiscard]] inline std::string normalize_uid(std::string_view uid) {
    std::string out;
    out.reserve(uid.size());
    for (const char c : uid) {
        const bool separator = std::isspace(static_cast<unsigned char>(c)) != 0 || c == ':' ||
                               c == '_' || c == '.' || c == '-';
        if (!separator) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
    }
    if (out.rfind("0X", 0) == 0) {
        out.erase(0, 2);
    }
    if (out.empty() || out.size() > kMaxUidDigits) {
        return {};
    }
    for (const char c : out) {
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0) {
            return {};
        }
    }
    return out;
}

/// What a Spoolman version says about the tag table.
enum class TagTable {
    Present, ///< 0.27.0 or later.
    Absent,  ///< An earlier version.
    Unknown, ///< Empty, or not a major.minor version number.
};

[[nodiscard]] inline TagTable tag_table_in(std::string_view version) {
    constexpr int kTagMajor = 0;
    constexpr int kTagMinor = 27;
    if (!version.empty() && (version[0] == 'v' || version[0] == 'V')) {
        version.remove_prefix(1);
    }
    const auto dot = version.find('.');
    if (dot == std::string_view::npos) {
        return TagTable::Unknown;
    }
    const auto major = text_io::parse_leading<int>(version.substr(0, dot));
    const auto minor = text_io::parse_leading<int>(version.substr(dot + 1));
    if (!major || !minor) {
        return TagTable::Unknown;
    }
    return *major > kTagMajor || (*major == kTagMajor && *minor >= kTagMinor) ? TagTable::Present
                                                                              : TagTable::Absent;
}

/// Whether a Spoolman reporting @p version has the tag table.
[[nodiscard]] inline bool has_tag_links(std::string_view version) {
    return tag_table_in(version) == TagTable::Present;
}

} // namespace helix::spoolman_tags
