// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The terminal decodes typed and pasted text into code points for libvterm.
// A malformed sequence must become U+FFFD and consume one byte, whatever kind
// of malformed it is.

#include "terminal_utf8.h"

#include <array>
#include <cstdint>
#include <string_view>

#include "../catch_amalgamated.hpp"

namespace {

using helix::terminal::next_codepoint;

struct Case {
    std::string_view text;
    std::uint32_t codepoint;
    std::size_t consumed;
};

constexpr Case kCases[]{
    {"a", 0x61, 1},
    {"\x7F", 0x7F, 1},
    {"\xC3\xA9", 0xE9, 2},
    {"\xE2\x82\xAC", 0x20AC, 3},
    {"\xF0\x9F\x98\x80", 0x1F600, 4},
    // A stray continuation byte.
    {"\x80", 0xFFFD, 1},
    // Lead bytes beyond the four-byte range.
    {"\xF8", 0xFFFD, 1},
    {"\xF8\x80\x80\x80", 0xFFFD, 1},
    {"\xFE", 0xFFFD, 1},
    {"\xFF", 0xFFFD, 1},
    // Truncated, overlong, a surrogate, past U+10FFFF, a non-continuation byte.
    {"\xE2\x82", 0xFFFD, 1},
    {"\xC0\x80", 0xFFFD, 1},
    {"\xED\xA0\x80", 0xFFFD, 1},
    {"\xF4\x90\x80\x80", 0xFFFD, 1},
    {"\xE2\x28\xA1", 0xFFFD, 1},
};

} // namespace

TEST_CASE("the terminal decodes one UTF-8 sequence", "[host_terminal][terminal_utf8]") {
    bool all_as_expected = true;
    for (const Case& c : kCases) {
        std::size_t i = 0;
        const std::uint32_t cp = next_codepoint(c.text, i);
        if (cp != c.codepoint || i != c.consumed) {
            INFO("the " << c.text.size() << "-byte input starting at byte "
                        << static_cast<unsigned>(static_cast<unsigned char>(c.text[0]))
                        << " gave U+" << cp << " and consumed " << i << " bytes");
            all_as_expected = false;
        }
    }
    CHECK(all_as_expected);
}

TEST_CASE("the terminal shows each byte of a malformed sequence as U+FFFD",
          "[host_terminal][terminal_utf8]") {
    constexpr std::string_view text = "\xF8\x80\x80\x80";
    std::array<std::uint32_t, 4> seen{};
    std::size_t i = 0;
    std::size_t count = 0;
    while (i < text.size() && count < seen.size()) {
        seen[count++] = next_codepoint(text, i);
    }

    bool four_replacements = count == 4 && i == text.size();
    for (std::size_t k = 0; k < count; ++k) {
        four_replacements = four_replacements && seen[k] == 0xFFFD;
    }
    CHECK(four_replacements);
}
