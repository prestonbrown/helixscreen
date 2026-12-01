// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_files.cpp
 * @brief Web Setup's log and debug bundle routes, and the server's streamed downloads.
 */

#include "../test_helpers/raw_http_client.h"
#include "../test_helpers/unique_temp_dir.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "web_setup_files.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using helix::test::raw_http;
using helix::test::ScopedTempDir;
using namespace std::chrono_literals;

namespace {

/// Every piece of @p d, joined, and whether it ended Done.
std::string read_all_pieces(SetupDownload& d, bool* done = nullptr, int* pieces = nullptr) {
    std::string all;
    std::string piece;
    int n = 0;
    for (int guard = 0; guard < 100000; ++guard) {
        const auto kind = d.next(piece);
        ++n;
        all += piece;
        if (kind != SetupDownload::Piece::More) {
            if (done) {
                *done = kind == SetupDownload::Piece::Done;
            }
            break;
        }
    }
    if (pieces) {
        *pieces = n;
    }
    return all;
}

/// A redactor that shows which text went through it as one line.
std::string bracket(const std::string& line) {
    return "[" + line + "]";
}

void write_file(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary) << text;
}

std::string file_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// The body of a chunked HTTP response; @p ok false when a chunk is cut short or the
/// terminating chunk is missing.
std::string dechunk(const std::string& body, bool& ok) {
    std::string out;
    size_t pos = 0;
    ok = false;
    while (pos < body.size()) {
        const size_t eol = body.find("\r\n", pos);
        if (eol == std::string::npos) {
            return out;
        }
        const size_t len = std::stoul(body.substr(pos, eol - pos), nullptr, 16);
        pos = eol + 2;
        if (len == 0) {
            ok = true;
            return out;
        }
        if (pos + len + 2 > body.size()) {
            return out;
        }
        out.append(body, pos, len);
        pos += len + 2;
    }
    return out;
}

} // namespace

TEST_CASE("web_setup files: the log line count is clamped and defaulted", "[web_setup][files]") {
    CHECK(log_lines_from_query("") == kDefaultLogLines);
    CHECK(log_lines_from_query("lines=200") == 200);
    CHECK(log_lines_from_query("x=1&lines=30&y=2") == 30);
    CHECK(log_lines_from_query("lines=999999") == kMaxLogLines);
    CHECK(log_lines_from_query("lines=0") == 1);
    CHECK(log_lines_from_query("lines=-5") == 1);
    CHECK(log_lines_from_query("lines=abc") == kDefaultLogLines);
}

TEST_CASE("web_setup files: a log download redacts every whole line, across pieces",
          "[web_setup][files]") {
    ScopedTempDir dir("web_setup_files");
    // Lines that straddle the piece boundary must still reach the redactor whole.
    std::string text;
    std::vector<std::string> lines;
    for (int i = 0; text.size() < 3 * kDownloadPieceBytes; ++i) {
        lines.push_back("line " + std::to_string(i) +
                        std::string(static_cast<size_t>(i % 97), 'x'));
        text += lines.back() + "\n";
    }
    text += "unterminated";
    lines.push_back("unterminated");
    write_file(dir.file("app.log"), text);

    auto d = RedactedFileDownload::open(dir.file("app.log"), bracket);
    REQUIRE(d);
    bool done = false;
    int pieces = 0;
    const std::string got = read_all_pieces(*d, &done, &pieces);
    CHECK(done);
    CHECK(pieces >= 3);
    std::string want;
    for (size_t i = 0; i < lines.size(); ++i) {
        want += "[" + lines[i] + "]" + (i + 1 < lines.size() ? "\n" : "");
    }
    CHECK(got == want);
}

