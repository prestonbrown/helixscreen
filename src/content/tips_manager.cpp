// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "tips_manager.h"

#include "core/data_root_resolver.h"
#include "core/error_reporting.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "lvgl.h"

#include <algorithm>
#include <cctype>
#include <sys/stat.h>

using namespace helix;

TipsManager* TipsManager::instance{nullptr};

TipsManager::TipsManager() {
    // Seed random generator with high-quality entropy
    std::random_device rd;
    random_generator.seed(rd());
}

TipsManager* TipsManager::get_instance() {
    if (instance == nullptr) {
        instance = new TipsManager();
    }
    instance->ensure_loaded();
    return instance;
}

void TipsManager::ensure_loaded() {
    {
        std::lock_guard<std::mutex> lock(tips_mutex);
        if (load_attempted_) {
            return;
        }
        load_attempted_ = true;
    }
    // Deliberately outside the lock above: init() takes tips_mutex itself.
    init(helix::find_readable("printing_tips.json"));
}

bool TipsManager::init(const std::string& tips_path) {
    std::lock_guard<std::mutex> lock(tips_mutex);

    // Reset viewed tips session when reinitializing
    viewed_tip_ids_.clear();

    path = tips_path;
    struct stat buffer;

    if (stat(tips_path.c_str(), &buffer) != 0) {
        NOTIFY_WARNING(lv_tr("Tips database not found"));
        LOG_ERROR_INTERNAL("[TipsManager] Tips file not found: {}", tips_path);
        return false;
    }

    spdlog::debug("[TipsManager] Loading tips from {}", tips_path);
    data = json::parse(helix::text_io::read_file(tips_path).value_or(""), nullptr, false);

    if (data.is_discarded()) {
        data = json();
        NOTIFY_WARNING(lv_tr("Could not parse tips database"));
        LOG_ERROR_INTERNAL("[TipsManager] JSON parse error in {}: not valid JSON", tips_path);
        return false;
    }

    // Validate required fields
    const json* categories = helix::json_util::find_object(data, "categories");
    if (!categories) {
        NOTIFY_WARNING(lv_tr("Tips database format error"));
        LOG_ERROR_INTERNAL(
            "[TipsManager] Invalid tips file: missing or invalid 'categories' field");
        return false;
    }

    // Build cache for fast access
    // Cache the two things the DOM was still being kept alive for, then
    // release it. `data` and tips_cache held the same 105 KB twice for the
    // whole session; only get_version() and get_all_categories() still read
    // the DOM, and both are satisfied by these.
    version_ = helix::json_util::safe_string(data, "version", "unknown");
    categories_.clear();
    for (auto& [category_key, _] : categories->items()) {
        categories_.push_back(category_key);
    }

    build_tips_cache();
    data = json();

    // Reads the cached members, not `data` — it has just been released.
    spdlog::trace("[TipsManager] Loaded {} tips from {} categories (version: {})",
                  tips_cache.size(), categories_.size(), version_);

    return true;
}

void TipsManager::build_tips_cache() {
    tips_cache.clear();

    const json* categories = helix::json_util::find_object(data, "categories");
    if (!categories) {
        spdlog::warn("[TipsManager] No categories found in tips database");
        return;
    }

    for (auto& [category_key, category_obj] : categories->items()) {
        const json* tips = helix::json_util::find_array(category_obj, "tips");
        if (!tips) {
            spdlog::warn("[TipsManager] Category '{}' has no tips array", category_key);
            continue;
        }

        // Iterate through tips in this category
        for (const auto& tip_json : *tips) {
            // A non-object entry would resolve to an all-empty tip that still
            // occupies a slot in the random rotation — drop it instead.
            if (!tip_json.is_object()) {
                spdlog::warn("[TipsManager] Category '{}' has a non-object tip entry; skipping",
                             category_key);
                continue;
            }
            PrintingTip tip = json_to_tip(tip_json, category_key);
            tips_cache.push_back(tip);
        }
    }

    spdlog::trace("[TipsManager] Built cache with {} tips", tips_cache.size());
}

