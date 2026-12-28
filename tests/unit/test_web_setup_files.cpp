// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/raw_http_client.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/update_queue.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "system/debug_bundle_collector.h"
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
#include <zlib.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using helix::test::raw_http;
using helix::test::ScopedTempDir;
using namespace std::chrono_literals;
using helix::test::raw_http_dechunk;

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

/// A FilesEndpoint whose bundle worker and UI hops run when the case says so.
struct BundleFixture {
    ScopedTempDir dir{"web_setup_bundle"};
    std::vector<std::function<void()>> slow;
    std::vector<std::function<void()>> ui;
    int prepares = 0;
    helix::BundleResult refusal; ///< a wait set here refuses the next send
    std::function<void(const helix::BundleResult&)> sent;
    std::vector<uint8_t> bytes = std::vector<uint8_t>(500, 0x1F);
    std::unique_ptr<FilesEndpoint> ep;
    int64_t now = 1764547200;
    int64_t steady = 1000; ///< the spacing clock, apart from the wall clock

    BundleFixture() {
        FilesEndpoint::Env env;
        env.bundle_dir = dir.file("web_setup");
        env.prepare_bundle = [this]() -> std::function<std::vector<uint8_t>()> {
            ++prepares;
            return [this] { return bytes; };
        };
        env.send_bundle = [this](std::function<void(const helix::BundleResult&)> done) {
            if (refusal.retry_after_s > 0) {
                done(refusal);
                return;
            }
            sent = std::move(done);
        };
        env.run_slow = [this](std::function<void()> w) { slow.push_back(std::move(w)); };
        env.to_ui = [this](std::function<void()> w) { ui.push_back(std::move(w)); };
        env.free_bytes = [](const std::string&) { return uint64_t{1} << 40; };
        env.now_unix = [this] { return now; };
        env.now_steady = [this] { return steady; };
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

/// Every secret the device keeps, at its real settings path, each a value no other
/// part of a bundle could hold by chance.
struct Secret {
    const char* path;
    nlohmann::json value;
    std::string text; ///< What must not appear anywhere in what is served
    /// Whether a log line carrying it is redacted by the log download. An SSID is
    /// arbitrary text no rule can tell from log content: its log call sites keep it
    /// out (include/core/log_redact.h), and the sanitizer leaves `ssid=` lines alone.
    bool redacted_in_log = true;
};

/// The lock PIN's record, in the plain SHA-256 form and in the salted PBKDF2 one.
const std::string kHexPin = "7f3a9c1e5b2d4f60718293a4b5c6d7e8f90a1b2c3d4e5f60718293a4b5c6d7e8";

const std::string kKdfPin = "pbkdf2-sha512$210000$9a8b7c6d5e4f3a2b1c0d$"
                            "0f1e2d3c4b5a69788796a5b4c3d2e1f00f1e2d3c4b5a6978";

std::vector<Secret> secrets(const std::string& pin_hash) {
    return {
        {"/security/pin_hash", pin_hash, pin_hash},
        {"/remote_screen/pair_secret", "482913", "482913"},
        {"/remote_screen/paired_tokens", nlohmann::json::array({"Zq9TokenPairedBrowserValue01"}),
         "Zq9TokenPairedBrowserValue01"},
        {"/wifi/ssid", "HomeNetSecretSsid", "HomeNetSecretSsid", false},
        {"/printers/default/moonraker_api_key", "mrkApiKeyValue0123456789",
         "mrkApiKeyValue0123456789"},
        {"/spoolman/api_key", "spoolmanKeyValue987654321", "spoolmanKeyValue987654321"},
    };
}

/// The settings.json the bundle reads, with every secret seeded.
void write_settings(const std::string& path, const std::vector<Secret>& seeded) {
    nlohmann::json j = {{"config_version", 9}};
    for (const Secret& s : seeded) {
        j[nlohmann::json::json_pointer(s.path)] = s.value;
    }
    std::ofstream(path) << j.dump(2);
}

std::string gunzip(const std::string& in) {
    z_stream zs{};
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        return {};
    }
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    std::string out;
    char buf[16384];
    int ret = Z_OK;
    while (ret == Z_OK) {
        zs.next_out = reinterpret_cast<Bytef*>(buf);
        zs.avail_out = sizeof(buf);
        ret = inflate(&zs, Z_NO_FLUSH);
        out.append(buf, sizeof(buf) - zs.avail_out);
    }
    inflateEnd(&zs);
    return ret == Z_STREAM_END ? out : std::string();
}

/// The screen server with the app's own files endpoint behind it, on a scratch config.
struct SecretsFx : LVGLTestFixture {
    ScopedTempDir dir{"web_setup_secrets"};
    ScopedEnv config_env{"HELIX_CONFIG_DIR", dir.path().c_str()};
    std::shared_ptr<ScreenFrameStore> store = std::make_shared<ScreenFrameStore>();
    std::shared_ptr<PairingStore> pairing = std::make_shared<PairingStore>(
        "123456", std::vector<std::string>{"tok"}, PairingStore::Persist{});
    std::unique_ptr<FilesEndpoint> ep;
    std::unique_ptr<ScreenHttpServer> server;

