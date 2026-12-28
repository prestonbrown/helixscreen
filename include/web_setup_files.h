// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

/// Web Setup's Files tab: HelixScreen's log and debug bundle
/// (docs/devel/WEB_SETUP.md, "Log and debug bundle").
namespace helix {
struct BundleResult;
}

namespace helix::web_setup {

/// `GET log?lines=N`: lines when none are asked for, and the most a request may ask for.
inline constexpr int kDefaultLogLines = 500;
inline constexpr int kMaxLogLines = 2000;
/// How much of a file one download piece reads.
inline constexpr size_t kDownloadPieceBytes = 64 * 1024;
/// A log line longer than this is left out whole, kLongLineMarker in its place.
inline constexpr size_t kMaxLogLineBytes = 8 * 1024;
inline constexpr const char* kLongLineMarker = "[REDACTED_LONG_LINE]";
/// Free space a bundle or an upload must leave behind on the disk it is written to.
inline constexpr uint64_t kSpareDiskBytes = 1024 * 1024;
/// A Ready bundle younger than this is handed back instead of made again.
inline constexpr int64_t kBundleReuseSeconds = 5 * 60;
/// The least time between two bundles: each walks the host and writes flash.
inline constexpr int64_t kBundleCooldownSeconds = 60;
/// The bundle's file name in FilesEndpoint::Env::bundle_dir.
inline constexpr const char* kBundleFileName = "debug-bundle.json.gz";

/// The value of @p name in @p query (`a=1&b=2`), undecoded; empty when absent.
std::string query_param(const std::string& query, std::string_view name);

/// The text of @p query's `lines` value clamped to 1..kMaxLogLines; kDefaultLogLines when
/// it is absent or not a number.
int log_lines_from_query(const std::string& query);

/**
 * @brief A text file, each whole line passed through a redactor, a piece at a time
 *
 * Reads only as far as the file's size when it was opened, so a log still being
 * written cannot make a download endless.
 */
class RedactedFileDownload : public SetupDownload {
  public:
    using Redact = std::function<std::string(const std::string& line)>;
    /// Null when @p path cannot be opened.
    static std::shared_ptr<RedactedFileDownload> open(const std::string& path, Redact redact);
    Piece next(std::string& out) override;

  private:
    RedactedFileDownload() = default;
    std::ifstream in_;
    uint64_t remaining_ = 0;
    std::string carry_;     ///< A line not yet ended by a newline
    bool skipping_ = false; ///< Inside an over-long line, dropped up to its newline
    Redact redact_;
};

/// A file as it is, up to its size when it was opened.
class FileDownload : public SetupDownload {
  public:
    /// Null when @p path cannot be opened, or is a symlink, a FIFO, a device or a folder:
    /// only a regular file at that very path is served.
    static std::shared_ptr<FileDownload> open(const std::string& path);
    ~FileDownload() override;
    Piece next(std::string& out) override;

  private:
    FileDownload() = default;
    int fd_ = -1;
    uint64_t remaining_ = 0;
};

/// One piece, made by @p make on the download worker the first time it is asked for.
class MadeDownload : public SetupDownload {
  public:
    explicit MadeDownload(std::function<std::string()> make) : make_(std::move(make)) {}
    Piece next(std::string& out) override;

  private:
    std::function<std::string()> make_;
};

/// Free bytes for an unprivileged writer on the disk holding @p dir; 0 when unknown.
uint64_t disk_free_bytes(const std::string& dir);

/// Writes @p bytes to @p path through a temp file beside it, renamed into place once
/// whole; nothing is left at either name when it fails. Refuses when the disk would
/// keep less than kSpareDiskBytes free (@p free_bytes of the directory).
bool write_file_atomically(const std::string& path, const std::vector<uint8_t>& bytes,
                           const std::function<uint64_t(const std::string& dir)>& free_bytes,
                           std::string& error);

/**
 * @brief The log and debug bundle routes
 *
 * handle() runs on the UI thread, like every Web Setup route; it never reads a file
 * there: the log is read by the download it hands back, on the server's download
 * worker, and the bundle is made on HttpExecutor::slow(), as Settings > Help makes one.
 */
class FilesEndpoint {
  public:
    struct Env {
        /// The newest @p lines lines of the log, redacted. Download worker thread.
        std::function<std::string(int lines)> log_tail;
        /// The file the app writes its log to now; empty when it logs elsewhere. UI thread.
        std::function<std::string()> log_file;
        /// Redacts one log line. Download worker thread.
        RedactedFileDownload::Redact redact_line;
        /// Where the bundle is written: real storage beside the config dir.
        std::string bundle_dir;
        /// UI thread: reads what only the main thread may and hands back the work that
        /// makes the gzip bundle, which runs on a worker.
        std::function<std::function<std::vector<uint8_t>()>()> prepare_bundle;
        /// UI thread: makes a bundle and sends it to the developers, then calls @p done on
        /// the UI thread. A refusal calls it before this returns.
        std::function<void(std::function<void(const BundleResult&)> done)> send_bundle;
        /// Runs work on the bundle worker (HttpExecutor::slow()).
        std::function<void(std::function<void()>)> run_slow;
        /// Runs work on the UI thread (ui::queue_update).
        std::function<void(std::function<void()>)> to_ui;
        /// Free bytes on the disk holding a directory.
        std::function<uint64_t(const std::string& dir)> free_bytes;
        /// Seconds since the epoch, for the bundle's timestamp.
        std::function<int64_t()> now_unix;
        /// Seconds on a clock no wall-clock change moves, for the reuse and cooldown
        /// spacing.
        std::function<int64_t()> now_steady;
    };

    explicit FilesEndpoint(Env env);

    /// One of the log or bundle routes. UI thread.
    SetupReply handle(SetupRoute route, const std::string& body, const std::string& query);

    /// Deletes the bundle and drops one being made: the server stopped, or every paired
    /// browser was forgotten. UI thread.
    void forget();

  private:
    enum class BundleState { Idle, Working, Ready, Failed };
    struct Bundle {
        BundleState state = BundleState::Idle;
        uint64_t size = 0;
        int64_t created = 0;
        int64_t created_steady = 0; ///< Env::now_steady when it was ready
        std::string error;
        /// Moves on every forget() and start, so a finished build that is no longer
        /// wanted is thrown away.
        uint64_t generation = 0;
    };

    enum class SendState { Idle, Sending, Sent, Failed };
    struct Send {
        SendState state = SendState::Idle;
        std::string share_code;
        std::string text; ///< The outcome in words
    };

    SetupReply bundle_status() const;
    SetupReply send_bundle();
    void drop_bundle(); ///< Deletes the bundle and drops one being made
    SetupReply start_bundle();
    std::string bundle_path() const;

    Env env_;
    /// When the last bundle was started (Env::now_steady), kept across forget().
    int64_t last_start_ = 0;
    bool started_any_ = false;
    /// Shared with the build's completion, which holds it weakly.
    std::shared_ptr<Bundle> bundle_ = std::make_shared<Bundle>();
    /// The last send. forget() replaces it, so an answer still on its way is dropped.
    std::shared_ptr<Send> send_ = std::make_shared<Send>();
};

/// The endpoint's Env in the app: the log through DebugBundleCollector's redaction,
/// the bundle through DebugBundleCollector::prepare and build_compressed, written to
/// `<config dir>/web_setup/`.
FilesEndpoint::Env app_files_env();

} // namespace helix::web_setup
