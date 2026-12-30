// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_config_manager.h"

#include "i_moonraker_api.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>

AfcConfigManager::AfcConfigManager(helix::IMoonrakerAPI* api) : api_(api) {}

AfcConfigManager::AfcConfigManager(helix::IMoonrakerAPI* api, helix::LifetimeToken token,
                                   std::string filename)
    : api_(api), token_(std::move(token)), loaded_filename_(std::move(filename)) {}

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

void AfcConfigManager::load_from_string(const std::string& content, const std::string& filename) {
    original_content_ = content;
    loaded_filename_ = filename;
    loaded_ = true;
    state_ = LoadState::Loaded;
    rebuild_copy();
}

void AfcConfigManager::rebuild_copy() {
    parser_ = KlipperConfigParser();
    parser_.parse(original_content_);
    for (const auto& w : writes_) {
        w.edit(parser_);
    }
    dirty_ = !writes_.empty();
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

void AfcConfigManager::edit(Edit change, Callback on_done) {
    change(parser_);
    dirty_ = true;
    writes_.push_back({std::move(change), std::move(on_done)});
    if (writes_.size() == 1) {
        start_write();
    }
}

void AfcConfigManager::write_key(const std::string& section, const std::string& key,
                                 const std::string& value, Callback on_done) {
    const auto has_key = [](const KlipperConfigParser& p, const std::string& sec,
                            const std::string& k) {
        const auto keys = p.get_keys(sec);
        return std::find(keys.begin(), keys.end(), k) != keys.end();
    };
    const bool had_key = has_key(parser_, section, key);
    edit(
        [this, section, key, value, had_key, has_key](KlipperConfigParser& file) -> std::string {
            if (!file.has_section(section)) {
                return fmt::format("{} no longer has [{}]", loaded_filename_, section);
            }
            if (had_key && !has_key(file, section, key)) {
                return fmt::format("{} no longer has {} in [{}]", loaded_filename_, key, section);
            }
            file.set(section, key, value);
            return {};
        },
        std::move(on_done));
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
    KlipperConfigParser file;
    std::string refusal;
    if (!file.parse(fresh)) {
        refusal = fmt::format("{} could not be read", loaded_filename_);
    } else {
        refusal = writes_.front().edit(file);
    }
    if (!refusal.empty()) {
        spdlog::warn("[AfcConfigManager] Not writing {}: {}", loaded_filename_, refusal);
        finish_write(false, refusal, &fresh);
        return;
    }
    const std::string content = file.serialize();
    spdlog::info("[AfcConfigManager] Writing {} ({} bytes)", loaded_filename_, content.size());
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

void AfcConfigManager::finish_write(bool ok, const std::string& err, const std::string* file_now) {
    PendingWrite done = std::move(writes_.front());
    writes_.pop_front();
    if (!ok) {
        spdlog::error("[AfcConfigManager] Writing {} failed: {}", loaded_filename_, err);
    }
    if (file_now) {
        // The file is there as it now reads, whether or not a load ever reached it.
        original_content_ = *file_now;
        loaded_ = true;
        state_ = LoadState::Loaded;
    }
    rebuild_copy();
    // The next write starts before the answer: an answer that queues an edit of its own
    // then finds the queue busy instead of starting a second write beside this one.
    if (!writes_.empty()) {
        start_write();
    }
    if (done.on_done) {
        done.on_done(ok, err);
    }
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
