// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_HAS_PLUGINS

#include "core/update_queue.h"
#include "plugin_host.h"
#include "plugin_test_support.h"
#include "unique_temp_dir.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace helix::plugin::test {

/// The directory this process's plugin hosts keep their settings and their
/// stores in (a plugin's store is <the settings file's directory>/plugin-data/
/// <id>.json). It is this process's own: the shards of a parallel run are
/// separate processes on one /tmp, and at one fixed directory a second shard
/// removes or rewrites a store between the first one's write and its read.
inline helix::test::ScopedTempDir& host_root() {
    static helix::test::ScopedTempDir root("helix-plugin-host-test");
    return root;
}

/// A PluginHost over a FakeBackend and an in-memory settings block.
struct HostRig {
    FakeBackend fake;
    json block;
    int writes = 0;
    std::unique_ptr<PluginHost> host;

    /// @p time_scale multiplies the time each plugin entry may spend; @p dryers is the sink
    /// behind helix.dryer.
    explicit HostRig(json initial = json::object(), size_t budget = size_t(64) << 20,
                     int time_scale = 1,
                     helix::standalone_dryer::IStandaloneDryerSink* dryers = nullptr)
        : block(std::move(initial)) {
        fake.dryers = dryers;
        PluginHost::Deps d;
        d.backend = fake.backend();
        d.read_block = [this] { return block; };
        d.write_block = [this](const json& j) {
            block = j;
            ++writes;
        };
        d.settings_path = host_root().file("settings.json");
        d.helix_version = "1.1.0";
        d.memory_budget = budget;
        d.entry_time_budget *= time_scale;
        d.entry_wall_ceiling *= time_scale;
        register_plugin_event_callback();
        host = std::make_unique<PluginHost>(std::move(d));
    }

    const PluginInfo* info(const std::string& dir) {
        for (const auto& p : host->plugins()) {
            if (p.dir_name == dir)
                return &p;
        }
        return nullptr;
    }
};

/// The /plugins settings block enabling `id` with `perms`.
inline json enabled(const std::string& id, std::vector<std::string> perms) {
    return json{{"enabled", {{id, {{"version", "1.0.0"}, {"permissions", perms}}}}}};
}

/// The /plugins settings block enabling every given id with its permissions.
inline json enabled_all(std::vector<std::pair<std::string, std::vector<std::string>>> ids) {
    json block = json{{"enabled", json::object()}};
    for (auto& [id, perms] : ids)
        block["enabled"][id] = enabled(id, std::move(perms))["enabled"][id];
    return block;
}

inline void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace helix::plugin::test

#endif // HELIX_HAS_PLUGINS
