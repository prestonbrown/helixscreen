// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_transfer_range.cpp
 * @brief A server that ignores byte ranges must not turn a bounded download
 *        into a whole-file payload
 *
 * download_file_partial asks for the first N bytes, download_file_tail for the
 * last N. A server that ignores Range answers 200 with the entire file: both
 * functions clamp what they hand on, and the head path also aborts the
 * transfer once N bytes have arrived, so the excess never crosses the wire or
 * occupies the single slow-lane worker. These tests drive the real HTTP client
 * against a local responder that honours or ignores Range and counts the body
 * bytes it managed to push.
 *
 * Stays in the default sweep, no [slow]: everything here is self-contained
 * loopback threads (the responder plus HttpExecutor::slow), each wait is
 * bounded by await()'s 10 s promise timeout, and the whole tag runs in
 * well under a second.
 */

#include "moonraker_client_mock.h"
#include "moonraker_file_transfer_api.h"
#include "thumbnail_cache.h"
#include "thumbnail_rules.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

// Not every platform has MSG_NOSIGNAL; the loopback responder needs it so a
// client hangup fails send() instead of killing the test process with SIGPIPE.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#include "../test_helpers/thumbnail_cache_test_access.h"

#include "../catch_amalgamated.hpp"

namespace {

std::string make_payload(size_t size) {
    std::string s(size, '\0');
    for (size_t i = 0; i < size; i++) {
        s[i] = static_cast<char>((i * 7) & 0xFF);
    }
    return s;
}

std::string to_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

/// One request per connection on loopback. honour_range decides whether a
/// Range header slices the body (206) or is answered with the whole file
/// (200) - the two server behaviours a transfer has to survive.
class RangeResponder {
  public:
    RangeResponder(bool honour_range, const std::string& body)
        : body_(body), honour_range_(honour_range) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        int reuse = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 4) == 0);

        sockaddr_in bound{};
        socklen_t len = sizeof(bound);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &len) == 0);
        port_ = ntohs(bound.sin_port);

        thread_ = std::thread([this] { serve(); });
    }

    ~RangeResponder() {
        stop_ = true;
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    [[nodiscard]] std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

    /// Body bytes the responder pushed before send failed or completed. Only
    /// meaningful once wait_writes_done() has returned.
    [[nodiscard]] size_t content_written() const {
        return content_written_.load();
    }

    /// Wait until the write loop finished for the current/last connection, so
    /// content_written() reads its final value. Returns false on timeout.
    bool wait_writes_done(int timeout_ms) const {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!writes_done_.load()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }

  private:
    void serve() {
        while (!stop_) {
            int conn = ::accept(listen_fd_, nullptr, nullptr);
            if (conn < 0) {
                return; // listener closed by the destructor
            }
            handle(conn);
            ::close(conn);
        }
    }

    void handle(int conn) {
        handle_request(conn);
        writes_done_ = true;
    }

    void handle_request(int conn) {
        std::string headers;
        char buf[2048];
        while (headers.find("\r\n\r\n") == std::string::npos) {
            ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n <= 0) {
                return;
            }
            headers.append(buf, static_cast<size_t>(n));
            if (headers.size() > 8192) {
                return; // not a request we can answer
            }
        }

        const std::string lowered = to_lower(headers);
        size_t pos = lowered.find("range: bytes=");
        std::string range;
        if (pos != std::string::npos) {
            size_t end = headers.find("\r\n", pos);
            range = headers.substr(pos + 13,
                                   end == std::string::npos ? std::string::npos : end - pos - 13);
        }

        std::string status = "200 OK";
        std::string content = body_;
        if (honour_range_ && !range.empty()) {
            size_t dash = range.find('-');
            if (dash == 0) { // suffix: "bytes=-N" means the last N bytes
                size_t n = static_cast<size_t>(atoi(range.c_str() + 1));
                n = std::min(n, body_.size());
                content = body_.substr(body_.size() - n);
                status = "206 Partial Content";
            } else if (dash != std::string::npos) { // "bytes=a-b"
                size_t a = static_cast<size_t>(atoi(range.c_str()));
                size_t b = static_cast<size_t>(atoi(range.c_str() + dash + 1));
                b = std::min(b, body_.size() - 1);
                if (a <= b) {
                    content = body_.substr(a, b - a + 1);
                    status = "206 Partial Content";
                }
            }
        }

        // Cap the send buffer so a client that stops reading stalls this loop
        // after a bounded amount, instead of letting kernel autotuning buffer
        // the whole body.
        int sndbuf = kSendBuffer;
        ::setsockopt(conn, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

        std::string resp = "HTTP/1.1 " + status + "\r\nContent-Type: text/plain\r\n";
        resp += "Content-Length: " + std::to_string(content.size()) + "\r\n";
        resp += "Connection: close\r\n\r\n";
        if (::send(conn, resp.data(), resp.size(), MSG_NOSIGNAL) !=
            static_cast<ssize_t>(resp.size())) {
            return;
        }

        // Body in chunks, counting what actually left: a client hangup makes
        // send fail once the socket buffers fill or the peer resets, so
        // content_written() measures the bytes the client let cross.
        size_t off = 0;
        while (off < content.size()) {
            size_t n = std::min(kBodyChunk, content.size() - off);
            ssize_t w = ::send(conn, content.data() + off, n, MSG_NOSIGNAL);
            if (w <= 0) {
                return;
            }
            off += static_cast<size_t>(w);
            content_written_ += static_cast<size_t>(w);
        }
    }

    std::string body_;
    bool honour_range_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<size_t> content_written_{0};
    std::atomic<bool> writes_done_{false};
    std::atomic<bool> stop_{false};
    std::thread thread_;

    static constexpr size_t kBodyChunk = 16 * 1024;
    static constexpr int kSendBuffer = 32 * 1024;
};