    SecretsFx() {
        FilesEndpoint::Env env = app_files_env(); // the app's log, redaction and bundle
        env.bundle_dir = dir.file("web_setup");
        // The log file the app writes: tests run without the app's log sinks, so the
        // case writes the lines itself in the file sink's format.
        env.log_file = [this] { return dir.file("helixscreen.log"); };
        env.run_slow = [](std::function<void()> w) { w(); };
        env.to_ui = [](std::function<void()> w) { w(); };
        ep = std::make_unique<FilesEndpoint>(std::move(env));

        ScreenServerHooks hooks;
        hooks.request_full_redraw = [] {};
        hooks.is_printing = [] { return false; };
        hooks.pairing = pairing;
        // Only the downloads go through the HTTP thread here; they open a file or
        // read the log, and touch nothing of the UI thread's.
        hooks.web_setup = [this](SetupRoute route, const std::string& body, const std::string&,
                                 const std::string& query) {
            return ep->handle(route, body, query);
        };
        server = std::make_unique<ScreenHttpServer>(store, hooks);
        ScreenServerConfig cfg;
        cfg.bind_host = "127.0.0.1";
        cfg.port = 0;
        cfg.lan_mode = true;
        REQUIRE(server->start(cfg));
    }
    ~SecretsFx() override {
        server->stop();
    }

    std::string download(const std::string& path) {
        const auto r = raw_http(server->port(), "GET", path, {{kPairHeaderName, "tok"}});
        REQUIRE(r.status == 200);
        bool ok = false;
        std::string body = raw_http_dechunk(r.body, ok);
        REQUIRE(ok);
        return body;
    }
};

} // namespace

// Web Setup's log and debug bundle routes, and the server's streamed downloads.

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

TEST_CASE("web_setup files: a sent bundle shows its share code, a refusal says why",
          "[web_setup][files]") {
    BundleFixture fx;
    REQUIRE(fx.ep->handle(SetupRoute::SendBundle, "{}", "").status == 202);
    CHECK(fx.status()["send"]["state"] == "sending");
    CHECK(fx.ep->handle(SetupRoute::SendBundle, "{}", "").status == 409);
    helix::BundleResult sent;
    sent.success = true;
    sent.share_code = "ABCD1234";
    fx.sent(sent);
    CHECK(fx.status()["send"]["share_code"] == "ABCD1234");

    fx.refusal.retry_after_s = 40;
    fx.refusal.previous_code = "ABCD1234";
    const auto refused = fx.ep->handle(SetupRoute::SendBundle, "{}", "");
    CHECK(refused.status == 429);
    CHECK(refused.body.find("ABCD1234") != std::string::npos);
    CHECK(fx.status()["send"]["state"] == "sent");

    // The code is gone with the browsers it was shown to.
    fx.ep->forget();
    CHECK_FALSE(fx.status().contains("send"));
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
    fx.steady += kBundleCooldownSeconds;
    REQUIRE(fx.ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    fx.run_all();
    REQUIRE(std::filesystem::exists(fx.bundle_file()));
    fx.ep->forget();
    CHECK_FALSE(std::filesystem::exists(fx.bundle_file()));
    CHECK(fx.ep->handle(SetupRoute::DownloadBundle, "", "").status == 404);
}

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
    const std::string body = helix::test::raw_http_dechunk(r.body, ok);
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
    CHECK(helix::test::raw_http_dechunk(r.body, ok) == "first");
    CHECK_FALSE(ok);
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
    CHECK(helix::test::raw_http_dechunk(raw.substr(split + 4), ok).size() == 3u * 70000u);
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

// No secret the device keeps reaches a browser through Web Setup's bundle or log
// downloads, even a paired one.

TEST_CASE_METHOD(SecretsFx,
                 "web_setup secrets: no kept secret reaches a browser in the bundle or the log",
                 "[web_setup][files][debug-bundle][slow]") {
    // Slow: the bundle is the real collector, which walks this host.
    const std::string pin = GENERATE(kHexPin, kKdfPin);
    const std::vector<Secret> seeded = secrets(pin);
    write_settings(dir.file("settings.json"), seeded);

    // The bundle, made the way POST setup/api/bundle makes it, fetched as a browser does.
    REQUIRE(ep->handle(SetupRoute::StartBundle, "{}", "").status == 202);
    helix::ui::UpdateQueue::instance().drain();
    const std::string bundle = gunzip(download("/setup/api/bundle/download"));
    REQUIRE_FALSE(bundle.empty());
    const auto parsed = nlohmann::json::parse(bundle, nullptr, false);
    REQUIRE(parsed.is_object());
    // The fixture's settings are what the bundle read: the case reaches the sanitizer.
    REQUIRE(parsed.contains("settings"));
    CHECK(parsed["settings"].value("config_version", 0) == 9);

    // The log, with each value written to it the way a careless log line would.
    const std::string marker = "web-setup-secrets-marker-31337";
    {
        std::ofstream logf(dir.file("helixscreen.log"));
        logf << "[2026-12-01 16:00:00.000] [+00000.001] [warn] [1] [SecretsTest] " << marker
             << "\n";
        for (const Secret& s : seeded) {
            if (!s.redacted_in_log) {
                continue;
            }
            const std::string path(s.path);
            const std::string key = path.substr(path.rfind('/') + 1);
            logf << "[2026-12-01 16:00:00.000] [+00000.001] [info] [1] [SecretsTest] " << key << "="
                 << s.text << "\n";
        }
    }
    const std::string log = download("/setup/api/log/download");
    REQUIRE(log.find(marker) != std::string::npos); // the logged lines are in what was served

    for (const Secret& s : seeded) {
        INFO(s.path);
        CHECK(bundle.find(s.text) == std::string::npos);
        CHECK(log.find(s.text) == std::string::npos);
    }
}
