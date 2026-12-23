// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_player_decoder.h"
#include "timelapse_stream.h"
#include "timelapse_stream_server.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::timelapse;
using namespace std::chrono_literals;

namespace {

constexpr size_t kBlock = StreamedVideo::kBlockBytes;

std::vector<uint8_t> patterned(size_t n) {
    std::vector<uint8_t> bytes(n);
    for (size_t i = 0; i < n; ++i) {
        bytes[i] = static_cast<uint8_t>((i * 31 + i / 251) & 0xff);
    }
    return bytes;
}

/// What the fake transport does, shared with the test.
struct Remote {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<uint8_t> file;
    std::vector<uint64_t> offsets; ///< every read_at() offset, in order
    bool ignores_range = false;
    int fail_after = -1;      ///< reads that succeed before every later one fails; -1 never
    bool short_reads = false; ///< every read brings half of what it asked
    bool stall = false;       ///< reads block until cancel()
    bool cancelled = false;

    std::vector<uint64_t> seen() {
        std::lock_guard<std::mutex> lock(mutex);
        return offsets;
    }
};

/// An in-process stand-in for the HTTP range reader: serves Remote::file.
class FakeReader : public IFileRangeReader {
  public:
    explicit FakeReader(std::shared_ptr<Remote> remote) : remote_(std::move(remote)) {}

    Result read_at(uint64_t offset, uint8_t* dst, size_t len) override {
        std::unique_lock<std::mutex> lock(remote_->mutex);
        remote_->offsets.push_back(offset);
        if (remote_->stall) {
            remote_->cv.wait(lock, [this] { return remote_->cancelled; });
        }
        if (remote_->cancelled) {
            return {RangeReadStatus::Cancelled, 0};
        }
        if (remote_->ignores_range) {
            return {RangeReadStatus::RangeUnsupported, 0};
        }
        if (remote_->fail_after == 0) {
            return {RangeReadStatus::Failed, 0};
        }
        if (remote_->fail_after > 0) {
            --remote_->fail_after;
        }
        const uint64_t total = remote_->file.size();
        size_.store(total);
        if (offset >= total) {
            return {RangeReadStatus::End, 0};
        }
        size_t n = static_cast<size_t>(std::min<uint64_t>(len, total - offset));
        if (remote_->short_reads) {
            n /= 2;
        }
        std::memcpy(dst, remote_->file.data() + offset, n);
        return {RangeReadStatus::Ok, n};
    }
    uint64_t size() const override {
        return size_.load();
    }
    void cancel() override {
        {
            std::lock_guard<std::mutex> lock(remote_->mutex);
            remote_->cancelled = true;
        }
        remote_->cv.notify_all();
    }

  private:
    std::shared_ptr<Remote> remote_;
    std::atomic<uint64_t> size_{0};
};

std::shared_ptr<Remote> remote_of(size_t bytes) {
    auto remote = std::make_shared<Remote>();
    remote->file = patterned(bytes);
    return remote;
}

std::unique_ptr<StreamedVideo> video_on(const std::shared_ptr<Remote>& remote) {
    return std::make_unique<StreamedVideo>(std::make_unique<FakeReader>(remote), "tl.mp4");
}

std::vector<uint8_t> read_bytes(StreamedVideo& video, uint64_t offset, size_t len) {
    std::vector<uint8_t> out(len);
    const int64_t n = video.read_at(offset, out.data(), len);
    out.resize(n > 0 ? static_cast<size_t>(n) : 0);
    return out;
}

std::vector<uint8_t> slice(const std::vector<uint8_t>& v, size_t at, size_t len) {
    return {v.begin() + static_cast<std::ptrdiff_t>(at),
            v.begin() + static_cast<std::ptrdiff_t>(at + len)};
}

} // namespace

// --- The block cache ---