struct TransferOutcome {
    bool ok = false;
    std::string body;
    std::string error;
    std::thread::id callback_thread{};
};

/// Run one transfer and wait for its executor-thread callback. The transfer
/// APIs are fire-and-forget onto HttpExecutor::slow(), so the test synchronizes
/// through a promise instead of polling.
TransferOutcome await(const std::function<void(MoonrakerFileTransferAPI::StringCallback,
                                               MoonrakerFileTransferAPI::ErrorCallback)>& call) {
    std::promise<TransferOutcome> promise;
    auto future = promise.get_future();
    call(
        [&promise](const std::string& body) {
            promise.set_value(TransferOutcome{true, body, "", std::this_thread::get_id()});
        },
        [&promise](const MoonrakerError& error) {
            promise.set_value(
                TransferOutcome{false, "", error.message, std::this_thread::get_id()});
        });
    REQUIRE(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    return future.get();
}

/// The API stores a reference to the base URL string; keep storage alive for
/// the API's lifetime.
struct TransferHarness {
    MoonrakerClientMock client;
    std::string base_url;
    std::unique_ptr<MoonrakerFileTransferAPI> api;

    TransferHarness(const std::string& url,
                    int idle_timeout_ms = MoonrakerFileTransferAPI::kDownloadIdleTimeoutMs)
        : base_url(url) {
        api = std::make_unique<MoonrakerFileTransferAPI>(client, base_url, idle_timeout_ms);
    }
};

/// Answers one connection with @p raw, a whole HTTP response as bytes, then
/// closes it, or with hold_open keeps it open and silent until destroyed.
/// With every_connection it answers each connection the same way until destroyed.
/// Given a list of replies, it answers the Nth connection with the Nth, then the last.
class ScriptedResponder {
  public:
    ScriptedResponder(std::string raw, bool hold_open, bool every_connection = false)
        : ScriptedResponder(std::vector<std::string>{std::move(raw)}, hold_open, every_connection) {
    }
    explicit ScriptedResponder(std::vector<std::string> replies)
        : ScriptedResponder(std::move(replies), false, true) {}
    ScriptedResponder(std::vector<std::string> replies, bool hold_open, bool every_connection)
        : replies_(std::move(replies)), hold_(hold_open), repeat_(every_connection) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 4) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] {
            while (serve() && repeat_) {
            }
        });
    }
    ~ScriptedResponder() {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        const int conn = conn_.exchange(-1);
        if (conn >= 0) {
            ::shutdown(conn, SHUT_RDWR);
        }
        thread_.join();
    }
    [[nodiscard]] std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

  private:
    /// One connection; false once the listener is closed.
    bool serve() {
        const int conn = ::accept(listen_fd_, nullptr, nullptr);
        if (conn < 0) {
            return false;
        }
        char buf[2048];
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            request.append(buf, static_cast<size_t>(n));
        }
        const std::string& raw = replies_[std::min(served_++, replies_.size() - 1)];
        ::send(conn, raw.data(), raw.size(), MSG_NOSIGNAL);
        if (hold_) {
            conn_ = conn;
            // Silent until the destructor shuts the socket down.
            while (::recv(conn, buf, sizeof(buf), 0) > 0) {
            }
        }
        ::close(conn);
        return true;
    }

    std::vector<std::string> replies_;
    size_t served_ = 0;
    bool hold_;
    bool repeat_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<int> conn_{-1};
    std::thread thread_;
};