TEST_CASE("web_setup files: an over-long log line is left out whole, never cut",
          "[web_setup][files]") {
    ScopedTempDir dir("web_setup_files");
    // The secret sits past the piece boundary, after a key that sits before it: a cut
    // there would hand the value to the redactor without its key.
    const std::string secret = "S3CRETVALUE";
    const std::string line =
        "[info] cfg " + std::string(kDownloadPieceBytes - 20, 'k') + " api_key=" + secret;
    write_file(dir.file("app.log"), "before\n" + line + "\nafter\n");
    std::vector<std::string> seen;
    auto d = RedactedFileDownload::open(dir.file("app.log"), [&](const std::string& l) {
        seen.push_back(l);
        return l; // pass-through: only the cut can hide the value
    });
    REQUIRE(d);
    const std::string got = read_all_pieces(*d);
    CHECK(got == std::string("before\n") + kLongLineMarker + "\nafter\n");
    CHECK(got.find(secret) == std::string::npos);
    CHECK(seen == std::vector<std::string>{"before", "after"});
}

TEST_CASE("web_setup files: a download stops at the size the file had when it opened",
          "[web_setup][files]") {
    ScopedTempDir dir("web_setup_files");
    write_file(dir.file("app.log"), "one\ntwo\n");
    auto d = RedactedFileDownload::open(dir.file("app.log"), bracket);
    REQUIRE(d);
    std::ofstream(dir.file("app.log"), std::ios::app) << "written later\n";
    CHECK(read_all_pieces(*d) == "[one]\n[two]\n");

    CHECK_FALSE(RedactedFileDownload::open(dir.file("missing.log"), bracket));
    CHECK_FALSE(FileDownload::open(dir.file("missing.gz")));
}

TEST_CASE("web_setup files: the app's log redaction is the debug bundle's", "[web_setup][files]") {
    const auto env = app_files_env();
    REQUIRE(env.redact_line);
    const std::string line = "[info] sent report for someone@example.com";
    const std::string out = env.redact_line(line);
    CHECK(out.find("someone@example.com") == std::string::npos);
    CHECK(out.find("[REDACTED_EMAIL]") != std::string::npos);
}

TEST_CASE("web_setup files: a file is written whole or not at all", "[web_setup][files]") {
    ScopedTempDir dir("web_setup_files");
    const std::string path = dir.file("sub/bundle.gz");
    const std::vector<uint8_t> bytes(1000, 0xAB);
    std::string error;

    const auto tight = [&](const std::string&) { return kSpareDiskBytes + bytes.size() - 1; };
    CHECK_FALSE(write_file_atomically(path, bytes, tight, error));
    CHECK(error == "not enough free space");
    CHECK_FALSE(std::filesystem::exists(path));
    CHECK_FALSE(std::filesystem::exists(path + ".part"));

    const auto roomy = [&](const std::string&) { return kSpareDiskBytes + bytes.size(); };
    REQUIRE(write_file_atomically(path, bytes, roomy, error));
    CHECK(file_text(path) == std::string(1000, static_cast<char>(0xAB)));
    CHECK_FALSE(std::filesystem::exists(path + ".part"));
}

namespace {

/// A FilesEndpoint whose bundle worker and UI hops run when the case says so.
struct BundleFixture {
    ScopedTempDir dir{"web_setup_bundle"};
    std::vector<std::function<void()>> slow;
    std::vector<std::function<void()>> ui;
    int prepares = 0;
    std::vector<uint8_t> bytes = std::vector<uint8_t>(500, 0x1F);
    std::unique_ptr<FilesEndpoint> ep;
    int64_t now = 1764547200;

    BundleFixture() {
        FilesEndpoint::Env env;
        env.bundle_dir = dir.file("web_setup");
        env.prepare_bundle = [this]() -> std::function<std::vector<uint8_t>()> {
            ++prepares;
            return [this] { return bytes; };
        };
        env.run_slow = [this](std::function<void()> w) { slow.push_back(std::move(w)); };
        env.to_ui = [this](std::function<void()> w) { ui.push_back(std::move(w)); };
        env.free_bytes = [](const std::string&) { return uint64_t{1} << 40; };
        env.now_unix = [this] { return now; };
        ep = std::make_unique<FilesEndpoint>(std::move(env));
    }

