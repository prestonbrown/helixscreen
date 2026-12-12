// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_config_manager.h"

#include "i_moonraker_api.h"

#include <spdlog/spdlog.h>

AfcConfigManager::AfcConfigManager(helix::IMoonrakerAPI* api) : api_(api) {}

AfcConfigManager::AfcConfigManager(helix::IMoonrakerAPI* api, helix::LifetimeToken token)
    : api_(api), token_(std::move(token)) {}

void AfcConfigManager::load(const std::string& filename, Callback on_done) {
    load_attempt(filename, std::move(on_done), 1);
}

void AfcConfigManager::load_attempt(const std::string& filename, Callback on_done,
                                    int retries_left) {
    if (!api_) {
        spdlog::error("[AfcConfigManager] Cannot load '{}': no API connection", filename);
        state_ = LoadState::Failed;
        if (on_done) {
            on_done(false, "No API connection");
        }
        return;
    }

    spdlog::info("[AfcConfigManager] Loading config file: {}", filename);

    auto token = token_;
    api_->transfers().download_file(
        "config", filename,
        // Download success — runs on HttpExecutor bg thread.
        [this, token, filename, on_done](const std::string& content) {
            auto apply = [this, filename, content, on_done]() {
                spdlog::debug("[AfcConfigManager] Downloaded '{}' ({} bytes)", filename,
                              content.size());
                load_from_string(content, filename);
                if (on_done) {
                    on_done(true, "");
                }
            };
            if (token) {
                token->defer("AfcConfigManager::load_done", std::move(apply));
            } else {
                apply();
            }
        },
        // Download error — also bg thread; the retry and the user callback run on main.
        [this, token, filename, on_done, retries_left](const MoonrakerError& err) {
            const bool missing =
                err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.is_not_found();
            spdlog::error("[AfcConfigManager] Failed to download '{}': {}{}", filename, err.message,
                          missing || retries_left == 0 ? "" : " (retrying)");
            auto msg = err.message;
            auto deliver = [this, filename, on_done, msg, missing, retries_left]() {
                if (!missing && retries_left > 0) {
                    load_attempt(filename, on_done, retries_left - 1);
                    return;
                }
                state_ = missing ? LoadState::Missing : LoadState::Failed;
                if (on_done) {
                    on_done(false, msg);
                }
            };
            if (token) {
                token->defer("AfcConfigManager::load_err", std::move(deliver));
            } else {
                deliver();
            }
        });
}

void AfcConfigManager::save(const std::string& filename, Callback on_done) {
    if (!api_) {
        spdlog::error("[AfcConfigManager] Cannot save '{}': no API connection", filename);
        if (on_done) {
            on_done(false, "No API connection");
        }
        return;
    }

    std::string content = parser_.serialize();
    spdlog::info("[AfcConfigManager] Saving config file: {} ({} bytes)", filename, content.size());

    auto token = token_;
    api_->transfers().upload_file(
        "config", filename, content,
        // Upload success — runs on HttpExecutor bg thread.
        [this, token, filename, content, on_done]() {
            auto apply = [this, filename, content, on_done]() {
                spdlog::info("[AfcConfigManager] Successfully saved '{}'", filename);
                // Update baseline so discard would revert to this saved state
                original_content_ = content;
                loaded_filename_ = filename;
                dirty_ = false;
                if (on_done) {
                    on_done(true, "");
                }
            };
            if (token) {
                token->defer("AfcConfigManager::save_done", std::move(apply));
            } else {
                apply();
            }
        },
        // Upload error — also bg thread; marshal the user callback to main.
        [token, filename, on_done](const MoonrakerError& err) {
            spdlog::error("[AfcConfigManager] Failed to save '{}': {}", filename, err.message);
            if (!on_done)
                return;
            auto msg = err.message;
            auto deliver = [on_done, msg]() { on_done(false, msg); };
            if (token) {
                token->defer("AfcConfigManager::save_err", std::move(deliver));
            } else {
                deliver();
            }
        });
}

void AfcConfigManager::load_from_string(const std::string& content, const std::string& filename) {
    original_content_ = content;
    loaded_filename_ = filename;
    dirty_ = false;
    loaded_ = true;
    state_ = LoadState::Loaded;
    parser_ = KlipperConfigParser();
    parser_.parse(content);
}

KlipperConfigParser& AfcConfigManager::parser() {
    return parser_;
}

const KlipperConfigParser& AfcConfigManager::parser() const {
    return parser_;
}

bool AfcConfigManager::has_unsaved_changes() const {
    return dirty_;
}

void AfcConfigManager::write_key(const std::string& section, const std::string& key,
                                 const std::string& value, Callback on_done) {
    parser_.set(section, key, value);
    dirty_ = true;
    save(loaded_filename_, [this, on_done](bool ok, const std::string& err) {
        if (!ok) {
            discard_changes();
        }
        if (on_done) {
            on_done(ok, err);
        }
    });
}

void AfcConfigManager::discard_changes() {
    parser_ = KlipperConfigParser();
    if (!original_content_.empty()) {
        parser_.parse(original_content_);
    }
    dirty_ = false;
}

bool AfcConfigManager::is_loaded() const {
    return loaded_;
}

const std::string& AfcConfigManager::loaded_filename() const {
    return loaded_filename_;
}
