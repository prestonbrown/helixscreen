// SPDX-License-Identifier: GPL-3.0-or-later

// AFC's unit config files: every AFC/*.cfg but AFC.cfg and AFC_Macro_Vars.cfg. AFC's
// installer writes a unit's [AFC_hub <name>] section into the unit's own file
// (AFC/AFC_Turtle_1.cfg), and printer.cfg reaches them through [include AFC/*.cfg], so listing
// the directory finds them where following AFC.cfg's includes would not.

#include "ams_backend_afc.h"
#include "i_moonraker_api.h"
#include "moonraker_error.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <map>
#include <memory>

namespace {

constexpr const char* kAfcConfigDir = "AFC";

/// A file in AFC/ that may hold a hub section: not AFC.cfg, which load_afc_configs() reads
/// itself, nor AFC_Macro_Vars.cfg, which holds only macro variables.
bool is_unit_config_file(const FileInfo& f) {
    const std::string& name = f.filename;
    constexpr std::string_view kExt = ".cfg";
    return !f.is_dir && name.size() > kExt.size() &&
           name.compare(name.size() - kExt.size(), kExt.size(), kExt) == 0 && name != "AFC.cfg" &&
           name != "AFC_Macro_Vars.cfg";
}

} // namespace

namespace helix {

void AmsBackendAfc::load_afc_unit_configs(std::function<void()> done, int retries_left) {
    auto token = lifetime_.token();
    api_->files().get_directory(
        "config", kAfcConfigDir,
        // Runs on the HTTP thread: the managers are built and loaded on the main thread.
        [this, token, done](const std::vector<FileInfo>& files) {
            std::vector<std::string> paths;
            for (const auto& f : files) {
                if (is_unit_config_file(f)) {
                    paths.push_back(std::string(kAfcConfigDir) + "/" + f.filename);
                }
            }
            token.defer("AmsBackendAfc::unit_configs_listed", [this, done, paths]() {
                unit_listing_state_ = AfcConfigManager::LoadState::Loaded;
                spdlog::debug("[AMS AFC] {} unit config files in {}/", paths.size(), kAfcConfigDir);
                if (paths.empty()) {
                    done();
                    return;
                }
                auto remaining = std::make_shared<size_t>(paths.size());
                for (const auto& path : paths) {
                    auto& config = unit_configs_[path];
                    config = std::make_unique<AfcConfigManager>(api_, lifetime_.token());
                    // AfcConfigManager delivers on the main thread, so the count needs no atomic.
                    config->load(path, [remaining, done, path](bool ok, const std::string& err) {
                        if (!ok) {
                            spdlog::warn("[AMS AFC] Failed to load {}: {}", path, err);
                        }
                        if (--*remaining == 0) {
                            done();
                        }
                    });
                }
            });
        },
        [this, token, done, retries_left](const MoonrakerError& err) {
            const bool missing = moonraker_directory_missing(err);
            token.defer("AmsBackendAfc::unit_configs_list_failed", [this, done, retries_left,
                                                                    missing, msg = err.message]() {
                if (!missing && retries_left > 0) {
                    spdlog::warn("[AMS AFC] Listing {}/ failed: {} (retrying)", kAfcConfigDir, msg);
                    load_afc_unit_configs(done, retries_left - 1);
                    return;
                }
                if (!missing) {
                    spdlog::warn("[AMS AFC] Listing {}/ failed: {}", kAfcConfigDir, msg);
                }
                unit_listing_state_ = missing ? AfcConfigManager::LoadState::Missing
                                              : AfcConfigManager::LoadState::Failed;
                done();
            });
        });
}

std::string AmsBackendAfc::hub_name_of_section(const std::string& section) {
    const size_t end = section.find_last_not_of(" \t");
    if (end == std::string::npos) {
        return {};
    }
    const size_t space = section.find_last_of(" \t", end);
    const size_t start = space == std::string::npos ? 0 : space + 1;
    return section.substr(start, end + 1 - start);
}

std::vector<AfcConfigManager*> AmsBackendAfc::config_files_in_load_order() const {
    std::vector<AfcConfigManager*> files;
    if (afc_config_ && afc_config_->is_loaded()) {
        files.push_back(afc_config_.get());
    }
    for (const auto& [path, config] : unit_configs_) {
        if (config && config->is_loaded()) {
            files.push_back(config.get());
        }
    }
    // [include AFC/*.cfg] reads the glob sorted: AFC.cfg, then AFC_<unit>.cfg.
    std::sort(files.begin(), files.end(), [](const auto* a, const auto* b) {
        return a->loaded_filename() < b->loaded_filename();
    });
    return files;
}

AmsBackendAfc::HubConfig AmsBackendAfc::hub_config_unlocked(const std::string& hub,
                                                            const std::string& key) const {
    const auto files = config_files_in_load_order();
    std::string name = hub;
    HubConfig holder;
    HubConfig with_key;
    for (AfcConfigManager* config : files) {
        const auto& parser = config->parser();
        for (const auto& section : parser.get_sections_matching("AFC_hub")) {
            if (name.empty()) {
                name = hub_name_of_section(section);
            }
            if (hub_name_of_section(section) != name) {
                continue;
            }
            holder = {config, section};
            if (!key.empty()) {
                const auto keys = parser.get_keys(section);
                if (std::find(keys.begin(), keys.end(), key) != keys.end()) {
                    with_key = {config, section};
                }
            }
        }
    }
    return with_key.config ? with_key : holder;
}

bool AmsBackendAfc::any_config_hub_cuts() const {
    // Per hub, the cut value of the last file in load order that sets it.
    std::map<std::string, bool> cut;
    for (const AfcConfigManager* config : config_files_in_load_order()) {
        const auto& parser = config->parser();
        for (const auto& section : parser.get_sections_matching("AFC_hub")) {
            const auto keys = parser.get_keys(section);
            if (std::find(keys.begin(), keys.end(), "cut") != keys.end()) {
                cut[hub_name_of_section(section)] = parser.get_bool(section, "cut", false);
            }
        }
    }
    return std::any_of(cut.begin(), cut.end(), [](const auto& entry) { return entry.second; });
}

bool AmsBackendAfc::hub_config_fetch_failed(bool hub_found) const {
    using LoadState = AfcConfigManager::LoadState;
    // A unit file that did not load may set the hub over what was found, AFC.cfg included.
    if (unit_listing_state_ == LoadState::Failed ||
        (!hub_found && afc_config_ && afc_config_->load_state() == LoadState::Failed)) {
        return true;
    }
    for (const auto& [path, config] : unit_configs_) {
        if (config && config->load_state() == LoadState::Failed) {
            return true;
        }
    }
    return false;
}

} // namespace helix
