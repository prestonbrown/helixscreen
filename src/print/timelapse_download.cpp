// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_download.h"

#include "helix_fs.h"
#include "i_moonraker_sub_apis.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <fcntl.h>
#include <functional>
#include <sys/stat.h>

namespace helix::timelapse {

namespace {

constexpr size_t kMaxNameTail = 96;

bool is_name_byte(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '_' || c == '.';
}

bool ends_with(std::string_view s, std::string_view suffix) {
    return s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix;
}

} // namespace

std::string local_download_name(std::string_view printer, std::string_view server_name) {
    std::string key;
    key.reserve(printer.size() + 1 + server_name.size());
    key.append(printer).push_back('\n');
    key.append(server_name);
    const size_t hash = std::hash<std::string>{}(key);

    const size_t sep = server_name.find_last_of("/\\");
    std::string_view last =
        sep == std::string_view::npos ? server_name : server_name.substr(sep + 1);
    if (last.size() > kMaxNameTail) {
        last = last.substr(last.size() - kMaxNameTail);
    }
    std::string tail;
    tail.reserve(last.size());
    for (const char c : last) {
        tail.push_back(is_name_byte(c) ? c : '_');
    }
    tail.erase(0, tail.find_first_not_of('.'));
    if (tail.empty()) {
        tail = "video";
    }
    return fmt::format("{:016x}_{}", static_cast<uint64_t>(hash), tail);
}

DownloadRefusal check_download(const DownloadCheck& check) {
    if (check.needs_platform_tls) {
        return DownloadRefusal::NeedsTls;
    }
    if (check.listed_size > 0 && check.free_bytes &&
        (*check.free_bytes < kDownloadHeadroomBytes ||
         check.listed_size > *check.free_bytes - kDownloadHeadroomBytes)) {
        return DownloadRefusal::NoSpace;
    }
    return DownloadRefusal::None;
}

int64_t download_progress_step(uint64_t received, uint64_t size) {
    if (size == 0) {
        return static_cast<int64_t>(received / (1024 * 1024));
    }
    return static_cast<int64_t>(std::min<uint64_t>(received * 100 / size, 100));
}

bool reuse_local_copy(std::optional<uint64_t> on_disk_size, uint64_t listed_size) {
    return listed_size > 0 && on_disk_size && *on_disk_size == listed_size;
}

std::vector<std::string> downloads_to_evict(std::vector<LocalCopy> copies, size_t keep) {
    std::vector<std::string> evict;
    std::vector<LocalCopy> complete;
    for (auto& copy : copies) {
        if (ends_with(copy.name, ITransfersAPI::kPartialSuffix)) {
            evict.push_back(std::move(copy.name));
        } else {
            complete.push_back(std::move(copy));
        }
    }
    std::sort(complete.begin(), complete.end(), [](const LocalCopy& a, const LocalCopy& b) {
        if (a.last_used_ns != b.last_used_ns) {
            return a.last_used_ns > b.last_used_ns;
        }
        return a.name > b.name;
    });
    for (size_t i = keep; i < complete.size(); ++i) {
        evict.push_back(std::move(complete[i].name));
    }
    return evict;
}

size_t prune_downloads(const std::string& dir, size_t keep) {
    const auto entries = fs::list_dir(dir);
    if (!entries) {
        return 0;
    }
    std::vector<LocalCopy> copies;
    for (const auto& entry : *entries) {
        if (entry.is_regular) {
            copies.push_back({entry.name, fs::mtime_ns(entry.path).value_or(0)});
        }
    }
    size_t removed = 0;
    for (const auto& name : downloads_to_evict(std::move(copies), keep)) {
        if (fs::remove(fs::join_path(dir, name))) {
            ++removed;
            spdlog::debug("[Timelapse Download] Deleted old copy {}", name);
        }
    }
    return removed;
}

void mark_used(const std::string& path) {
    // A null times array sets both timestamps to now.
    if (utimensat(AT_FDCWD, path.c_str(), nullptr, 0) != 0) {
        spdlog::debug("[Timelapse Download] Could not mark {} used", path);
    }
}

} // namespace helix::timelapse
