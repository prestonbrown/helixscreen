// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "status_snapshot_freshness.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {

uint64_t StatusSnapshotFreshness::start() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    written_.clear();
    recording_ = true;
    return ++generation_;
}

void StatusSnapshotFreshness::stop() {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    written_.clear();
    recording_ = false;
}

void StatusSnapshotFreshness::note_live(const nlohmann::json& status) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!recording_ || !status.is_object()) {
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

void StatusSnapshotFreshness::deliver_replay(
    uint64_t generation, const nlohmann::json& snapshot,
    const std::function<void(const nlohmann::json&)>& deliver) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (generation == 0) {
        deliver(snapshot);
        return;
    }
    if (generation != generation_ || !recording_) {
        spdlog::debug("[StatusSnapshotFreshness] Dropping replay of snapshot {} (current {}, {})",
                      generation, generation_,
                      recording_ ? "superseded" : "replayed or its connection closed");
        return;
    }
    recording_ = false;
    std::map<std::string, std::set<std::string>> written;
    written.swap(written_);
    if (written.empty() || !snapshot.is_object()) {
        deliver(snapshot);
        return;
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
    deliver(fresh);
}

} // namespace helix