TEST_CASE("Stream: a moov at the end is read once and stays cached across a seek",
          "[timelapse][stream]") {
    // 6 blocks; the index sits in the file's last 64 KiB, as a recorder writes it.
    const size_t size = 6 * kBlock - 1000;
    auto remote = remote_of(size);
    auto video = video_on(remote);
    const size_t moov_at = size - 64 * 1024;

    // A demuxer's open: the head, then the index at the end, then frames from the start.
    CHECK(read_bytes(*video, 0, 32) == slice(remote->file, 0, 32));
    CHECK(read_bytes(*video, moov_at, 64 * 1024) == slice(remote->file, moov_at, 64 * 1024));
    CHECK(read_bytes(*video, 40, kBlock) == slice(remote->file, 40, kBlock));
    CHECK(remote->seen() == std::vector<uint64_t>{0, 5 * kBlock, kBlock});

    // A seek: the next run reads the head and index again, then frames from the middle.
    CHECK(read_bytes(*video, 0, 32) == slice(remote->file, 0, 32));
    CHECK(read_bytes(*video, moov_at, 64 * 1024) == slice(remote->file, moov_at, 64 * 1024));
    CHECK(read_bytes(*video, 3 * kBlock + 7, 100) == slice(remote->file, 3 * kBlock + 7, 100));
    CHECK(remote->seen() == std::vector<uint64_t>{0, 5 * kBlock, kBlock, 3 * kBlock});
    CHECK(video->size() == size);
}

TEST_CASE("Stream: reads past the end return 0 and the last block is short",
          "[timelapse][stream]") {
    const size_t size = kBlock + 10;
    auto remote = remote_of(size);
    auto video = video_on(remote);
    CHECK(read_bytes(*video, kBlock - 5, 100) == slice(remote->file, kBlock - 5, 15));
    uint8_t byte = 0;
    CHECK(video->read_at(size, &byte, 1) == 0);
    CHECK(video->fault() == StreamFault::None);
}

TEST_CASE("Stream: the oldest block is dropped once the cache is full", "[timelapse][stream]") {
    const size_t blocks = StreamedVideo::kCachedBlocks + 2;
    auto remote = remote_of(blocks * kBlock);
    auto video = video_on(remote);
    for (size_t i = 0; i < blocks; ++i) {
        REQUIRE(read_bytes(*video, i * kBlock, 1).size() == 1);
    }
    const size_t fetched = remote->seen().size();
    REQUIRE(fetched == blocks);
    // The newest block is still cached; block 1, the least recently used, is not.
    REQUIRE(read_bytes(*video, (blocks - 1) * kBlock, 1).size() == 1);
    CHECK(remote->seen().size() == fetched);
    REQUIRE(read_bytes(*video, 1 * kBlock, 1).size() == 1);
    CHECK(remote->seen().size() == fetched + 1);
    CHECK(remote->seen().back() == kBlock);
}

TEST_CASE("Stream: a transport fault faults the stream and is not asked again",
          "[timelapse][stream]") {
    struct Row {
        const char* name;
        bool ignores_range;
        bool short_reads;
        int fail_after; ///< good reads first
        StreamFault fault;
    };
    const Row row =
        GENERATE(Row{"server ignores Range", true, false, -1, StreamFault::RangeUnsupported},
                 Row{"short read inside the file", false, true, -1, StreamFault::Failed},
                 Row{"connection lost mid-stream", false, false, 1, StreamFault::Failed});
    INFO(row.name);
    auto remote = remote_of(4 * kBlock);
    remote->ignores_range = row.ignores_range;
    remote->short_reads = row.short_reads;
    remote->fail_after = row.fail_after;
    auto video = video_on(remote);
    if (row.fail_after > 0) {
        REQUIRE(read_bytes(*video, 0, 100).size() == 100);
    }
    uint8_t buf[16];
    CHECK(video->read_at(2 * kBlock, buf, sizeof(buf)) == -1);
    CHECK(video->fault() == row.fault);
    if (row.ignores_range) {
        CHECK_FALSE(video->size().has_value());
    }
    const size_t asked = remote->seen().size();
    CHECK(video->read_at(3 * kBlock, buf, sizeof(buf)) == -1);
    CHECK(remote->seen().size() == asked);
}

