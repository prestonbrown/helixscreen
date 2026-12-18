// SPDX-License-Identifier: GPL-3.0-or-later

#include "tools_used_cache.h"

#include "app_globals.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <utility>

#include "hv/json.hpp"

namespace helix {

namespace {
std::string cache_file_path() {
    return get_helix_cache_dir("tools_used") + "/cache.json";
}

/// Version 2 adds `sent` to an entry; a version 1 entry reads without it.
constexpr int kCacheFileVersion = 2;

/// Non-negative tool numbers from @p arr; nullopt when any entry is not one.
std::optional<std::set<int>> tool_set_of(const nlohmann::json& arr) {
    std::set<int> tools;
    for (const auto& t : arr) {
        if (!t.is_number() || t.get<int64_t>() < 0) {
            return std::nullopt;
        }
        tools.insert(static_cast<int>(t.get<int64_t>()));
    }
    return tools;
}

std::optional<gcode::ToolsSent> sent_of(const nlohmann::json& j) {
    const nlohmann::json* tools = helix::json_util::find_array(j, "tools");
    if (tools == nullptr) {
        return std::nullopt;
    }
    auto set = tool_set_of(*tools);
    if (!set) {
        return std::nullopt;
    }
    gcode::ToolsSent sent;
    sent.tools = std::move(*set);
    if (const nlohmann::json* named = helix::json_util::find_array(j, "manual_change_tools")) {
        auto marked = tool_set_of(*named);
        if (!marked) {
            return std::nullopt;
        }
        sent.manual_change_tools = std::move(*marked);
    }
    sent.tool_select_macros = helix::json_util::safe_bool(j, "tool_select_macros", false);
    return sent;
}

nlohmann::json json_of(const std::set<int>& tools) {
    nlohmann::json arr = nlohmann::json::array();
    for (int t : tools) {
        arr.push_back(t);
    }
    return arr;
}
} // namespace

bool ToolsUsedCache::load_from_disk() {
    loaded_ = true; // never retry within this instance
    const std::string path = cache_file_path();
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        return false; // cold cache — normal on first run
    }
    std::string data;
    char buf[4096];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        data.append(buf, n);
    }
    std::fclose(f);

    const auto j = nlohmann::json::parse(data, nullptr, false);
    if (j.is_discarded()) {
        spdlog::warn("[ToolsUsedCache] Corrupt cache file, starting cold: not valid JSON");
        entries_.clear();
        return false;
    }
    auto* it = helix::json_util::find_object(j, "entries");
    if (it == nullptr) {
        return false;
    }
    helix::json_util::for_each_member(*it, [&](const std::string& key, const nlohmann::json& e) {
        const auto size = helix::json_util::read_field<uint64_t>(e, "size");
        const auto mtime = helix::json_util::read_field<int64_t>(e, "mtime");
        const nlohmann::json* tools_arr = helix::json_util::find_array(e, "tools");
        if (!size || !mtime || !tools_arr) {
            return; // drop malformed entry, keep the rest
        }
        const FileVersion version{*size, static_cast<time_t>(*mtime)};
        auto tools = tool_set_of(*tools_arr);
        if (!tools) {
            return;
        }
        Entry stored{std::move(*tools), std::nullopt};
        if (const nlohmann::json* sent = helix::json_util::find_object(e, "sent")) {
            stored.sent = sent_of(*sent);
        }
        entries_.put(key, version, std::move(stored));
    });
    return true;
}

void ToolsUsedCache::save_to_disk() {
    helix::json_util::ObjectBuilder entries;
    for (const auto& [key, e] : entries_.entries()) {
        helix::json_util::ObjectBuilder out;
        out.add("size", static_cast<long long>(e.version.size_bytes))
            .add("mtime", static_cast<long long>(e.version.modified))
            .add("tools", json_of(e.value.tools));
        if (const auto& sent = e.value.sent) {
            helix::json_util::ObjectBuilder sent_json;
            sent_json.add("tools", json_of(sent->tools))
                .add("manual_change_tools", json_of(sent->manual_change_tools))
                .add("tool_select_macros", sent->tool_select_macros);
            out.add("sent", sent_json.build());
        }
        entries.add(key.c_str(), out.build());
    }
    helix::json_util::ObjectBuilder file;
    file.add("v", kCacheFileVersion).add("entries", entries.build());
    const nlohmann::json j = file.build();
    const std::string path = cache_file_path();
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        spdlog::warn("[ToolsUsedCache] Cannot write {}", path);
        return;
    }
    const std::string out = helix::json_util::safe_dump(j);
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
}

std::optional<std::set<int>> ToolsUsedCache::lookup(const std::string& file_path,
                                                    FileVersion version) {
    if (!loaded_) {
        load_from_disk();
    }
    // A miss, or stale: same key, changed file.
    if (const Entry* e = entries_.lookup(file_path, version)) {
        return e->tools;
    }
    return std::nullopt;
}

std::optional<gcode::ToolsSent> ToolsUsedCache::lookup_sent(const std::string& file_path,
                                                            FileVersion version) {
    if (!loaded_) {
        load_from_disk();
    }
    if (const Entry* e = entries_.lookup(file_path, version)) {
        return e->sent;
    }
    return std::nullopt;
}

void ToolsUsedCache::store(const std::string& file_path, FileVersion version,
                           const std::set<int>& tools, std::optional<gcode::ToolsSent> sent) {
    if (!loaded_) {
        load_from_disk();
    }
    if (!sent) {
        if (const Entry* e = entries_.lookup(file_path, version)) {
            sent = e->sent;
        }
    }
    entries_.put(file_path, version, Entry{tools, std::move(sent)});
    entries_.evict(MAX_ENTRIES);
    save_to_disk();
}

void ToolsUsedCache::store_sent(const std::string& file_path, FileVersion version,
                                const gcode::ToolsSent& sent) {
    if (!loaded_) {
        load_from_disk();
    }
    const Entry* e = entries_.lookup(file_path, version);
    if (e == nullptr) {
        return;
    }
    entries_.put(file_path, version, Entry{e->tools, sent});
    save_to_disk();
}

ToolsUsedCache& tools_used_cache() {
    static ToolsUsedCache cache;
    return cache;
}

} // namespace helix
