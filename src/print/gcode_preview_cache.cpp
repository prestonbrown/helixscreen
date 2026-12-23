// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_preview_cache.h"

#include "config.h"
#include "helix_fs.h"
#include "i_moonraker_sub_apis.h"
#include "utils/network_validation.h"

#include <cstdio>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace helix::gcode {

namespace {

struct LeaseRegistry {
    std::mutex mutex;
    std::unordered_map<std::string, int> counts;
};

// Never destroyed: the parked viewer handoff is itself a static and releases its
// lease into this registry while statics are torn down at exit.
LeaseRegistry& lease_registry() {
    static auto* reg = new LeaseRegistry();
    return *reg;
}

} // namespace

std::string preview_cache_file_name(const char* prefix, const std::string& file_key) {
    auto* cfg = Config::get_instance();
    const std::string printer =
        cfg->get<std::string>(cfg->df() + "moonraker_host", "localhost") + ":" +
        std::to_string(cfg->get<int>(cfg->df() + "moonraker_port", helix::kDefaultMoonrakerPort));
    return std::string(prefix) +
           std::to_string(std::hash<std::string>{}(printer + '\n' + file_key)) + ".gcode";
}

void preview_cache_retain(const std::string& path) {
    if (path.empty()) {
        return;
    }
    auto& reg = lease_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    ++reg.counts[path];
}

void preview_cache_release(const std::string& path) {
    if (path.empty()) {
        return;
    }
    auto& reg = lease_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.counts.find(path);
    if (it == reg.counts.end()) {
        return;
    }
    if (--it->second <= 0) {
        reg.counts.erase(it);
    }
}

bool preview_cache_in_use(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    auto& reg = lease_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.counts.find(path);
    return it != reg.counts.end() && it->second > 0;
}

bool preview_cache_try_remove(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    auto& reg = lease_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    auto it = reg.counts.find(path);
    if (it != reg.counts.end() && it->second > 0) {
        return false;
    }
    return std::remove(path.c_str()) == 0;
}

size_t preview_cache_sweep_partials(const std::string& cache_dir) {
    if (cache_dir.empty()) {
        return 0;
    }
    auto entries = helix::fs::list_dir(cache_dir);
    if (!entries) {
        return 0;
    }
    const std::string_view suffix = helix::ITransfersAPI::kPartialSuffix;
    size_t removed = 0;
    for (const auto& entry : *entries) {
        if (!entry.is_regular) {
            continue;
        }
        if (entry.name.size() >= suffix.size() &&
            entry.name.compare(entry.name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            if (helix::fs::remove(entry.path)) {
                ++removed;
            }
        }
    }
    return removed;
}

PreviewCacheLease::PreviewCacheLease(std::string path) : path_(std::move(path)) {
    preview_cache_retain(path_);
}

PreviewCacheLease::~PreviewCacheLease() {
    preview_cache_release(path_);
}

PreviewCacheLease::PreviewCacheLease(PreviewCacheLease&& other) noexcept
    : path_(std::move(other.path_)) {
    other.path_.clear();
}

PreviewCacheLease& PreviewCacheLease::operator=(PreviewCacheLease&& other) noexcept {
    if (this != &other) {
        preview_cache_release(path_);
        path_ = std::move(other.path_);
        other.path_.clear();
    }
    return *this;
}

void PreviewCacheLease::reset(std::string new_path) {
    if (new_path == path_) {
        return;
    }
    preview_cache_retain(new_path);
    preview_cache_release(path_);
    path_ = std::move(new_path);
}

bool PreviewCacheLease::release_and_try_remove() {
    if (path_.empty()) {
        return false;
    }
    std::string old = std::move(path_);
    path_.clear();
    preview_cache_release(old);
    return preview_cache_try_remove(old);
}

} // namespace helix::gcode
