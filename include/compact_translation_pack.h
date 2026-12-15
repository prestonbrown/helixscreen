// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * Compact translation packs, the ESP32 firmware's form of ui_xml/translations/.
 *
 * One key table (`_keys.hxtr`) holds every English tag once; each language's
 * value table (`<lang>.hxtr`) holds only its translations, string i translating
 * key i, empty where the language has none. A language translating under half
 * the keys (a regional variant) has a key table of its own, `_keys.<lang>.hxtr`.
 * scripts/compact_translation_pack.py writes them and documents the layout;
 * docs/devel/TRANSLATION_SYSTEM.md § "Compact packs (ESP32)".
 */
namespace helix::ui::compact_pack {

constexpr std::string_view kKeysMagic = "HXK1";
constexpr std::string_view kValuesMagic = "HXV1";
constexpr std::size_t kHeaderSize = 16;
constexpr std::string_view kKeysFile = "_keys.hxtr";
constexpr std::string_view kExtension = ".hxtr";

/// One decoded table: its strings point into the bytes it was parsed from.
struct Table {
    std::uint32_t table_hash = 0;
    std::vector<const char*> strings;
};

std::uint32_t fnv1a(std::string_view data);

/// Parses a key or value table. nullopt for a wrong magic, a body whose hash
/// differs, or a string count that does not match the header, so a truncated or
/// garbled file never yields a table. @p data must outlive the result.
std::optional<Table> parse_table(std::string_view data, std::string_view magic);

/**
 * Registers @p lang's translations with LVGL from a key table and value table
 * on disk. Both files' bytes stay held for the rest of the process, since LVGL
 * keeps pointers into them; the key table is read once and shared by every
 * language registered from it. Keys with no value are left out of the pack, so
 * their lookup falls back to the key as with an XML pack.
 *
 * Registers again each time it is called, so a caller registers a language once:
 * ensure_translation_loaded() guards that with its loaded-locale set.
 *
 * @return false, registering nothing, when either file is missing or fails
 *         parse_table(), or the value table was built for another key table.
 */
bool register_pack(const std::string& lang, const std::string& keys_path,
                   const std::string& values_path);

/// The file name of @p lang's own key table, `_keys.<lang>.hxtr`.
std::string own_keys_file(const std::string& lang);

/**
 * Registers @p lang from the packs in @p dir (ending in '/'): its value table
 * with its own key table when it has one that pairs, else with the shared
 * `_keys.hxtr`.
 * Same contract as register_pack().
 */
bool register_language(const std::string& lang, const std::string& dir);

} // namespace helix::ui::compact_pack
