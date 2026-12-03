// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// IFileRangeReader over HTTP: one keep-alive connection per reader, requests
// sent from the reading thread. Network layer only; consumers hold the
// interface from ITransfersAPI::open_range_reader().

#include "i_moonraker_sub_apis.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace hv {
class HttpClient;
}
struct HttpRequest;

namespace helix::http_range {

/// A parsed "Content-Range: bytes first-last/total" (inclusive, total known).
struct ContentRange {
    uint64_t first = 0;
    uint64_t last = 0;
    uint64_t total = 0;
};

/// nullopt for anything but "bytes a-b/total" with a <= b < total.
[[nodiscard]] std::optional<ContentRange> parse_content_range(std::string_view value);

/// How a response's head answers a request for bytes from @p offset.
enum class RangeAnswer {
    Partial,   ///< a 206 whose range starts at @p offset of a file of the expected size
    WholeFile, ///< a 200: the server ignored Range
    PastEnd,   ///< a 416: @p offset is at or past the end
    Unusable,  ///< an error status, a redirect, or a 206 at another offset, of another
               ///< size, or without a valid Content-Range
};

/// Classifies @p status and its Content-Range @p range for a request at
/// @p offset. @p known_total is the size earlier answers gave, 0 before the first.
[[nodiscard]] RangeAnswer classify_range_answer(int status,
                                                const std::optional<ContentRange>& range,
                                                uint64_t offset, uint64_t known_total);

/// Files larger than this are refused as a malformed answer.
inline constexpr uint64_t kMaxFileBytes = 64ULL * 1024 * 1024 * 1024;

/// Connection limits. A response that sends nothing for @c idle_ms fails; a
/// cancel is seen within @c slice_ms while the server is quiet.
struct ReaderTimeouts {
    int connect_s = 3;
    int idle_ms = 10000;
    int slice_ms = 100;
};

class HttpRangeReader : public IFileRangeReader {
  public:
    explicit HttpRangeReader(std::string url, ReaderTimeouts timeouts = {});
    ~HttpRangeReader() override;
    HttpRangeReader(const HttpRangeReader&) = delete;
    HttpRangeReader& operator=(const HttpRangeReader&) = delete;

    Result read_at(uint64_t offset, uint8_t* dst, size_t len) override;
    [[nodiscard]] uint64_t size() const override {
        return size_.load();
    }
    void cancel() override;

  private:
    struct Attempt;
    /// One request for bytes [offset, offset + len); fills @p dst from its start.
    Attempt request_once(uint64_t offset, uint8_t* dst, size_t len);

    std::string url_;
    ReaderTimeouts timeouts_;
    std::unique_ptr<hv::HttpClient> client_;
    std::mutex read_mutex_; ///< one request at a time on the connection
    std::atomic<bool> cancelled_{false};
    std::atomic<uint64_t> size_{0};

    std::mutex inflight_mutex_;
    std::shared_ptr<HttpRequest> inflight_; ///< the request cancel() stops
};

} // namespace helix::http_range
