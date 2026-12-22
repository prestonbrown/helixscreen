// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_install_roots.cpp
 * @brief Every platform's install root must be searchable
 *
 * `helix::kInstallRoots` is what a log tail, a crash-file read and a local
 * installer search use to find an install they did not start from. A platform
 * missing from it is a device whose logs and crash.txt cannot be recovered from
 * a debug bundle, and nothing about that failure is visible from the device -
 * the bundle uploads successfully with the field simply absent.
 *
 * `assets/config/platforms.json` is the list of platforms that ship, so it is
 * the thing to check against.
 */

#include "../../include/helix_install_roots.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;

namespace {

json load_manifest() {
    std::filesystem::path path =
        std::filesystem::current_path() / "assets" / "config" / "platforms.json";
    INFO("manifest path: " << path.string());
    REQUIRE(std::filesystem::exists(path));
    std::ifstream f(path);
    REQUIRE(f.good());
    json j;
    f >> j;
    return j;
}

bool searchable(const std::string& root) {
    return std::any_of(std::begin(helix::kInstallRoots), std::end(helix::kInstallRoots),
                       [&](const char* known) { return root == known; });
}

bool is_state_root(const std::string& root) {
    return std::any_of(std::begin(helix::kStateRoots), std::end(helix::kStateRoots),
                       [&](const char* known) { return root == known; });
}

} // namespace

TEST_CASE("every root the platform manifest names is one the app looks in",
          "[install-roots][manifest]") {
    const json manifest = load_manifest();
    const auto platforms = manifest.find("platforms");
    REQUIRE(platforms != manifest.end());

    for (auto it = platforms->begin(); it != platforms->end(); ++it) {
        const json& storage = it.value()["storage"];
        CAPTURE(it.key());

        // A relocated platform leaves devices at previous_root until each is migrated. A
        // discovered root is resolved at runtime and has nothing fixed to list.
        for (const char* key : {"root", "previous_root"}) {
            const std::string root = storage.value(key, "");
            if (root.empty() || root[0] != '/')
                continue;
            CAPTURE(key, root);
            CHECK(searchable(root));
        }
        for (const char* key : {"state_root", "previous_state_root"}) {
            const std::string root = storage.value(key, "");
            if (root.empty() || root[0] != '/')
                continue;
            CAPTURE(key, root);
            CHECK(is_state_root(root));
        }
        if (!storage.contains("root_by_firmware"))
            continue;
        for (auto fw = storage["root_by_firmware"].begin(); fw != storage["root_by_firmware"].end();
             ++fw) {
            // Values may describe a conditional ("X if that dir exists, else Y"), so pull
            // out every absolute path that names an install tree.
            const std::string value = fw.value().get<std::string>();
            size_t pos = 0;
            while ((pos = value.find('/', pos)) != std::string::npos) {
                size_t end = value.find_first_of(" ,", pos);
                std::string candidate = value.substr(pos, end - pos);
                pos = (end == std::string::npos) ? value.size() : end;
                if (candidate.size() > 12 &&
                    candidate.rfind("/helixscreen") == candidate.size() - 12) {
                    CAPTURE(fw.key(), candidate);
                    CHECK(searchable(candidate));
                }
            }
        }
    }

    // The AD5M symlinks its whole /data partition into Moonraker's gcodes root, so anything
    // put there shows in the print-file picker unless its top directory is a dot-entry.
    const auto ad5m = platforms->find("ad5m");
    REQUIRE(ad5m != platforms->end());
    const json& storage = ad5m->at("storage");
    const std::string state_root = storage.value("state_root", "");
    const size_t last_slash = state_root.find_last_of('/');
    INFO("ad5m state_root " << state_root);
    REQUIRE(last_slash != std::string::npos);
    CHECK(state_root[last_slash + 1] == '.');
    CHECK(storage.value("cache_dir", "").rfind(state_root + "/", 0) == 0);

    for (auto it = storage.at("log_file_by_firmware").begin();
         it != storage.at("log_file_by_firmware").end(); ++it) {
        if (!it.value().is_string())
            continue; // null = firmware variant has no log of ours
        const std::string log_path = it.value().get<std::string>();
        if (log_path.rfind("/data/", 0) != 0)
            continue; // firmware variants may log outside the shared partition
        INFO("ad5m log (" << it.key() << ") " << log_path);
        CHECK(log_path.rfind(state_root + "/", 0) == 0);
    }
}
