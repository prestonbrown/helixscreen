// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "compact_translation_pack.h"

#include "core/file_io.h"

#include <spdlog/spdlog.h>

#include <cstring>
#include <lvgl.h>
#include <map>
#include <memory>
#include <mutex>

namespace helix::ui::compact_pack {

namespace {

std::uint32_t read_u32le(std::string_view data, std::size_t at) {
    const auto* p = reinterpret_cast<const unsigned char*>(data.data() + at);
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

// A file's bytes with the table parsed from them. Heap-allocated once and never
// moved, so the table's pointers into `bytes` stay valid.
struct LoadedTable {
    std::string bytes;
    Table table;
};

std::unique_ptr<LoadedTable> load_table(const std::string& path, std::string_view magic) {
    auto bytes = helix::text_io::read_file(path);
    if (!bytes) {
        spdlog::warn("[CompactPack] Cannot read '{}'", path);
        return nullptr;
    }
    auto loaded = std::make_unique<LoadedTable>();
    loaded->bytes = std::move(*bytes);
    auto table = parse_table(loaded->bytes, magic);
    if (!table) {
        spdlog::warn("[CompactPack] '{}' is not a valid {} table ({} bytes)", path, magic,
                     loaded->bytes.size());
        return nullptr;
    }
    loaded->table = std::move(*table);
    return loaded;
}

// Everything one registered language's LVGL static pack points at.
struct RegisteredPack {
    std::unique_ptr<LoadedTable> values;
    std::string lang;
    const char* languages[2] = {nullptr, nullptr};
    std::vector<const char*> tags;
    std::vector<const char*> translations;
};

// Registered packs and their key tables live until exit: LVGL has no remove API
// and keeps pointers into them.
// A key table is kept as its bytes alone and indexed again for each language
// registered from it, so no index of every key stays resident.
struct Registry {
    std::mutex mutex;
    std::map<std::string, std::unique_ptr<std::string>> keys_by_path;
    std::vector<std::unique_ptr<RegisteredPack>> packs;
};

Registry& registry() {
    // Never destroyed: LVGL still points into it while static destructors run.
    static Registry* r = new Registry;
    return *r;
}

} // namespace

std::uint32_t fnv1a(std::string_view data) {
    std::uint32_t h = 0x811C9DC5u;
    for (unsigned char c : data) {
        h ^= c;
        h *= 0x01000193u;
    }
    return h;
}

std::optional<Table> parse_table(std::string_view data, std::string_view magic) {
    if (data.size() < kHeaderSize || data.substr(0, 4) != magic)
        return std::nullopt;
    const std::uint32_t count = read_u32le(data, 4);
    Table table;
    table.table_hash = read_u32le(data, 8);
    const std::string_view body = data.substr(kHeaderSize);
    if (fnv1a(body) != read_u32le(data, 12))
        return std::nullopt;
    // Every string needs at least its NUL, so a count past the body's size is
    // garbage; refusing it here also bounds the reserve below.
    if (count > body.size())
        return std::nullopt;
    table.strings.reserve(count);
    std::size_t pos = 0;
    while (pos < body.size()) {
        const std::size_t end = body.find('\0', pos);
        if (end == std::string_view::npos)
            return std::nullopt;
        table.strings.push_back(body.data() + pos);
        pos = end + 1;
    }
    if (table.strings.size() != count)
        return std::nullopt;
    return table;
}

bool register_pack(const std::string& lang, const std::string& keys_path,
                   const std::string& values_path) {
    Registry& reg = registry();
    std::lock_guard<std::mutex> lock(reg.mutex);

    auto keys_it = reg.keys_by_path.find(keys_path);
    if (keys_it == reg.keys_by_path.end()) {
        auto bytes = helix::text_io::read_file(keys_path);
        if (!bytes) {
            spdlog::warn("[CompactPack] Cannot read '{}'", keys_path);
            return false;
        }
        keys_it =
            reg.keys_by_path.emplace(keys_path, std::make_unique<std::string>(std::move(*bytes)))
                .first;
    }
    const auto parsed_keys = parse_table(*keys_it->second, kKeysMagic);
    if (!parsed_keys) {
        spdlog::warn("[CompactPack] '{}' is not a valid {} table", keys_path, kKeysMagic);
        return false;
    }
    const Table& keys = *parsed_keys;

    auto pack = std::make_unique<RegisteredPack>();
    pack->values = load_table(values_path, kValuesMagic);
    if (!pack->values)
        return false;
    const Table& values = pack->values->table;
    if (values.table_hash != keys.table_hash || values.strings.size() != keys.strings.size()) {
        spdlog::warn("[CompactPack] '{}' was built for another key table than '{}'", values_path,
                     keys_path);
        return false;
    }

    for (std::size_t i = 0; i < keys.strings.size(); ++i) {
        if (values.strings[i][0] == '\0')
            continue;
        pack->tags.push_back(keys.strings[i]);
        pack->translations.push_back(values.strings[i]);
    }
    pack->tags.push_back(nullptr);
    // LVGL refuses a null array, which an empty vector gives for a language with
    // no translations yet.
    pack->translations.push_back(nullptr);
    // The pack's own arrays now point into the bytes; the index is not needed.
    std::vector<const char*>().swap(pack->values->table.strings);
    pack->lang = lang;
    pack->languages[0] = pack->lang.c_str();

    if (lv_translation_add_static(pack->languages, pack->tags.data(), pack->translations.data()) ==
        nullptr) {
        spdlog::warn("[CompactPack] LVGL refused the pack for '{}'", lang);
        return false;
    }
    spdlog::debug("[CompactPack] Registered '{}': {} of {} keys translated", lang,
                  pack->translations.size() - 1, keys.strings.size());
    reg.packs.push_back(std::move(pack));
    return true;
}

bool register_language(const std::string& lang, const std::string& dir) {
    const std::string own_keys = dir + own_keys_file(lang);
    const std::string values = dir + lang + std::string(kExtension);
    // A zero-byte read only opens the file: whether the language has its own table.
    // One that does not pair is left over from when the language was sparse, on
    // an install whose updates only add files, so the shared table is tried next.
    if (helix::text_io::read_file(own_keys, 0).has_value() && register_pack(lang, own_keys, values))
        return true;
    return register_pack(lang, dir + std::string(kKeysFile), values);
}

std::string own_keys_file(const std::string& lang) {
    return "_keys." + lang + std::string(kExtension);
}

} // namespace helix::ui::compact_pack
