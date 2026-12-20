// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "async_lifetime_guard.h"
#include "klipper_config_parser.h"

#include <deque>
#include <functional>
#include <optional>
#include <string>

namespace helix {
class IMoonrakerAPI;
}

/**
 * @brief Manages AFC configuration files with download/upload and dirty tracking
 *
 * Wraps KlipperConfigParser with file transfer operations via IMoonrakerAPI
 * and tracks whether the in-memory config has unsaved modifications.
 *
 * Usage:
 *   AfcConfigManager mgr(&api);
 *   mgr.load("AFC/AFC.cfg", [](bool ok, const std::string& err) { ... });
 *   mgr.write_key("AFC_hub Turtle_1", "afc_bowden_length", "500",
 *                 [](bool ok, const std::string& err) { ... });
 */
class AfcConfigManager {
  public:
    using Callback = std::function<void(bool success, const std::string& error)>;

    /// Where the last load() stands.
    enum class LoadState {
        Pending, ///< not loaded yet, or still loading
        Loaded,
        Missing, ///< the printer has no such file
        Failed,  ///< the fetch failed twice for another reason (network, server)
    };

    explicit AfcConfigManager(helix::IMoonrakerAPI* api);
    AfcConfigManager(helix::IMoonrakerAPI* api, helix::LifetimeToken token);
    ~AfcConfigManager() = default;

    /// Load a config file from the printer via Moonraker.
    /// filename is relative to config root, e.g., "AFC/AFC.cfg". A failure other than a
    /// missing file is retried once.
    void load(const std::string& filename, Callback on_done);

    /// Set @p key in @p section, and write it into the file the copy was loaded from: the
    /// file is fetched again, only that key changes in it, and that is written back, so edits
    /// made elsewhere since the load stay. A file that no longer has the section, or the key
    /// the copy had, is left alone and the write refused. Writes run one at a time, in order. The
    /// copy shows the new value from the call; a failed write puts the key back to the file as last
    /// read.
    void write_key(const std::string& section, const std::string& key, const std::string& value,
                   Callback on_done);

    /// Load directly from a string (for testing or when content is already available).
    /// Sets loaded state and stores content as the baseline for discard.
    void load_from_string(const std::string& content, const std::string& filename);

    /// Access the parsed config for reading/modifying values.
    KlipperConfigParser& parser();
    const KlipperConfigParser& parser() const;

    /// Returns true if any modifications have been made since last load/save.
    bool has_unsaved_changes() const;

    /// Explicitly mark the config as having unsaved changes.
    void mark_dirty();

    /// Revert to the last-loaded state, clearing all modifications.
    void discard_changes();

    /// Returns true if a config file has been loaded (via load() or load_from_string()).
    bool is_loaded() const;

    [[nodiscard]] LoadState load_state() const {
        return state_;
    }

    /// Returns the filename of the currently loaded config.
    const std::string& loaded_filename() const;

  private:
    helix::IMoonrakerAPI* api_;
    std::optional<helix::LifetimeToken> token_; ///< Lifetime token from owning backend
    KlipperConfigParser parser_;
    std::string original_content_; ///< Content at last load/save (baseline for discard)
    std::string loaded_filename_;
    bool dirty_{false};
    bool loaded_{false};
    LoadState state_{LoadState::Pending};

    struct PendingWrite {
        std::string section;
        std::string key;
        std::string value;
        bool had_key; ///< the copy held @p key when the write was asked for
        Callback on_done;
    };
    std::deque<PendingWrite> writes_; ///< front() is in flight

    /// Run @p fn on the main thread: deferred through the owner's @p token, or now without one.
    static void on_main(const std::optional<helix::LifetimeToken>& token, const char* tag,
                        std::function<void()> fn);
    void start_write();
    void write_into(const std::string& fresh);
    /// End the front write; @p written is the file as uploaded, when the write landed.
    void finish_write(bool ok, const std::string& err, const std::string* written);
    void load_attempt(const std::string& filename, Callback on_done, int retries_left);
};