TEST_CASE("Stream: cancel returns a read stalled on the network", "[timelapse][stream]") {
    auto remote = remote_of(2 * kBlock);
    remote->stall = true;
    auto video = video_on(remote);
    std::atomic<int64_t> result{1};
    std::thread reader([&] {
        uint8_t buf[16];
        result.store(video->read_at(0, buf, sizeof(buf)));
    });
    while (remote->seen().empty()) {
        std::this_thread::sleep_for(1ms);
    }
    const auto t0 = std::chrono::steady_clock::now();
    video->cancel();
    reader.join();
    CHECK(std::chrono::steady_clock::now() - t0 < 500ms);
    CHECK(result.load() == -1);
    CHECK(video->fault() == StreamFault::Cancelled);
}

// --- The decoder over a stream ---

namespace {

/// A source whose stream ends early, as ffmpeg sees a dropped connection.
class EndingSource : public FrameSource {
  public:
    bool open(double, FrameSize out, RawPixelFormat format) override {
        bytes_ = frame_bytes(out, format);
        left_ = 2;
        return true;
    }
    FrameRead next_frame(std::vector<uint8_t>& dst, int) override {
        if (left_ == 0) {
            return FrameRead::End;
        }
        --left_;
        dst.assign(bytes_, 0);
        return FrameRead::Frame;
    }
    void close(bool) override {}

  private:
    size_t bytes_ = 0;
    int left_ = 0;
};

struct EndWatch {
    std::atomic<int> ends{0};
    std::atomic<bool> failed{false};
    PlayerDecoder::Events events() {
        PlayerDecoder::Events e;
        e.on_end = [this](bool f, uint64_t) {
            failed.store(f);
            ends.fetch_add(1);
        };
        return e;
    }
    bool wait() const {
        for (int i = 0; i < 1500 && ends.load() == 0; ++i) {
            std::this_thread::sleep_for(2ms);
        }
        return ends.load() > 0;
    }
};

PlayerDecoder::Config stream_config(std::shared_ptr<StreamedVideo> video) {
    PlayerDecoder::Config c;
    c.stream = std::move(video);
    c.box = {4, 4};
    c.probe = [](const std::atomic<bool>&) -> std::optional<VideoInfo> {
        return VideoInfo{4, 4, 200.0, 1.0};
    };
    c.make_source = [] { return std::make_unique<EndingSource>(); };
    return c;
}

} // namespace

TEST_CASE("Stream: a run ends Failed for a failed stream, and at the end for a healthy one",
          "[timelapse][stream][decoder]") {
    const bool broken = GENERATE(true, false);
    CAPTURE(broken);
    auto remote = remote_of(2 * kBlock);
    remote->fail_after = broken ? 0 : -1;
    std::shared_ptr<StreamedVideo> video = video_on(remote);
    if (broken) {
        uint8_t byte = 0;
        REQUIRE(video->read_at(0, &byte, 1) == -1);
    }

    EndWatch watch;
    PlayerDecoder decoder;
    REQUIRE(decoder.start(stream_config(video), watch.events()));
    REQUIRE(watch.wait());
    CHECK(watch.failed.load() == broken);
    decoder.stop();
}

TEST_CASE("Stream: stopping the decoder cancels its stream", "[timelapse][stream][decoder]") {
    std::shared_ptr<StreamedVideo> video = video_on(remote_of(2 * kBlock));
    EndWatch watch;
    PlayerDecoder decoder;
    REQUIRE(decoder.start(stream_config(video), watch.events()));
    decoder.stop();
    CHECK(video->fault() == StreamFault::Cancelled);
}

// --- The loopback server's rules ---

TEST_CASE("Loopback: Range headers", "[timelapse][stream][loopback]") {
    using R = std::optional<std::pair<uint64_t, uint64_t>>;
    CHECK(parse_range_header("bytes=0-", 100) == R({0, 99}));
    CHECK(parse_range_header("bytes=10-19", 100) == R({10, 19}));
    CHECK(parse_range_header("bytes=90-500", 100) == R({90, 99}));
    CHECK(parse_range_header("bytes=-30", 100) == R({70, 99}));
    CHECK(parse_range_header("bytes=-300", 100) == R({0, 99}));
    CHECK(parse_range_header("Bytes=5-", 100) == R({5, 99}));
    CHECK(parse_range_header("bytes=99-", 100) == R({99, 99}));
    CHECK(parse_range_header("bytes=100-", 100) == std::nullopt);
    CHECK(parse_range_header("bytes=20-10", 100) == std::nullopt);
    CHECK(parse_range_header("bytes=0-1,5-6", 100) == std::nullopt);
    CHECK(parse_range_header("bytes=-0", 100) == std::nullopt);
    CHECK(parse_range_header("items=0-", 100) == std::nullopt);
    CHECK(parse_range_header("bytes=x-", 100) == std::nullopt);
    CHECK(parse_range_header("bytes=99999999999999999999-", 100) == std::nullopt);
    CHECK(parse_range_header("bytes=0-", 0) == std::nullopt);
}