/// A dir under /tmp for one case, removed with it.
struct DownloadDir {
    std::string path;
    DownloadDir() {
        char tmpl[] = "/tmp/helix_file_dl_XXXXXX";
        REQUIRE(::mkdtemp(tmpl) != nullptr);
        path = tmpl;
    }
    ~DownloadDir() {
        std::filesystem::remove_all(path);
    }
};

constexpr size_t kPayloadSize = 64 * 1024;
constexpr size_t kPartialBytes = 4096;
constexpr size_t kTailBytes = 1024;

/// The most the kernel can hold between the server's writes and the client's
/// reads: the server's send buffer plus the client's receive buffer, each at the
/// size it may autotune to. A client that hangs up at max_bytes still lets the
/// server push that much before the close lands. Each side is capped at 16 MB
/// so a host tuned for huge windows does not cost a huge payload.
size_t kernel_buffer_ceiling() {
    auto autotune_max = [](const char* path, size_t fallback) {
        std::ifstream in(path);
        size_t min = 0, def = 0, max = 0;
        if (in >> min >> def >> max) {
            return std::min<size_t>(max, 16 * 1024 * 1024);
        }
        return fallback;
    };
    // macOS has no /proc: kern.ipc.maxsockbuf bounds each side at 8 MB.
    return autotune_max("/proc/sys/net/ipv4/tcp_rmem", 8 * 1024 * 1024) +
           autotune_max("/proc/sys/net/ipv4/tcp_wmem", 8 * 1024 * 1024);
}

} // namespace

TEST_CASE("partial download clamps a Range-ignoring 200 body", "[api][transfer][range]") {
    const std::string payload = make_payload(kPayloadSize);
    RangeResponder server(/*honour_range=*/false, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_partial("gcodes", "some_file.gcode", kPartialBytes, ok, err);
    });

    REQUIRE(out.ok);
    REQUIRE(out.body.size() == kPartialBytes);
    REQUIRE(out.body == payload.substr(0, kPartialBytes));
}

TEST_CASE("partial download aborts a Range-ignoring 200 at max_bytes", "[api][transfer][range]") {
    // Larger than every byte the kernel could hold on the client's behalf, so
    // only a client that kept reading past max_bytes lets the whole body cross.
    const std::string payload = make_payload(2 * kernel_buffer_ceiling());
    RangeResponder server(/*honour_range=*/false, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_partial("gcodes", "some_file.gcode", kPartialBytes, ok, err);
    });

    REQUIRE(out.ok);
    REQUIRE(out.body.size() == kPartialBytes);
    REQUIRE(out.body == payload.substr(0, kPartialBytes));

    // The client must hang up once max_bytes arrived: the server got to push
    // the abort point plus kernel-buffer slack, not the whole file.
    REQUIRE(server.wait_writes_done(2000));
    REQUIRE(server.content_written() < payload.size());
}