    void run_all() {
        for (auto& w : slow) {
            w();
        }
        slow.clear();
        for (auto& w : ui) {
            w();
        }
        ui.clear();
    }

    nlohmann::json status() {
        return nlohmann::json::parse(ep->handle(SetupRoute::GetBundle, "", "").body);
    }

    std::string bundle_file() const {
        return dir.file("web_setup/") + kBundleFileName;
    }
};

} // namespace

TEST_CASE("web_setup files: a bundle is made off the UI thread, then downloaded",
          "[web_setup][files]") {
    BundleFixture fx;
    CHECK(fx.status()["state"] == "idle");
    CHECK(fx.ep->handle(SetupRoute::DownloadBundle, "", "").status == 404);

    CHECK(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    CHECK(fx.prepares == 1);
    CHECK(fx.status()["state"] == "working");
    CHECK(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 409);
    CHECK(fx.ep->handle(SetupRoute::DownloadBundle, "", "").status == 404);

    fx.run_all();
    const auto st = fx.status();
    CHECK(st["state"] == "ready");
    CHECK(st["size"] == 500);
    const SetupReply dl = fx.ep->handle(SetupRoute::DownloadBundle, "", "");
    CHECK(dl.status == 200);
    REQUIRE(dl.download);
    CHECK(dl.content_type == "application/gzip");
    CHECK(dl.filename == "helixscreen-bundle-20251201-000000.json.gz");
    CHECK(read_all_pieces(*dl.download) == std::string(500, static_cast<char>(0x1F)));
}

TEST_CASE("web_setup files: a bundle forgotten while it is made is thrown away",
          "[web_setup][files]") {
    BundleFixture fx;
    REQUIRE(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    fx.ep->forget();
    fx.run_all();
    CHECK(fx.status()["state"] == "idle");
    CHECK_FALSE(std::filesystem::exists(fx.bundle_file()));

    // A ready one is deleted by forget() too.
    fx.now += kBundleCooldownSeconds;
    REQUIRE(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    fx.run_all();
    REQUIRE(std::filesystem::exists(fx.bundle_file()));
    fx.ep->forget();
    CHECK_FALSE(std::filesystem::exists(fx.bundle_file()));
    CHECK(fx.ep->handle(SetupRoute::DownloadBundle, "", "").status == 404);
}

TEST_CASE("web_setup files: a fresh bundle is reused, and bundles are spaced out",
          "[web_setup][files]") {
    BundleFixture fx;
    REQUIRE(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    fx.run_all();
    REQUIRE(fx.status()["state"] == "ready");

    // A looped POST gets the bundle it already has: nothing is collected or written.
    fx.now += 30;
    const SetupReply again = fx.ep->handle(SetupRoute::StartBundle, "{}", "");
    CHECK(again.status == 200);
    CHECK(fx.prepares == 1);
    CHECK(fx.slow.empty());

    // A failed one cannot be retried in a loop either.
    fx.ep->forget();
    const SetupReply soon = fx.ep->handle(SetupRoute::StartBundle, "{}", "");
    CHECK(soon.status == 429);
    CHECK(nlohmann::json::parse(soon.body)["retry_after"] == kBundleCooldownSeconds - 30);
    CHECK(fx.prepares == 1);

    fx.now += kBundleCooldownSeconds;
    CHECK(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    CHECK(fx.prepares == 2);
}

TEST_CASE("web_setup files: a bundle that cannot be made or stored says so", "[web_setup][files]") {
    BundleFixture fx;
    fx.bytes.clear(); // compression failed
    REQUIRE(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    fx.run_all();
    CHECK(fx.status()["state"] == "failed");
    CHECK_FALSE(std::filesystem::exists(fx.bundle_file()));
}

TEST_CASE("web_setup files: the log routes hand back downloads, never read on the UI thread",
          "[web_setup][files]") {
    ScopedTempDir dir("web_setup_files");
    write_file(dir.file("app.log"), "a\nb\n");
    std::atomic<int> tails{0};
    int asked_lines = -1;
    FilesEndpoint::Env env;
    env.log_tail = [&](int lines) {
        tails++;
        asked_lines = lines;
        return std::string("tail");
    };
    std::string log_file = dir.file("app.log");
    env.log_file = [&] { return log_file; };
    env.redact_line = bracket;
    env.bundle_dir = dir.file("web_setup");
    FilesEndpoint ep(std::move(env));

    SetupReply tail = ep.handle(SetupRoute::GetLog, "", "lines=40");
    CHECK(tail.status == 200);
    REQUIRE(tail.download);
    CHECK(tails == 0); // read by the download, on its worker
    CHECK(read_all_pieces(*tail.download) == "tail");
    CHECK(asked_lines == 40);
    CHECK(tail.filename.empty());

    SetupReply file = ep.handle(SetupRoute::DownloadLog, "", "");
    REQUIRE(file.download);
    CHECK(file.filename == "helixscreen.log");
    CHECK(read_all_pieces(*file.download) == "[a]\n[b]\n");

    // Logging to the journal: no file, so the lines this process holds.
    log_file.clear();
    SetupReply ring = ep.handle(SetupRoute::DownloadLog, "", "");
    REQUIRE(ring.download);
    CHECK(read_all_pieces(*ring.download) == "tail");
    CHECK(asked_lines == 0);
}

namespace {

/// A download of @p pieces pieces of @p size bytes each, counting what was asked.
class CountingDownload : public SetupDownload {
  public:
    CountingDownload(int pieces, size_t size) : pieces_(pieces), size_(size) {}
    Piece next(std::string& out) override {
        const int n = ++asked;
        out.assign(size_, static_cast<char>('a' + n % 26));
        return n >= pieces_ ? Piece::Done : Piece::More;
    }
    std::atomic<int> asked{0};

  private:
    int pieces_;
    size_t size_;
};

class FailingDownload : public SetupDownload {
  public:
    Piece next(std::string& out) override {
        out = asked++ == 0 ? "first" : "";
        return asked == 1 ? Piece::More : Piece::Failed;
    }
    int asked = 0;
};

struct DownloadServerFixture {
    std::shared_ptr<ScreenFrameStore> store = std::make_shared<ScreenFrameStore>();
    std::shared_ptr<PairingStore> pairing = std::make_shared<PairingStore>(
        "123456", std::vector<std::string>{"tok"}, PairingStore::Persist{});
    std::mutex mutex;
    std::function<SetupReply(SetupRoute)> answer;
    std::unique_ptr<ScreenHttpServer> server;

    DownloadServerFixture() {
        ScreenServerHooks hooks;
        hooks.request_full_redraw = [] {};
        hooks.is_printing = [] { return false; };
        hooks.pairing = pairing;
        hooks.web_setup = [this](SetupRoute route, const std::string&, const std::string&,
                                 const std::string&) {
            std::lock_guard<std::mutex> lock(mutex);
            return answer(route);
        };
        server = std::make_unique<ScreenHttpServer>(store, hooks);
        ScreenServerConfig cfg;
        cfg.bind_host = "127.0.0.1";
        cfg.port = 0;
        cfg.lan_mode = true;
        REQUIRE(server->start(cfg));
    }

    helix::test::RawHttpReply get(const std::string& path, bool paired = true) {
        std::vector<std::pair<std::string, std::string>> h;
        if (paired) {
            h.push_back({kPairHeaderName, "tok"});
        }
        return raw_http(server->port(), "GET", path, h);
    }
};

/// Connect, send a GET for @p path with the pair token, and return the socket.
int open_get(int port, const std::string& path) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    // A small receive window, so backpressure shows after a few pieces.
    int small = 16 * 1024;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    const std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
                            std::string(kPairHeaderName) + ": tok\r\n\r\n";
    ::send(fd, req.data(), req.size(), 0);
    return fd;
}

template <typename Pred> bool wait_until(Pred pred, std::chrono::milliseconds limit) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

} // namespace

TEST_CASE("web_setup http: a download streams whole, chunked, to a paired browser only",
          "[web_setup][files][http][remote_screen]") {
    DownloadServerFixture fx;
    auto source = std::make_shared<CountingDownload>(3, 70000);
    fx.answer = [&](SetupRoute route) {
        SetupReply r;
        if (route == SetupRoute::DownloadLog) {
            r.download = source;
            r.content_type = "text/plain; charset=utf-8";
            r.filename = "helixscreen.log";
        }
        return r;
    };
    CHECK(fx.get("/setup/api/log/download", false).status == 401);
    CHECK(source->asked == 0);

    const auto r = fx.get("/setup/api/log/download");
    CHECK(r.status == 200);
    CHECK(r.has_header("transfer-encoding: chunked"));
    CHECK(r.has_header("content-type: text/plain; charset=utf-8"));
    CHECK(r.has_header("content-disposition: attachment; filename=\"helixscreen.log\""));
    CHECK(r.has_header("cache-control: no-store"));
    bool ok = false;
    const std::string body = dechunk(r.body, ok);
    CHECK(ok);
    REQUIRE(body.size() == 3u * 70000u);
    CHECK(body[0] == 'b');
    CHECK(body[2 * 70000] == 'd');
    CHECK(source->asked == 3);
}

TEST_CASE("web_setup http: a download that fails part-way ends broken, never whole",
          "[web_setup][files][http][remote_screen]") {
    DownloadServerFixture fx;
    fx.answer = [](SetupRoute) {
        SetupReply r;
        r.download = std::make_shared<FailingDownload>();
        return r;
    };
    const auto r = fx.get("/setup/api/log/download");
    CHECK(r.status == 200);
    bool ok = true;
    CHECK(dechunk(r.body, ok) == "first");
    CHECK_FALSE(ok);
}

TEST_CASE("web_setup http: a download is pulled only as fast as the browser reads, and "
          "stops when it leaves",
          "[web_setup][files][http][remote_screen][slow]") {
    DownloadServerFixture fx;
    auto source = std::make_shared<CountingDownload>(2000, 64 * 1024); // 128 MB
    fx.answer = [&](SetupRoute) {
        SetupReply r;
        r.download = source;
        return r;
    };
    const int fd = open_get(fx.server->port(), "/setup/api/log/download");
    REQUIRE(fd >= 0);
    // Not reading: the socket fills and the server stops asking for pieces.
    REQUIRE(wait_until([&] { return source->asked.load() > 0; }, 2000ms));
    std::this_thread::sleep_for(300ms);
    const int stalled = source->asked.load();
    CHECK(stalled < 200);
    std::this_thread::sleep_for(200ms);
    CHECK(source->asked.load() <= stalled + 1);

    ::close(fd);
    std::this_thread::sleep_for(200ms);
    const int after_close = source->asked.load();
    std::this_thread::sleep_for(200ms);
    CHECK(source->asked.load() == after_close);
    CHECK(after_close < 2000);

    // The server goes on serving.
    auto small = std::make_shared<CountingDownload>(1, 10);
    fx.answer = [&](SetupRoute) {
        SetupReply r;
        r.download = small;
        return r;
    };
    CHECK(fx.get("/setup/api/log").status == 200);
}

TEST_CASE("web_setup http: a server stop with a download open returns",
          "[web_setup][files][http][remote_screen]") {
    DownloadServerFixture fx;
    auto source = std::make_shared<CountingDownload>(2000, 64 * 1024);
    fx.answer = [&](SetupRoute) {
        SetupReply r;
        r.download = source;
        return r;
    };
    const int fd = open_get(fx.server->port(), "/setup/api/log/download");
    REQUIRE(fd >= 0);
    REQUIRE(wait_until([&] { return source->asked.load() > 0; }, 2000ms));
    const auto start = std::chrono::steady_clock::now();
    fx.server->stop();
    CHECK(std::chrono::steady_clock::now() - start < 2s);
    ::close(fd);
}

TEST_CASE("web_setup http: only POST bundle changes state among the files routes",
          "[web_setup][files][http][remote_screen]") {
    CHECK(setup_route_changes_state(SetupRoute::StartBundle));
    CHECK_FALSE(setup_route_changes_state(SetupRoute::GetLog));
    CHECK_FALSE(setup_route_changes_state(SetupRoute::DownloadLog));
    CHECK_FALSE(setup_route_changes_state(SetupRoute::GetBundle));
    CHECK_FALSE(setup_route_changes_state(SetupRoute::DownloadBundle));

    DownloadServerFixture fx;
    int calls = 0;
    fx.answer = [&](SetupRoute) {
        ++calls;
        return SetupReply{202, R"({"state":"working"})"};
    };
    // No X-Helix-Touch: a cross-site form post.
    const auto refused =
        raw_http(fx.server->port(), "POST", "/setup/api/bundle",
                 {{"Content-Type", "application/json"}, {kPairHeaderName, "tok"}}, "{}");
    CHECK(refused.status == 403);
    CHECK(calls == 0);
    const auto ok = raw_http(
        fx.server->port(), "POST", "/setup/api/bundle",
        {{"Content-Type", "application/json"}, {"X-Helix-Touch", "1"}, {kPairHeaderName, "tok"}},
        "{}");
    CHECK(ok.status == 202);
    CHECK(calls == 1);
}

TEST_CASE("web_setup http: a request pipelined behind a download neither breaks it nor holds "
          "its slot",
          "[web_setup][files][http][remote_screen]") {
    DownloadServerFixture fx;
    fx.answer = [](SetupRoute) {
        SetupReply r;
        r.download = std::make_shared<CountingDownload>(3, 70000);
        return r;
    };
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(fx.server->port()));
    REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    const std::string one = "GET /setup/api/log/download HTTP/1.1\r\nHost: 127.0.0.1\r\n" +
                            std::string(kPairHeaderName) + ": tok\r\n\r\n";
    const std::string two = one + one;
    ::send(fd, two.data(), two.size(), 0);
    std::string raw;
    char buf[8192];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
        raw.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    CHECK(n == 0); // closed, not left hanging
    const size_t split = raw.find("\r\n\r\n");
    REQUIRE(split != std::string::npos);
    bool ok = false;
    CHECK(dechunk(raw.substr(split + 4), ok).size() == 3u * 70000u);
    CHECK(ok);
    // Both download slots are free again.
    for (int i = 0; i < 3; ++i) {
        CHECK(fx.get("/setup/api/log/download").status == 200);
    }
}

TEST_CASE("web_setup http: a download ends when its browser is unpaired",
          "[web_setup][files][http][remote_screen]") {
    DownloadServerFixture fx;
    auto source = std::make_shared<CountingDownload>(2000, 64 * 1024);
    fx.answer = [&](SetupRoute) {
        SetupReply r;
        r.download = source;
        return r;
    };
    const int fd = open_get(fx.server->port(), "/setup/api/log/download");
    REQUIRE(fd >= 0);
    REQUIRE(wait_until([&] { return source->asked.load() > 0; }, 2000ms));
    fx.pairing->forget_all();
    // Reading lets the server ask for more; an unpaired browser gets no more pieces.
    timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string body;
    char buf[65536];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
        body.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    CHECK(n == 0);
    CHECK(source->asked.load() < 2000);
    CHECK(body.find("\r\n0\r\n\r\n") == std::string::npos); // ended broken, not whole
}