TEST_CASE("Loopback: only the token's path from its own Host is served",
          "[timelapse][stream][loopback]") {
    const std::string tok = "0123456789abcdef0123456789abcdef";
    const std::string path = "/" + tok + "/video.mp4";
    const std::string get = "GET " + path + " HTTP/1.1";
    const char* local = "127.0.0.1";
    const char* lan = "192.168.1.50";
    const std::string own = "127.0.0.1:4242";
    struct Row {
        std::string line;
        std::string host; ///< empty: no Host header
        const char* bind;
        LoopbackVerdict verdict;
    };
    const Row rows[] = {
        {get, own, local, LoopbackVerdict::Serve},
        {"HEAD " + path + " HTTP/1.0", own, local, LoopbackVerdict::Serve},
        {"GET /" + tok + "/other.mp4 HTTP/1.1", own, local, LoopbackVerdict::NotFound},
        {"GET /0123456789abcdef0123456789abcdee/video.mp4 HTTP/1.1", own, local,
         LoopbackVerdict::NotFound},
        {"GET " + path + "?x HTTP/1.1", own, local, LoopbackVerdict::NotFound},
        {get, "evil.example:4242", local, LoopbackVerdict::Forbidden},
        {get, "127.0.0.1:4243", local, LoopbackVerdict::Forbidden},
        {get, "localhost:4242", local, LoopbackVerdict::Forbidden},
        {get, "", local, LoopbackVerdict::Forbidden},
        {"POST " + path + " HTTP/1.1", own, local, LoopbackVerdict::BadMethod},
        {"GET " + path + " SPDY/3", own, local, LoopbackVerdict::BadRequest},
        {"GET " + path, own, local, LoopbackVerdict::BadRequest},
        {get, "192.168.1.50:4242", lan, LoopbackVerdict::Serve},
        {get, own, lan, LoopbackVerdict::Forbidden},
        {get, "printer.local:4242", lan, LoopbackVerdict::Forbidden},
        {get, "192.168.1.50", lan, LoopbackVerdict::Forbidden},
    };
    for (const Row& row : rows) {
        CAPTURE(row.line, row.host, row.bind);
        const std::string header =
            row.host.empty() ? "" : "Host: " + row.host + "\r\nRange: bytes=0-\r\n";
        CHECK(judge_loopback_request(row.line + "\r\n" + header, tok, row.bind, 4242) ==
              row.verdict);
    }
    // No token set serves nothing.
    CHECK(judge_loopback_request("GET / HTTP/1.1\r\nHost: " + own + "\r\n", "", local, 4242) ==
          LoopbackVerdict::NotFound);
}

// --- The loopback server, end to end ---

