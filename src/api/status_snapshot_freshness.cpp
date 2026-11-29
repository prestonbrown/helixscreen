// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "status_snapshot_freshness.h"

#include "hv/json.hpp"

namespace helix {

void StatusSnapshotFreshness::start() {
    std::lock_guard<std::mutex> lock(mutex_);
    written_.clear();
    recording_ = true;
}

void StatusSnapshotFreshness::note_live(const nlohmann::json& status) {
    if (!status.is_object()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_) {
        return;
    }
    for (auto obj = status.begin(); obj != status.end(); ++obj) {
        if (!obj.value().is_object()) {
            continue;
        }
        auto& fields = written_[obj.key()];
        for (auto field = obj.value().begin(); field != obj.value().end(); ++field) {
            fields.insert(field.key());
        }
    }
}

nlohmann::json StatusSnapshotFreshness::fresh_part(const nlohmann::json& snapshot) {
    std::map<std::string, std::set<std::string>> written;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        written.swap(written_);
        recording_ = false;
    }
    if (written.empty() || !snapshot.is_object()) {
        return snapshot;
    }
    nlohmann::json fresh = nlohmann::json::object();
    for (auto obj = snapshot.begin(); obj != snapshot.end(); ++obj) {
        const auto seen = written.find(obj.key());
        if (seen == written.end() || !obj.value().is_object()) {
            fresh[obj.key()] = obj.value();
            continue;
        }
        nlohmann::json kept = nlohmann::json::object();
        for (auto field = obj.value().begin(); field != obj.value().end(); ++field) {
            if (seen->second.count(field.key()) == 0) {
                kept[field.key()] = field.value();
            }
        }
        if (!kept.empty()) {
            fresh[obj.key()] = std::move(kept);
        }
    }
    return fresh;
}

} // namespace helix
