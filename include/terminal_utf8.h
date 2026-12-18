// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "utf8_validation.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace helix::terminal {

/// Decode one UTF-8 sequence starting at @p i, which must be inside @p s,
/// advancing @p i past it. A malformed sequence decodes as U+FFFD and advances
/// by one byte, so the text after it still reads.
inline std::uint32_t next_codepoint(std::string_view s, std::size_t& i) {
    const std::optional<helix::text_io::Utf8Sequence> seq = helix::text_io::decode_utf8(s, i);
    if (!seq) {
        ++i;
        return 0xFFFD;
    }
    i += seq->length;
    return seq->codepoint;
}

} // namespace helix::terminal
