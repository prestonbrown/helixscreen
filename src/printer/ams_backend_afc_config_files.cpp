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

AmsBackendAfc::HubConfig AmsBackendAfc::hub_config_unlocked(const std::string& hub) const {
    const auto holds = [&hub](const std::unique_ptr<AfcConfigManager>& config) -> std::string {
        if (!config || !config->is_loaded()) {
            return {};
        }
        for (auto& section : config->parser().get_sections_matching("AFC_hub")) {
            if (hub.empty() || section == "AFC_hub " + hub) {
                return section;
            }
        }
        return {};
    };
    if (auto section = holds(afc_config_); !section.empty()) {
        return {afc_config_.get(), std::move(section)};
    }
    for (const auto& [path, config] : unit_configs_) {
        if (auto section = holds(config); !section.empty()) {
            return {config.get(), std::move(section)};
        }
    }
    return {};
}

bool AmsBackendAfc::any_config_hub_cuts() const {
    const auto cuts = [](const std::unique_ptr<AfcConfigManager>& config) {
        if (!config || !config->is_loaded()) {
            return false;
        }
        const auto& parser = config->parser();
        for (const auto& section : parser.get_sections_matching("AFC_hub")) {
            if (parser.get_bool(section, "cut", false)) {
                return true;
            }
        }
        return false;
    };
    return cuts(afc_config_) ||
           std::any_of(unit_configs_.begin(), unit_configs_.end(),
                       [&cuts](const auto& entry) { return cuts(entry.second); });
}

bool AmsBackendAfc::hub_config_fetch_failed() const {
    using LoadState = AfcConfigManager::LoadState;
    if (unit_listing_state_ == LoadState::Failed ||
        (afc_config_ && afc_config_->load_state() == LoadState::Failed)) {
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