TEST_CASE("tail download clamps a Range-ignoring 200 body to the last bytes",
          "[api][transfer][range]") {
    const std::string payload = make_payload(kPayloadSize);
    RangeResponder server(/*honour_range=*/false, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_tail("gcodes", "some_file.gcode", kTailBytes, ok, err);
    });

    REQUIRE(out.ok);
    REQUIRE(out.body.size() == kTailBytes);
    REQUIRE(out.body == payload.substr(payload.size() - kTailBytes));
}

TEST_CASE("range-honouring 206 responses pass through unclamped", "[api][transfer][range]") {
    const std::string payload = make_payload(kPayloadSize);
    RangeResponder server(/*honour_range=*/true, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_partial("gcodes", "some_file.gcode", kPartialBytes, ok, err);
    });

    REQUIRE(out.ok);
    REQUIRE(out.body.size() == kPartialBytes);
    REQUIRE(out.body == payload.substr(0, kPartialBytes));
}

TEST_CASE("a ranged download returns the bytes at the offset whether or not the server slices",
          "[api][transfer][range]") {
    const std::string payload = make_payload(kPayloadSize);
    const bool honour = GENERATE(true, false);
    CAPTURE(honour);
    RangeResponder server(honour, payload);
    TransferHarness harness(server.base_url());

    // Offsets off the payload's 256-byte period, one inside the first body
    // chunk and one several chunks in, so a skipped or misplaced skip shows.
    const uint64_t offset = GENERATE(uint64_t{12345}, uint64_t{40001});
    CAPTURE(offset);
    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_range("gcodes", "a.gcode.3mf", offset, 3000, ok, err);
    });

    REQUIRE(out.ok);
    REQUIRE(out.body.size() == 3000);
    CHECK(out.body == payload.substr(static_cast<size_t>(offset), 3000));
}

TEST_CASE("a ranged download that runs past the end returns what the file has",
          "[api][transfer][range]") {
    const std::string payload = make_payload(kPayloadSize);
    const bool honour = GENERATE(true, false);
    CAPTURE(honour);
    RangeResponder server(honour, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_range("gcodes", "a.gcode.3mf", kPayloadSize - 100, 1000, ok,
                                         err);
    });
    REQUIRE(out.ok);
    CHECK(out.body == payload.substr(kPayloadSize - 100));
}

TEST_CASE("a ranged download of nothing is refused before it is sent", "[api][transfer][range]") {
    RangeResponder server(true, make_payload(1024));
    TransferHarness harness(server.base_url());
    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_range("gcodes", "a.gcode.3mf", 10, 0, ok, err);
    });
    CHECK_FALSE(out.ok);
}

TEST_CASE("transfer callbacks run on the executor, not the caller", "[api][transfer][range]") {
    const std::string payload = make_payload(1024);
    RangeResponder server(/*honour_range=*/true, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_partial("gcodes", "some_file.gcode", 512, ok, err);
    });

    REQUIRE(out.ok);
    REQUIRE(out.callback_thread != std::this_thread::get_id());
}