PrintingTip TipsManager::json_to_tip(const json& tip_json, const std::string& category) {
    PrintingTip tip;

    // safe_string, not .value(): .value() throws type_error.302 on a key that is
    // PRESENT with a null value (a missing key is fine). init()'s try/catch
    // spans this call, so a throw is not a crash, but one null field anywhere
    // in the file would abort init() and lose the ENTIRE tips database.
    // Per-field defaults keep the cost to the field.
    tip.id = helix::json_util::safe_string(tip_json, "id");
    tip.title = helix::json_util::safe_string(tip_json, "title");
    tip.content = helix::json_util::safe_string(tip_json, "content");
    tip.difficulty = helix::json_util::safe_string(tip_json, "difficulty");
    tip.priority = helix::json_util::safe_string(tip_json, "priority");
    tip.category = category;

    if (const json* tags = helix::json_util::find_array(tip_json, "tags")) {
        for (const auto& tag : *tags) {
            if (tag.is_string()) {
                tip.tags.push_back(tag.get<std::string>());
            }
        }
    }

    if (const json* related = helix::json_util::find_array(tip_json, "related_settings")) {
        for (const auto& setting : *related) {
            if (setting.is_string()) {
                tip.related_settings.push_back(setting.get<std::string>());
            }
        }
    }

    return tip;
}

PrintingTip TipsManager::get_random_unique_tip() {
    std::lock_guard<std::mutex> lock(tips_mutex);

    if (tips_cache.empty()) {
        spdlog::warn("[TipsManager] No tips available for unique selection");
        return PrintingTip{};
    }

    if (viewed_tip_ids_.size() >= tips_cache.size()) {
        spdlog::info("[TipsManager] All {} tips viewed - resetting session", tips_cache.size());
        viewed_tip_ids_.clear();
    }

    // Build list of unviewed tip *indices* — not full PrintingTip copies. Copying
    // the whole cache into a temporary vector every 60s allocated 4 strings + 2
    // string-vectors per tip, fragmenting the heap on memory-constrained ARM
    // devices and eventually tripping glibc's heap-consistency detector (#771).
    std::vector<size_t> unviewed_indices;
    unviewed_indices.reserve(tips_cache.size());
    for (size_t i = 0; i < tips_cache.size(); ++i) {
        const auto& tip = tips_cache[i];
        if (std::find(viewed_tip_ids_.begin(), viewed_tip_ids_.end(), tip.id) ==
            viewed_tip_ids_.end()) {
            unviewed_indices.push_back(i);
        }
    }

    if (unviewed_indices.empty()) {
        spdlog::error("[TipsManager] Logic error: no unviewed tips found but viewed count < total");
        return PrintingTip{};
    }

    // Select random unviewed tip
    std::uniform_int_distribution<size_t> dist(0, unviewed_indices.size() - 1);
    const PrintingTip& selected = tips_cache[unviewed_indices[dist(random_generator)]];

    viewed_tip_ids_.push_back(selected.id);

    spdlog::trace("[TipsManager] Selected unique tip '{}' ({}/{})", selected.id,
                  viewed_tip_ids_.size(), tips_cache.size());

    return selected; // single copy on return (NRVO when possible)
}

std::vector<PrintingTip> TipsManager::get_tips_by_category(const std::string& category) {
    std::lock_guard<std::mutex> lock(tips_mutex);
    std::vector<PrintingTip> results;

    for (const auto& tip : tips_cache) {
        if (tip.category == category) {
            results.push_back(tip);
        }
    }

    return results;
}

std::vector<std::string> TipsManager::get_all_categories() {
    std::lock_guard<std::mutex> lock(tips_mutex);
    return categories_;
}

size_t TipsManager::get_total_tips() {
    std::lock_guard<std::mutex> lock(tips_mutex);
    return tips_cache.size();
}

std::vector<std::string> TipsManager::get_all_titles() {
    std::lock_guard<std::mutex> lock(tips_mutex);
    std::vector<std::string> titles;
    titles.reserve(tips_cache.size());
    for (const auto& tip : tips_cache) {
        titles.push_back(tip.title);
    }
    return titles;
}

std::string TipsManager::get_version() {
    std::lock_guard<std::mutex> lock(tips_mutex);
    // Captured at load; `data` is released once the cache is built.
    return version_;
}