namespace {

struct UrlParts {
    int port = 0;
    std::string path;
};

UrlParts split_url(const std::string& url) {
    // http://127.0.0.1:<port>/<path>
    const size_t colon = url.find(':', 7);
    const size_t slash = url.find('/', colon);
    return {std::atoi(url.substr(colon + 1, slash - colon - 1).c_str()), url.substr(slash)};
}

/// A socket connected to @p address:@p port, -1 when it could not connect.
/// @p rcvbuf > 0 shrinks its receive buffer first, so a client that stops
/// reading stalls the server's sends within a few kilobytes.
int loopback_connect(int port, int rcvbuf = 0, const char* address = "127.0.0.1") {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (rcvbuf > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    ::inet_pton(AF_INET, address, &addr.sin_addr);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_text(int fd, const std::string& text) {
    return ::send(fd, text.data(), text.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(text.size());
}

/// Reads from @p fd until the server closes, nothing comes for @p idle_ms, or
/// @p limit bytes have arrived.
std::string read_until_closed(int fd, int idle_ms = 2000, size_t limit = SIZE_MAX) {
    std::string out;
    char buf[8192];
    while (out.size() < limit) {
        pollfd p{fd, POLLIN, 0};
        if (::poll(&p, 1, idle_ms) <= 0) {
            break;
        }
        const ssize_t n = ::recv(fd, buf, std::min(sizeof(buf), limit - out.size()), 0);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

/// Sends @p request to 127.0.0.1:@p port and reads until the server closes.
std::string loopback_exchange(int port, const std::string& request) {
    const int fd = loopback_connect(port);
    std::string out;
    if (fd >= 0 && send_text(fd, request)) {
        out = read_until_closed(fd);
    }
    if (fd >= 0) {
        ::close(fd);
    }
    return out;
}

std::string request_for(const UrlParts& u, const std::string& extra = {}) {
    return "GET " + u.path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(u.port) + "\r\n" +
           extra + "\r\n";
}

std::string get(const UrlParts& u, const std::string& path, const std::string& extra,
                const std::string& method = "GET") {
    return loopback_exchange(u.port, method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" +
                                         std::to_string(u.port) + "\r\n" + extra + "\r\n");
}

std::string body_of(const std::string& response) {
    const size_t end = response.find("\r\n\r\n");
    return end == std::string::npos ? std::string{} : response.substr(end + 4);
}

std::string as_string(const std::vector<uint8_t>& v) {
    return {v.begin(), v.end()};
}

} // namespace

TEST_CASE("Loopback: a range request is answered from the stream",
          "[timelapse][stream][loopback]") {
    const size_t size = 2 * kBlock + 300;
    auto remote = remote_of(size);
    auto video = video_on(remote);
    const std::string url = video->loopback_url();
    REQUIRE_FALSE(url.empty());
    const UrlParts u = split_url(url);

    const std::string ranged =
        get(u, u.path, "Range: bytes=" + std::to_string(kBlock + 5) + "-\r\n");
    CHECK(ranged.rfind("HTTP/1.1 206 ", 0) == 0);
    CHECK(ranged.find("Content-Range: bytes " + std::to_string(kBlock + 5) + "-" +
                      std::to_string(size - 1) + "/" + std::to_string(size) + "\r\n") !=
          std::string::npos);
    CHECK(body_of(ranged) == as_string(slice(remote->file, kBlock + 5, size - kBlock - 5)));

    const std::string whole = get(u, u.path, "");
    CHECK(whole.rfind("HTTP/1.1 200 ", 0) == 0);
    CHECK(body_of(whole).size() == size);

    const std::string head = get(u, u.path, "Range: bytes=0-9\r\n", "HEAD");
    CHECK(head.find("Content-Length: 10\r\n") != std::string::npos);
    CHECK(body_of(head).empty());

    const std::string past = get(u, u.path, "Range: bytes=" + std::to_string(size) + "-\r\n");
    CHECK(past.rfind("HTTP/1.1 416 ", 0) == 0);
}

TEST_CASE("Loopback: a wrong token or Host gets nothing of the video",
          "[timelapse][stream][loopback]") {
    auto remote = remote_of(kBlock);
    auto video = video_on(remote);
    const UrlParts u = split_url(video->loopback_url());
    REQUIRE(u.port > 0);

    std::string wrong = u.path;
    wrong[1] = wrong[1] == 'a' ? 'b' : 'a';
    CHECK(get(u, wrong, "").rfind("HTTP/1.1 404 ", 0) == 0);
    const std::string rebound = loopback_exchange(
        u.port, "GET " + u.path + " HTTP/1.1\r\nHost: attacker.example:" + std::to_string(u.port) +
                    "\r\n\r\n");
    CHECK(rebound.rfind("HTTP/1.1 403 ", 0) == 0);
    CHECK(remote->seen().empty());
}

TEST_CASE("Loopback: a failed stream ends the body short", "[timelapse][stream][loopback]") {
    const size_t size = 3 * kBlock;
    auto remote = remote_of(size);
    remote->fail_after = 1;
    auto video = video_on(remote);
    const UrlParts u = split_url(video->loopback_url());
    const std::string resp = get(u, u.path, "Range: bytes=0-\r\n");
    CHECK(resp.find("Content-Length: " + std::to_string(size) + "\r\n") != std::string::npos);
    CHECK(body_of(resp).size() == kBlock);
}

TEST_CASE("Loopback: destroying the stream ends a client stalled on the network",
          "[timelapse][stream][loopback]") {
    auto remote = remote_of(2 * kBlock);
    auto video = video_on(remote);
    const UrlParts u = split_url(video->loopback_url());
    remote->stall = true;
    std::thread client([&] { (void)get(u, u.path, "Range: bytes=0-\r\n"); });
    while (remote->seen().empty()) {
        std::this_thread::sleep_for(1ms);
    }
    const auto t0 = std::chrono::steady_clock::now();
    video.reset();
    CHECK(std::chrono::steady_clock::now() - t0 < 500ms);
    client.join();
}

TEST_CASE("Loopback: a client that stops reading for a while still gets the whole body",
          "[timelapse][stream][loopback]") {
    // A paused player stops draining its decoder, which stops reading the
    // socket; a body cut short there would read as the video's end.
    const size_t size = 4 * kBlock;
    auto remote = remote_of(size);
    auto video = video_on(remote);
    const UrlParts u = split_url(video->loopback_url());
    const int fd = loopback_connect(u.port, 4096);
    REQUIRE(fd >= 0);
    REQUIRE(send_text(fd, request_for(u)));
    std::string resp = read_until_closed(fd, 2000, 64 * 1024);
    REQUIRE(resp.size() == 64 * 1024);

    std::this_thread::sleep_for(50ms);

    resp += read_until_closed(fd);
    ::close(fd);
    CHECK(body_of(resp).size() == size);
    CHECK(body_of(resp) == as_string(remote->file));
}

TEST_CASE("Loopback: connections past the cap are closed unanswered",
          "[timelapse][stream][loopback]") {
    auto remote = remote_of(kBlock);
    auto video = video_on(remote);
    LoopbackLimits limits;
    limits.max_connections = 2;
    StreamLoopbackServer server(*video, limits);
    REQUIRE(server.start());
    const UrlParts u = split_url(server.url());

    // Two clients hold both places by sending nothing.
    const int first = loopback_connect(u.port);
    const int second = loopback_connect(u.port);
    REQUIRE(first >= 0);
    REQUIRE(second >= 0);
    const int third = loopback_connect(u.port);
    REQUIRE(third >= 0);
    REQUIRE(send_text(third, request_for(u)));
    CHECK(read_until_closed(third, 500).empty());
    ::close(third);

    // Once they leave, a client is served again.
    ::close(first);
    ::close(second);
    std::string served;
    const auto deadline = std::chrono::steady_clock::now() + 500ms;
    while (served.empty() && std::chrono::steady_clock::now() < deadline) {
        served = loopback_exchange(u.port, request_for(u, "Range: bytes=0-9\r\n"));
    }
    CHECK(served.rfind("HTTP/1.1 206 ", 0) == 0);
}

TEST_CASE("Loopback: an unfinished request head is dropped by the size cap and by the deadline",
          "[timelapse][stream][loopback]") {
    const bool outgrows = GENERATE(true, false);
    CAPTURE(outgrows);
    auto remote = remote_of(kBlock);
    auto video = video_on(remote);
    LoopbackLimits limits;
    if (outgrows) {
        limits.max_head_bytes = 256; // the 5 s head deadline cannot be what closes it
    } else {
        limits.head_timeout_ms = 30;
    }
    StreamLoopbackServer server(*video, limits);
    REQUIRE(server.start());
    const UrlParts u = split_url(server.url());
    CHECK(loopback_exchange(u.port, request_for(u, "Range: bytes=0-9\r\n"))
              .rfind("HTTP/1.1 206 ", 0) == 0);

    const int fd = loopback_connect(u.port);
    REQUIRE(fd >= 0);
    REQUIRE(send_text(fd, "GET " + u.path + " HTTP/1.1\r\n"));
    for (int i = 0; outgrows && i < 16; ++i) {
        if (!send_text(fd, "X-Pad: " + std::string(100, 'a') + "\r\n")) {
            break;
        }
    }
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(read_until_closed(fd, 1000).empty());
    CHECK(std::chrono::steady_clock::now() - t0 < 500ms);
    ::close(fd);
}

TEST_CASE("Loopback: stop ends a client that has stopped reading",
          "[timelapse][stream][loopback]") {
    // A client that stops reading holds its connection until stop(); nothing
    // else ends it.
    auto remote = remote_of(4 * kBlock);
    auto video = video_on(remote);
    StreamLoopbackServer server(*video);
    REQUIRE(server.start());
    const UrlParts u = split_url(server.url());
    const int fd = loopback_connect(u.port, 4096);
    REQUIRE(fd >= 0);
    REQUIRE(send_text(fd, request_for(u)));
    REQUIRE(read_until_closed(fd, 2000, 16 * 1024).size() == 16 * 1024);

    // Should stop() miss the stalled send, the client leaving after 300 ms
    // ends it instead (closing with unread bytes resets the connection), and
    // the timing below fails rather than the test hanging.
    std::atomic<bool> stopped{false};
    std::thread client([&] {
        const auto until = std::chrono::steady_clock::now() + 300ms;
        while (!stopped.load() && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(1ms);
        }
        ::close(fd);
    });
    std::this_thread::sleep_for(10ms);
    const auto t0 = std::chrono::steady_clock::now();
    server.stop();
    const auto took = std::chrono::steady_clock::now() - t0;
    stopped.store(true);
    client.join();
    CHECK(took < 100ms);
}

// --- Sharing a video with phones on the LAN ---

TEST_CASE("LAN share: an open connection holds off the idle stop, then the server expires",
          "[timelapse][stream][loopback]") {
    auto remote = remote_of(kBlock);
    auto video = video_on(remote);
    LoopbackLimits limits;
    limits.idle_timeout_ms = 20;
    StreamLoopbackServer server(*video, limits);
    REQUIRE(server.start());
    const UrlParts u = split_url(server.url());

    const int held = loopback_connect(u.port);
    REQUIRE(held >= 0);
    std::this_thread::sleep_for(60ms);
    CHECK_FALSE(server.expired());
    // The held connection still gets its answer.
    REQUIRE(send_text(held, request_for(u, "Range: bytes=0-9\r\n")));
    CHECK(read_until_closed(held).rfind("HTTP/1.1 206 ", 0) == 0);
    ::close(held);

    const auto deadline = std::chrono::steady_clock::now() + 500ms;
    while (!server.expired() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(2ms);
    }
    REQUIRE(server.expired());
    CHECK(loopback_connect(u.port) < 0);
}

#ifdef __linux__
TEST_CASE("LAN share: serves the video on the address it was given",
          "[timelapse][stream][loopback]") {
    // 127.0.0.2 stands in for a LAN address: Linux routes all of 127/8 to lo.
    auto remote = remote_of(kBlock + 100);
    auto share = LanVideoShare::start(std::make_unique<FakeReader>(remote), "tl.mp4", "127.0.0.2");
    REQUIRE(share);
    const std::string url = share->url();
    REQUIRE(url.rfind("http://127.0.0.2:", 0) == 0);
    const UrlParts u = split_url(url);

    CHECK(loopback_connect(u.port) < 0); // not on 127.0.0.1
    const int fd = loopback_connect(u.port, 0, "127.0.0.2");
    REQUIRE(fd >= 0);
    REQUIRE(send_text(fd, "GET " + u.path + " HTTP/1.1\r\nHost: 127.0.0.2:" +
                              std::to_string(u.port) + "\r\n\r\n"));
    const std::string resp = read_until_closed(fd);
    ::close(fd);
    CHECK(resp.rfind("HTTP/1.1 200 ", 0) == 0);
    CHECK(body_of(resp) == as_string(remote->file));
}
#endif

TEST_CASE("LAN share: nothing to share or nowhere to share it gives no share",
          "[timelapse][stream][loopback]") {
    CHECK_FALSE(LanVideoShare::start(nullptr, "tl.mp4", "127.0.0.1"));
    CHECK_FALSE(LanVideoShare::start(std::make_unique<FakeReader>(remote_of(10)), "tl.mp4", ""));
}