// A thumbnail lands by rename, so a reader that opened the cache file before
// the download keeps reading the complete old image instead of a file being
// truncated and rewritten under it.
static std::string read_fixture(const char* path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

TEST_CASE("thumbnail download replaces the cache file instead of rewriting it",
          "[api][transfer][thumbnail]") {
    const std::string payload = read_fixture("assets/images/benchy_thumbnail_white.png");
    REQUIRE(payload.size() > 1024);
    RangeResponder server(/*honour_range=*/false, payload);
    TransferHarness harness(server.base_url());

    char dir_tmpl[] = "/tmp/helix_thumb_dl_XXXXXX";
    REQUIRE(::mkdtemp(dir_tmpl) != nullptr);
    const std::string dir = dir_tmpl;
    const std::string cache_path = dir + "/thumb.png";
    const std::string old_bytes = "previous thumbnail";
    {
        std::ofstream out(cache_path, std::ios::binary);
        out << old_bytes;
    }
    std::ifstream reader(cache_path, std::ios::binary);
    REQUIRE(reader.good());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_thumbnail(".thumbs/a.png", cache_path, ok, err);
    });
    REQUIRE(out.ok);

    std::string held((std::istreambuf_iterator<char>(reader)), std::istreambuf_iterator<char>());
    CHECK((held == old_bytes));
    std::ifstream fresh(cache_path, std::ios::binary);
    std::string landed((std::istreambuf_iterator<char>(fresh)), std::istreambuf_iterator<char>());
    CHECK((landed == payload));
    CHECK_FALSE(std::filesystem::exists(cache_path + ".tmp"));

    std::filesystem::remove_all(dir);
}

// The cache names the file .png and LVGL picks its decoder by that name, so
// what lands there is PNG whatever the server sent, or nothing.
TEST_CASE("thumbnail download stores PNG bytes whatever the server's format",
          "[api][transfer][thumbnail][rules]") {
    char dir_tmpl[] = "/tmp/helix_thumb_fmt_XXXXXX";
    REQUIRE(::mkdtemp(dir_tmpl) != nullptr);
    const std::string dir = dir_tmpl;
    const std::string cache_path = dir + "/thumb.png";

    SECTION("a JPEG is re-encoded") {
        RangeResponder server(
            false, read_fixture("assets/test_timelapse/benchy_timelapse_20260310.thumb.jpg"));
        TransferHarness harness(server.base_url());
        const auto out = await([&](auto ok, auto err) {
            harness.api->download_thumbnail(".thumbs/a.jpg", cache_path, ok, err);
        });
        REQUIRE(out.ok);
        CHECK(helix::sniff_image_format(read_fixture(cache_path.c_str())) ==
              helix::ImageFormat::Png);
    }

    SECTION("anything else fails and leaves the cache file alone") {
        {
            std::ofstream old(cache_path, std::ios::binary);
            old << "previous thumbnail";
        }
        RangeResponder server(false, make_payload(kPayloadSize));
        TransferHarness harness(server.base_url());
        const auto out = await([&](auto ok, auto err) {
            harness.api->download_thumbnail(".thumbs/a.png", cache_path, ok, err);
        });
        CHECK_FALSE(out.ok);
        CHECK(read_fixture(cache_path.c_str()) == "previous thumbnail");
    }

    std::filesystem::remove_all(dir);
}

