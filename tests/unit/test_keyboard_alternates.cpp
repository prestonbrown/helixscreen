// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_keyboard_alternates.cpp
 * @brief Long-press alternate characters and session MRU reordering
 *
 * Covers KeyboardManager::find_alternatives() and promote_alternative(): the
 * shipped mapping, and the "last character you picked becomes this key's default"
 * behaviour that backs the multi-character ',' and '.' keys.
 *
 * KeyboardManager is a process-wide singleton and alt_order_ persists for the
 * lifetime of the test binary, so no assertion depends on the starting order.
 */

#include "ui_keyboard_manager.h"

#include <algorithm>
#include <set>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

namespace {

/// Alternates for a key as a std::string ("" when the key has none).
std::string alts(char key) {
    const char* a = KeyboardManager::instance().find_alternatives(key);
    return a ? std::string(a) : std::string();
}

/// Character multiset of a key's alternates, for order-independent comparison.
std::multiset<char> alt_set(char key) {
    std::string s = alts(key);
    return std::multiset<char>(s.begin(), s.end());
}

} // namespace

TEST_CASE("Keyboard alternates: every letter offers one character in either case",
          "[ui][keyboard_alt]") {
    for (char lower = 'a'; lower <= 'z'; ++lower) {
        INFO("key " << lower);
        CHECK(alts(lower).size() == 1);
        CHECK(alts(lower) == alts(static_cast<char>(lower - 'a' + 'A')));
    }
    // Published in docs/user/guide/getting-started.md.
    const std::pair<char, const char*> documented[] = {
        {'f', "_"}, {'h', "-"}, {'j', "+"}, {'a', "@"}, {'q', "1"}, {'p', "0"}, {'m', "?"}};
    for (const auto& [key, expected] : documented) {
        INFO("key " << key);
        CHECK(alts(key) == expected);
    }
    // Compared as sets: an earlier case may have promoted one of them.
    CHECK(alt_set(',') == std::multiset<char>({'=', '<', '>'}));
    CHECK(alt_set('.') == std::multiset<char>({'/', '[', ']'}));
    CHECK(KeyboardManager::instance().find_alternatives(' ') == nullptr);
    CHECK(KeyboardManager::instance().find_alternatives('1') == nullptr);
    CHECK(KeyboardManager::instance().find_alternatives(0) == nullptr);
}

TEST_CASE("Keyboard MRU: a promoted character moves to the front of its key only",
          "[ui][keyboard_alt]") {
    auto& kb = KeyboardManager::instance();
    const std::multiset<char> commas = alt_set(',');
    const std::string dot = alts('.');

    for (char picked : {'<', '>', '=', '<', '<'}) {
        CAPTURE(picked);
        kb.promote_alternative(',', picked);
        CHECK(alts(',').front() == picked);
        CHECK(alt_set(',') == commas);
    }
    CHECK(alts('.') == dot);

    const std::string before = alts(',');
    kb.promote_alternative(',', 'Z'); // not one of the key's own
    kb.promote_alternative(',', 0);
    CHECK(alts(',') == before);
    kb.promote_alternative('.', ']');
    CHECK(alts(',') == before);
    CHECK(alts('.').front() == ']');

    kb.promote_alternative('f', '@'); // belongs to 'a'
    CHECK(alts('f') == "_");
    kb.promote_alternative(' ', 'x');
    CHECK(kb.find_alternatives(' ') == nullptr);
}
