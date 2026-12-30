// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_config_manager.h"

#include "i_moonraker_api.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>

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

    spdlog::debug("[AfcConfigManager] Loading config file: {}", filename);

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

void AfcConfigManager::write_key(const std::string& section, const std::string& key,
                                 const std::string& value, Callback on_done) {
    const auto keys = parser_.get_keys(section);
    const bool had_key = std::find(keys.begin(), keys.end(), key) != keys.end();
    parser_.set(section, key, value);
    dirty_ = true;
    writes_.push_back({section, key, value, had_key, std::move(on_done)});
    if (writes_.size() == 1) {
        start_write();
    }
}

void AfcConfigManager::on_main(const std::optional<helix::LifetimeToken>& token, const char* tag,
                               std::function<void()> fn) {
    if (token) {
        token->defer(tag, std::move(fn));
    } else {
        fn();
    }
}

void AfcConfigManager::start_write() {
    if (!api_) {
        finish_write(false, "No API connection", nullptr);
        return;
    }
    // Callbacks run on the HTTP thread and touch nothing of this until the owner's token
    // brings them to the main thread.
    auto token = token_;
    api_->transfers().download_file(
        "config", loaded_filename_,
        [this, token](const std::string& fresh) {
            on_main(token, "AfcConfigManager::write_read", [this, fresh]() { write_into(fresh); });
        },
        [this, token](const MoonrakerError& err) {
            on_main(token, "AfcConfigManager::write_read_err",
                    [this, msg = err.message]() { finish_write(false, msg, nullptr); });
        });
}

void AfcConfigManager::write_into(const std::string& fresh) {
    const PendingWrite& w = writes_.front();
    KlipperConfigParser file;
    file.parse(fresh);
    std::string refusal;
    if (!file.has_section(w.section)) {
        refusal = fmt::format("{} no longer has [{}]", loaded_filename_, w.section);
    } else if (w.had_key) {
        const auto keys = file.get_keys(w.section);
        if (std::find(keys.begin(), keys.end(), w.key) == keys.end()) {
            refusal =
                fmt::format("{} no longer has {} in [{}]", loaded_filename_, w.key, w.section);
        }
    }
    if (!refusal.empty()) {
        spdlog::warn("[AfcConfigManager] Not writing {}: {}", w.key, refusal);
        finish_write(false, refusal, nullptr);
        return;
    }
    file.set(w.section, w.key, w.value);
    std::string content = file.serialize();
    spdlog::info("[AfcConfigManager] Writing {} = {} to {}", w.key, w.value, loaded_filename_);
    auto token = token_;
    api_->transfers().upload_file(
        "config", loaded_filename_, content,
        [this, token, content]() {
            on_main(token, "AfcConfigManager::write_done",
                    [this, content]() { finish_write(true, "", &content); });
        },
        [this, token](const MoonrakerError& err) {
            on_main(token, "AfcConfigManager::write_err",
                    [this, msg = err.message]() { finish_write(false, msg, nullptr); });
        });
}

void AfcConfigManager::finish_write(bool ok, const std::string& err, const std::string* written) {
    PendingWrite w = std::move(writes_.front());
    writes_.pop_front();
    if (ok && written) {
        original_content_ = *written;
    } else {
        spdlog::error("[AfcConfigManager] Failed to write {} to '{}': {}", w.key, loaded_filename_,
                      err);
        // The key goes back to the file as last read; writes still queued keep theirs.
        KlipperConfigParser last;
        last.parse(original_content_);
        if (last.has_section(w.section)) {
            parser_.set(w.section, w.key, last.get(w.section, w.key));
        }
        for (const auto& queued : writes_) {
            parser_.set(queued.section, queued.key, queued.value);
        }
    }
    dirty_ = !writes_.empty();
    // The next write starts before this one's answer: a callback that queues a write must
    // find it queued behind a running one, not start it a second time.
    if (!writes_.empty()) {
        start_write();
    }
    if (w.on_done) {
        w.on_done(ok, err);
    }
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

void AfcConfigManager::mark_dirty() {
    dirty_ = true;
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