// The cache records "{hash}.unsupported" only for an image that arrived whole and
// still could not be decoded. A body the connection cut short is a network failure,
// so the next fetch downloads it again.
TEST_CASE("a thumbnail cut short is retried, a whole undecodable one is refused",
          "[api][transfer][thumbnail][unsupported][slow]") {
    const std::string png = read_fixture("assets/images/benchy_thumbnail_white.png");
    REQUIRE(png.size() > 100);
    std::string raw;
    bool expect_refused = false;
    SECTION("a PNG cut short of its Content-Length") {
        raw = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(png.size()) + "\r\n\r\n" +
              png.substr(0, png.size() / 2);
    }
    SECTION("a whole body that is no image") {
        const std::string body(1024, 'x');
        raw = "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\nConnection: close\r\n\r\n" + body;
        expect_refused = true;
    }
    DownloadDir dir;
    const std::string cache_path = dir.path + "/thumb.png";
    // libhv reconnects once when a body stops short, so every connection gets the same reply.
    ScriptedResponder server(raw, false, /*every_connection=*/true);
    TransferHarness harness(server.base_url());

    auto promise = std::make_shared<std::promise<std::optional<MoonrakerError>>>();
    auto future = promise->get_future();
    harness.api->download_thumbnail(
        ".thumbs/cut.png", cache_path,
        [promise](const std::string&) { promise->set_value(std::nullopt); },
        [promise](const MoonrakerError& e) { promise->set_value(e); });
    REQUIRE(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    const auto error = future.get();
    REQUIRE(error.has_value());
    CHECK_FALSE(std::filesystem::exists(cache_path));

    ThumbnailCache cache;
    const std::string id = ".thumbs/cut_" + std::to_string(::getpid()) + ".png";
    ThumbnailCacheTestAccess::note_download_error(cache, id, *error);
    CHECK(ThumbnailCacheTestAccess::is_refused(cache, id) == expect_refused);
    cache.invalidate(id);
}

TEST_CASE("a whole-file download cut off before its body ends fails",
          "[api][transfer][download][slow]") {
    std::string raw;
    SECTION("short of its Content-Length") {
        raw = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n" + std::string(10, 'a');
    }
    SECTION("before its last chunk") {
        raw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\na\r\naaaaaaaaaa\r\n";
    }
    ScriptedResponder server(raw, false, /*every_connection=*/true);
    TransferHarness harness(server.base_url());
    const auto out = await(
        [&](auto ok, auto err) { harness.api->download_file("gcodes", "cut.gcode", ok, err); });
    CHECK_FALSE(out.ok);
}

TEST_CASE("a whole-file download with no length ends where the server hangs up",
          "[api][transfer][download]") {
    const std::string body = "G28\nG1 X10\n";
    ScriptedResponder server("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n" + body, false);
    TransferHarness harness(server.base_url());
    const auto out =
        await([&](auto ok, auto err) { harness.api->download_file("gcodes", "a.gcode", ok, err); });
    REQUIRE(out.ok);
    CHECK(out.body == body);
}

TEST_CASE("a ranged read whose first response drops returns only the retried one's bytes",
          "[api][transfer][range][slow]") {
    const std::string payload = make_payload(kPayloadSize);
    const uint64_t offset = 1000;
    const size_t len = 3000;
    std::string full;
    SECTION("a 206") {
        full = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 1000-3999/" +
               std::to_string(kPayloadSize) + "\r\nContent-Length: 3000\r\n\r\n" +
               payload.substr(offset, len);
    }
    SECTION("a 200 that ignores the Range") {
        full = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(kPayloadSize) + "\r\n\r\n" +
               payload;
    }
    // The first reply stops part-way into the bytes the read keeps.
    const size_t head_end = full.find("\r\n\r\n") + 4;
    const size_t cut = full.substr(head_end).size() == len ? 1200 : offset + 1200;
    ScriptedResponder server(std::vector<std::string>{full.substr(0, head_end + cut), full});
    TransferHarness harness(server.base_url());
    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_range("gcodes", "a.gcode.3mf", offset, len, ok, err);
    });
    REQUIRE(out.ok);
    CHECK(out.body == payload.substr(offset, len));
}

TEST_CASE("a ranged 206 cut short of its Content-Length fails", "[api][transfer][range][slow]") {
    const std::string raw = "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 0-99/1000\r\n"
                            "Content-Length: 100\r\n\r\n" +
                            std::string(10, 'a');
    ScriptedResponder server(raw, false, /*every_connection=*/true);
    TransferHarness harness(server.base_url());
    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_partial("gcodes", "a.gcode", 100, ok, err);
    });
    CHECK_FALSE(out.ok);
}

namespace {
bool has_partial_file(const std::string& dir) {
    const std::string_view suffix = helix::ITransfersAPI::kPartialSuffix;
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}
} // namespace

// download_file_to_path writes <dest>.<seq>.part and moves it into place only once
// the whole body is in, so the destination is the whole file or absent.
TEST_CASE("a file download lands whole at the destination and leaves no partial",
          "[api][transfer][download]") {
    char dir_tmpl[] = "/tmp/helix_file_dl_XXXXXX";
    REQUIRE(::mkdtemp(dir_tmpl) != nullptr);
    const std::string dir = dir_tmpl;
    const std::string dest = dir + "/video.mp4";
    const std::string payload = make_payload(kPayloadSize);
    RangeResponder server(false, payload);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_to_path("timelapse", "video.mp4", dest, ok, err);
    });
    REQUIRE(out.ok);
    CHECK(read_fixture(dest.c_str()) == payload);
    CHECK_FALSE(has_partial_file(dir));

    std::filesystem::remove_all(dir);
}

