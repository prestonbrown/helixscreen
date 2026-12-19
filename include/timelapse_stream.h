// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A timelapse video on another host, played without a local copy: its bytes
// are read by HTTP range as the decoder asks for them, through a small block
// cache that keeps the index (often at the END of the file) warm across
// seeks. The ffmpeg backend reads it through a loopback URL; the MediaCodec
// backend calls read_at() from its data source.

#include "i_moonraker_sub_apis.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix::timelapse {

/// Why a stream stopped serving bytes.
enum class StreamFault {
    None,
    RangeUnsupported, ///< the server cannot read by parts: download the file instead
    Failed,           ///< HTTP error, malformed answer or lost connection
    Cancelled,        ///< the player closed
};

class StreamLoopbackServer;

/**
 * @brief One remote video's bytes, read by range through a block cache
 *
 * Every method but cancel() may block on the network and is meant for a
 * worker thread; all are thread-safe. A fault is sticky: once a read fails,
 * every later one fails at once.
 */
class StreamedVideo {
  public:
    /// Bytes per cached block: one range request each.
    static constexpr size_t kBlockBytes = 512 * 1024;
    /// Blocks kept, least recently used dropped first.
    static constexpr size_t kCachedBlocks = 8;

    StreamedVideo(std::unique_ptr<IFileRangeReader> reader, std::string name);
    /// Cancels, then stops the loopback server and joins its threads.
    ~StreamedVideo();
    StreamedVideo(const StreamedVideo&) = delete;
    StreamedVideo& operator=(const StreamedVideo&) = delete;

    /// BLOCKING. The file's size; nullopt once the stream has a fault.
    std::optional<uint64_t> size();

    /// BLOCKING. Copies up to @p len bytes at @p offset into @p dst: the count,
    /// 0 at or past the end, -1 once the stream has a fault.
    int64_t read_at(uint64_t offset, uint8_t* dst, size_t len);

    /// Stops the read in flight and every later one. Any thread; never blocks.
    void cancel();

    [[nodiscard]] StreamFault fault() const {
        return static_cast<StreamFault>(fault_.load());
    }

    /// The server's name for the video, for logs and titles.
    [[nodiscard]] const std::string& name() const {
        return name_;
    }

    /// The loopback URL a decoder child reads this video through, starting the
    /// server on the first call. Empty when it cannot start.
    std::string loopback_url();

  private:
    struct Block {
        uint64_t index = 0;
        std::vector<uint8_t> bytes;
        uint64_t last_use = 0;
    };

    /// The cached block @p index, fetched when missing; null on a fault. Caller holds mutex_.
    const Block* block_locked(uint64_t index);
    /// Records @p fault unless one is already recorded.
    void set_fault(StreamFault fault);

    std::unique_ptr<IFileRangeReader> reader_;
    std::string name_;
    std::atomic<int> fault_{static_cast<int>(StreamFault::None)};

    std::mutex mutex_;
    std::optional<uint64_t> size_;
    std::vector<Block> blocks_;
    uint64_t use_clock_ = 0;

    std::mutex server_mutex_;
    std::unique_ptr<StreamLoopbackServer> server_;
    bool server_tried_ = false;
};

// The loopback server's request rules, pure for tests

/// The [first, last] bytes a Range header asks of a file of @p size bytes:
/// "bytes=a-", "bytes=a-b" (b clipped to the end) or "bytes=-n" (the last n).
/// nullopt when the header is malformed, names several ranges, or starts past
/// the end (a 416).
[[nodiscard]] std::optional<std::pair<uint64_t, uint64_t>>
parse_range_header(std::string_view value, uint64_t size);

/// What the loopback server answers a request head with, before any byte of the video.
enum class LoopbackVerdict {
    Serve,      ///< GET or HEAD of the video by its token, naming the server's own address
    NotFound,   ///< any other path, including a wrong token
    Forbidden,  ///< a Host other than the server's own address and port
    BadMethod,  ///< neither GET nor HEAD
    BadRequest, ///< not an HTTP/1.x request line
};

/// Judges a request @p head (the request line and headers, CRLF separated)
/// against the server's @p token, its IPv4 @p address and @p port.
[[nodiscard]] LoopbackVerdict judge_loopback_request(std::string_view head, std::string_view token,
                                                     std::string_view address, int port);

/// The value of header @p name in @p head (case-insensitive name, trimmed
/// value); empty when absent.
[[nodiscard]] std::string_view header_value(std::string_view head, std::string_view name);

} // namespace helix::timelapse
