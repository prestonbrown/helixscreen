// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <cstdint>
#include <functional>
#include <string>

/// Web Setup's sound theme routes, the Files tab's uploads
/// (docs/devel/WEB_SETUP.md, "Sound themes").
namespace helix::web_setup {

/// The largest sound theme file an upload may carry; the shipped ones are under 13 KB.
inline constexpr size_t kMaxSoundThemeBytes = 64 * 1024;

/// A theme name a browser may use: 1 to 32 of `[a-z0-9_-]`, so it never forms a path.
bool is_valid_theme_name(const std::string& name);

/// Renames @p from to @p to unless @p to exists, atomically: renameat2 with
/// RENAME_NOREPLACE, or link() and unlink() where the kernel or filesystem has no
/// renameat2. False, with @p from left in place, when @p to exists or the move fails.
bool rename_no_replace(const std::string& from, const std::string& to);

/**
 * @brief One file arriving: written to `<final>.part` beside its destination, moved
 * into place by finish() only once @p validate accepts it
 *
 * Destroyed before a successful finish(), it removes the temp file. Event loop thread.
 */
class FileUpload : public SetupUpload {
  public:
    using Validate = std::function<bool(const std::string& path)>;
    /// Null when the temp file cannot be created. @p on_placed runs once the file is in
    /// place, on the thread that called finish().
    static std::shared_ptr<FileUpload> open(const std::string& final_path, Validate validate,
                                            std::string reply_name,
                                            std::function<void()> on_placed = {});

    /// Where a finished upload goes, or, with @p final_path empty, the @p status and
    /// reason it is refused with.
    struct Verdict {
        std::string final_path;
        std::string reason;
        int status = 400;
    };
    using Check = std::function<Verdict(const std::string& tmp_path)>;
    using Placed = std::function<void(const std::string& final_path)>;
    /// Writes to @p tmp_path; at finish() @p check reads it and names its place, for a
    /// file whose name depends on what arrived (an image's extension). @p on_placed gets
    /// the path the file was moved to.
    static std::shared_ptr<FileUpload> open_checked(const std::string& tmp_path, Check check,
                                                    std::string reply_name, Placed on_placed = {});
    ~FileUpload() override;

    bool write(const char* data, size_t size) override;
    SetupReply finish() override;

  private:
    FileUpload() = default;
    std::string tmp_path_;
    int fd_ = -1;
    bool write_failed_ = false;
    Check check_;
    std::string reply_name_;
    Placed on_placed_;
    bool done_ = false;
};

/**
 * @brief List, upload, download and delete sound themes
 *
 * User themes live in `user_dir` (`helix::writable_path("sounds")`), where
 * SoundManager::get_available_themes() already looks; an upload never replaces a file
 * there and never shadows a shipped theme. handle() runs on the UI thread.
 */
class SoundsEndpoint {
  public:
    struct Env {
        std::string user_dir;
        std::string shipped_dir;
        /// The theme the device plays now. UI thread.
        std::function<std::string()> active_theme;
        /// Whether the file at a path is a theme the app would load. Event loop thread.
        std::function<bool(const std::string& path)> valid_theme;
        /// Free bytes on the disk holding a directory.
        std::function<uint64_t(const std::string& dir)> free_bytes;
        /// The theme list changed (an upload landed, a theme was deleted): the device's
        /// own Sound Theme list is refreshed, so an open dropdown never offers a stale
        /// list whose index names another theme. Any thread.
        std::function<void()> themes_changed;
    };

    explicit SoundsEndpoint(Env env);

    /// For UploadSound, @p body is the request's Content-Length.
    SetupReply handle(SetupRoute route, const std::string& body, const std::string& query);

  private:
    bool user_theme_exists(const std::string& name) const;
    bool shipped_theme_exists(const std::string& name) const;
    Env env_;
};

/// The endpoint's Env in the app: the writable and shipped sound dirs, SoundManager's
/// current theme, and SoundThemeParser for validation.
SoundsEndpoint::Env app_sounds_env();

} // namespace helix::web_setup
