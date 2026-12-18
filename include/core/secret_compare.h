// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string_view>

namespace helix {

/// Whether two secrets (tokens, digests) are equal, comparing every byte with no early
/// exit, so the time taken says nothing about where a wrong guess first differs. A
/// length difference returns at once: the lengths compared here are public (a token's
/// or a digest's fixed size).
inline bool secret_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); i++) {
        diff = static_cast<unsigned char>(
            diff | (static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i])));
    }
    return diff == 0;
}

} // namespace helix