TEST_CASE("a cancelled file download stops and deletes what it wrote",
          "[api][transfer][download]") {
    char dir_tmpl[] = "/tmp/helix_file_cancel_XXXXXX";
    REQUIRE(::mkdtemp(dir_tmpl) != nullptr);
    const std::string dir = dir_tmpl;
    const std::string dest = dir + "/video.mp4";
    constexpr size_t kLargePayload = 4 * 1024 * 1024;
    RangeResponder server(false, make_payload(kLargePayload));
    TransferHarness harness(server.base_url());

    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::atomic<size_t> seen{0};
    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_to_path(
            "timelapse", "video.mp4", dest, ok, err,
            [&](size_t received, size_t) {
                seen = received;
                cancel->store(true);
            },
            cancel);
    });
    REQUIRE(seen.load() > 0);
    CHECK_FALSE(out.ok);
    CHECK_FALSE(std::filesystem::exists(dest));
    CHECK_FALSE(has_partial_file(dir));

    std::filesystem::remove_all(dir);
}

TEST_CASE("a file download refuses a destination that climbs out of its folder",
          "[api][transfer][download]") {
    char dir_tmpl[] = "/tmp/helix_file_dotdot_XXXXXX";
    REQUIRE(::mkdtemp(dir_tmpl) != nullptr);
    const std::string dir = dir_tmpl;
    std::filesystem::create_directories(dir + "/sub");
    RangeResponder server(false, make_payload(1024));
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_to_path("timelapse", "x.mp4", dir + "/sub/../escaped.mp4", ok,
                                           err);
    });
    CHECK_FALSE(out.ok);
    CHECK_FALSE(std::filesystem::exists(dir + "/escaped.mp4"));

    std::filesystem::remove_all(dir);
}

TEST_CASE("a file download refuses an error, a short body, a redirect and an empty 200",
          "[api][transfer][download]") {
    std::string raw;
    SECTION("404") {
        raw = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\nConnection: close\r\n\r\nnot found";
    }
    SECTION("a body shorter than its Content-Length") {
        raw = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\nConnection: close\r\n\r\n0123456789";
    }
    SECTION("a redirect") {
        raw = "HTTP/1.1 302 Found\r\nLocation: /elsewhere.mp4\r\nContent-Length: 0\r\n"
              "Connection: close\r\n\r\n";
    }
    SECTION("a 200 with a Location header and no body") {
        raw = "HTTP/1.1 200 OK\r\nLocation: /elsewhere.mp4\r\nContent-Length: 0\r\n"
              "Connection: close\r\n\r\n";
    }
    DownloadDir dir;
    const std::string dest = dir.path + "/video.mp4";
    ScriptedResponder server(raw, false);
    TransferHarness harness(server.base_url());

    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_to_path("timelapse", "video.mp4", dest, ok, err);
    });
    CHECK_FALSE(out.ok);
    CHECK_FALSE(std::filesystem::exists(dest));
    CHECK_FALSE(has_partial_file(dir.path));
}

TEST_CASE("a file download fails once the server goes silent mid-body",
          "[api][transfer][download]") {
    DownloadDir dir;
    const std::string dest = dir.path + "/video.mp4";
    ScriptedResponder server(
        "HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\n" + make_payload(1000), true);
    // A 30 ms idle limit against the request's hour-long total.
    TransferHarness harness(server.base_url(), 30);

    const auto start = std::chrono::steady_clock::now();
    const auto out = await([&](auto ok, auto err) {
        harness.api->download_file_to_path("timelapse", "video.mp4", dest, ok, err);
    });
    CHECK_FALSE(out.ok);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    CHECK_FALSE(std::filesystem::exists(dest));
    CHECK_FALSE(has_partial_file(dir.path));
}
