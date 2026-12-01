// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_sounds.cpp
 * @brief Sound theme uploads: the endpoint's rules and the streamed upload route.
 */

#include "../test_helpers/raw_http_client.h"
#include "../test_helpers/unique_temp_dir.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "web_setup_files.h"
#include "web_setup_sounds.h"

#include <arpa/inet.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using helix::test::raw_http;
using helix::test::ScopedTempDir;
using namespace std::chrono_literals;

namespace {

/// A theme the app's parser loads, padded with a description to @p size bytes.
std::string theme_text(size_t size = 0) {
    std::string t = R"({"name":"mine","description":")";
    const std::string tail = R"(","sounds":{"button_tap":{"steps":[{"freq":1000,"dur":40}]}}})";
    if (size > t.size() + tail.size()) {
        t += std::string(size - t.size() - tail.size(), 'x');
    }
    return t + tail;
}

void put(const std::string& path, const std::string& text) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

bool on_disk(const std::string& p) {
    std::error_code ec;
    return std::filesystem::exists(p, ec);
}

/// No `<anything>.part` left in @p dir.
bool no_partial_files(const std::string& dir) {
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        if (e.path().extension() == ".part") {
            return false;
        }
    }
    return true;
}

struct SoundsFx {
    ScopedTempDir dir{"web_setup_sounds"};
    std::string active = "default";
    uint64_t free = uint64_t{1} << 40;
    int changed = 0; ///< times the device's theme list was told to refresh
    std::unique_ptr<SoundsEndpoint> ep;

    SoundsFx() {
        put(shipped() + "/default.json", theme_text());
        SoundsEndpoint::Env env = app_sounds_env(); // the app's validator
        env.user_dir = user();
        env.shipped_dir = shipped();
        env.active_theme = [this] { return active; };
        env.free_bytes = [this](const std::string&) { return free; };
        env.themes_changed = [this] { ++changed; };
        ep = std::make_unique<SoundsEndpoint>(std::move(env));
    }
    std::string user() const {
        return dir.file("sounds");
    }
    std::string shipped() const {
        return dir.file("shipped");
    }
    std::string user_file(const std::string& name) const {
        return user() + "/" + name + ".json";
    }
    SetupReply begin(const std::string& name, size_t length) {
        return ep->handle(SetupRoute::UploadSound, std::to_string(length), "name=" + name);
    }
    std::string reason(const SetupReply& r) {
        return nlohmann::json::parse(r.body, nullptr, false).value("reason", "");
    }
};

} // namespace

TEST_CASE("web_setup sounds: an upload is refused before a byte when it cannot be kept",
          "[web_setup][sounds]") {
    SoundsFx fx;
    CHECK(fx.reason(fx.begin("../x", 10)) == "bad_name");
    CHECK(fx.reason(fx.begin("Upper", 10)) == "bad_name");
    CHECK(fx.begin("mine", kMaxSoundThemeBytes + 1).status == 413);
    CHECK(fx.reason(fx.begin("mine", 0)) == "empty");
    CHECK(fx.reason(fx.begin("default", 10)) == "shipped_name");
    put(fx.user_file("taken"), theme_text());
    CHECK(fx.reason(fx.begin("taken", 10)) == "exists");
    fx.free = kSpareDiskBytes + 5;
    CHECK(fx.begin("mine", 10).status == 507);
    CHECK_FALSE(on_disk(fx.user_file("mine")));
    CHECK(no_partial_files(fx.user()));
}

TEST_CASE("web_setup sounds: a theme is moved into place only once it parses",
          "[web_setup][sounds]") {
    SoundsFx fx;
    const std::string good = theme_text();
    SetupReply r = fx.begin("mine", good.size());
    REQUIRE(r.upload);
    CHECK(on_disk(fx.user_file("mine") + ".part"));
    CHECK_FALSE(on_disk(fx.user_file("mine"))); // the theme scan sees nothing yet
    REQUIRE(r.upload->write(good.data(), 10));
    REQUIRE(r.upload->write(good.data() + 10, good.size() - 10));
    CHECK(fx.changed == 0);
    const SetupReply done = r.upload->finish();
    CHECK(done.status == 201);
    CHECK(fx.changed == 1); // an open Sound Theme dropdown gets the new list
    r.upload.reset();
    CHECK(on_disk(fx.user_file("mine")));
    CHECK(no_partial_files(fx.user()));

    for (const std::string bad :
         {std::string("{}"), std::string("not json"), std::string(R"({"name":"x","sounds":{}})")}) {
        INFO(bad);
        SetupReply b = fx.begin("bad", bad.size());
        REQUIRE(b.upload);
        b.upload->write(bad.data(), bad.size());
        CHECK(b.upload->finish().status == 400);
        b.upload.reset();
        CHECK_FALSE(on_disk(fx.user_file("bad")));
        CHECK(no_partial_files(fx.user()));
    }

    CHECK(fx.changed == 1); // a refused theme changed no list

    // Abandoned part-way: nothing is left.
    SetupReply gone = fx.begin("gone", good.size());
    REQUIRE(gone.upload);
    gone.upload->write(good.data(), 5);
    gone.upload.reset();
    CHECK_FALSE(on_disk(fx.user_file("gone")));
    CHECK(no_partial_files(fx.user()));
}

TEST_CASE("web_setup sounds: the list marks user themes and the active one; only an unused "
          "user theme is deleted",
          "[web_setup][sounds]") {
    SoundsFx fx;
    put(fx.user_file("mine"), theme_text());
    put(fx.user_file("other"), theme_text());
    fx.active = "mine";
    const auto list = nlohmann::json::parse(fx.ep->handle(SetupRoute::GetSounds, "", "").body);
    REQUIRE(list["themes"].size() == 3);
    CHECK(list["themes"][0] ==
          nlohmann::json{{"name", "default"}, {"user", false}, {"active", false}});
    CHECK(list["themes"][1] == nlohmann::json{{"name", "mine"}, {"user", true}, {"active", true}});

    CHECK(fx.reason(fx.ep->handle(SetupRoute::DeleteSound, R"({"name":"mine"})", "")) == "in_use");
    CHECK(fx.ep->handle(SetupRoute::DeleteSound, R"({"name":"default"})", "").status == 404);
    CHECK(fx.changed == 0);
    CHECK(fx.ep->handle(SetupRoute::DeleteSound, R"({"name":"other"})", "").status == 200);
    CHECK(fx.changed == 1);
    CHECK_FALSE(on_disk(fx.user_file("other")));
    CHECK(on_disk(fx.user_file("mine")));

    const SetupReply dl = fx.ep->handle(SetupRoute::DownloadSound, "", "name=mine");
    REQUIRE(dl.download);
    CHECK(dl.filename == "mine.json");
    CHECK(fx.ep->handle(SetupRoute::DownloadSound, "", "name=default").status == 404);
}

TEST_CASE("web_setup sounds: only upload paths get the larger header-stage ceiling",
          "[web_setup][sounds]") {
    CHECK(is_setup_upload_route(true, "/setup/api/upload/sound"));
    CHECK_FALSE(is_setup_upload_route(false, "/setup/api/upload/sound")); // a PUT or GET
    CHECK_FALSE(is_setup_upload_route(true, "/setup/api/upload/other"));
    CHECK_FALSE(is_setup_upload_route(true, "/setup/api/upload/"));
    CHECK_FALSE(is_setup_upload_route(true, "/setup/api/layout"));
    CHECK_FALSE(is_setup_upload_route(true, "/x/setup/api/upload/sound"));
    CHECK(request_body_allowed(true, "40000", "", kMaxUploadBytes));
    CHECK_FALSE(request_body_allowed(true, "40000", ""));
    CHECK_FALSE(
        request_body_allowed(true, std::to_string(kMaxUploadBytes + 1), "", kMaxUploadBytes));
    CHECK_FALSE(request_body_allowed(true, "", "chunked", kMaxUploadBytes));
}

namespace {

struct UploadServerFx : SoundsFx {
    std::shared_ptr<ScreenFrameStore> store = std::make_shared<ScreenFrameStore>();
    std::shared_ptr<PairingStore> pairing = std::make_shared<PairingStore>(
        "123456", std::vector<std::string>{"tok"}, PairingStore::Persist{});
    std::mutex mutex;
    std::unique_ptr<ScreenHttpServer> server;

    explicit UploadServerFx(int deadline_ms = 60 * 1000) {
        ScreenServerHooks hooks;
        hooks.request_full_redraw = [] {};
        hooks.is_printing = [] { return false; };
        hooks.pairing = pairing;
        hooks.web_setup = [this](SetupRoute route, const std::string& body, const std::string&,
                                 const std::string& query) {
            std::lock_guard<std::mutex> lock(mutex);
            return ep->handle(route, body, query);
        };
        server = std::make_unique<ScreenHttpServer>(store, hooks);
        ScreenServerConfig cfg;
        cfg.bind_host = "127.0.0.1";
        cfg.port = 0;
        cfg.lan_mode = true;
        cfg.upload_deadline_ms = deadline_ms;
        REQUIRE(server->start(cfg));
    }
    ~UploadServerFx() {
        server->stop();
    }

    helix::test::RawHttpReply upload(const std::string& name, const std::string& body,
                                     bool touch = true, bool paired = true) {
        std::vector<std::pair<std::string, std::string>> h = {{"Content-Type", "application/json"}};
        if (touch) {
            h.push_back({"X-Helix-Touch", "1"});
        }
        if (paired) {
            h.push_back({kPairHeaderName, "tok"});
        }
        return raw_http(server->port(), "POST", "/setup/api/upload/sound?name=" + name, h, body);
    }

    /// Sends @p head (request line and headers) and @p body on a connection it leaves
    /// open; the socket, or -1.
    int send_raw(const std::string& head, const std::string& body) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(server->port()));
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return -1;
        }
        timeval tv{2, 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        const std::string all = head + body;
        ::send(fd, all.data(), all.size(), 0);
        return fd;
    }

    /// An upload's headers for @p declared bytes and @p sent bytes of its body, on a
    /// connection left open.
    int open_upload(const std::string& name, size_t declared, size_t sent,
                    const std::string& token = "tok") {
        return send_raw("POST /setup/api/upload/sound?name=" + name +
                            " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                            "X-Helix-Touch: 1\r\n" +
                            kPairHeaderName + ": " + token +
                            "\r\nContent-Length: " + std::to_string(declared) + "\r\n\r\n",
                        std::string(sent, '{'));
    }

    /// Sends the headers for @p declared bytes and only @p sent of them, waits until
    /// @p started says the upload is under way, then hangs up.
    void upload_and_hang_up(const std::string& name, size_t declared, size_t sent,
                            const std::function<bool()>& started) {
        const int fd = open_upload(name, declared, sent);
        REQUIRE(fd >= 0);
        const auto end = std::chrono::steady_clock::now() + 2s;
        while (!started() && std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(2ms);
        }
        ::close(fd);
    }

    bool part_has_bytes(const std::string& name) {
        std::error_code ec;
        const std::string part = user_file(name) + ".part";
        return on_disk(part) && std::filesystem::file_size(part, ec) > 0;
    }
};

bool wait_for(const std::function<bool()>& pred) {
    const auto end = std::chrono::steady_clock::now() + 2s;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) {
            return false;
        }
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

} // namespace

TEST_CASE("web_setup http: a theme over the 32 KB request cap streams to its file",
          "[web_setup][sounds][http][remote_screen]") {
    UploadServerFx fx;
    const std::string big = theme_text(40000); // past kMaxRequestBodyBytes
    REQUIRE(big.size() > kMaxRequestBodyBytes);

    CHECK(fx.upload("mine", big, true, false).status == 401);
    CHECK(fx.upload("mine", big, false).status == 403);
    CHECK_FALSE(on_disk(fx.user_file("mine")));

    const auto r = fx.upload("mine", big);
    CHECK(r.status == 201);
    CHECK(r.has_header("cache-control: no-store"));
    std::ifstream in(fx.user_file("mine"), std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(got == big);
    CHECK(no_partial_files(fx.user()));

    // A file that does not parse never lands.
    CHECK(fx.upload("broken", std::string(40000, 'x')).status == 400);
    CHECK_FALSE(on_disk(fx.user_file("broken")));
    // Over the theme limit: refused at once.
    CHECK(fx.upload("huge", theme_text(kMaxSoundThemeBytes + 10)).status == 413);
    CHECK(no_partial_files(fx.user()));
}

TEST_CASE("web_setup http: a browser that leaves mid-upload leaves no partial file",
          "[web_setup][sounds][http][remote_screen]") {
    UploadServerFx fx;
    const std::string part = fx.user_file("halfway") + ".part";
    fx.upload_and_hang_up("halfway", 50000, 20000, [&] {
        std::error_code ec;
        return on_disk(part) && std::filesystem::file_size(part, ec) > 0;
    });
    CHECK(wait_for([&] { return no_partial_files(fx.user()); }));
    CHECK_FALSE(on_disk(fx.user_file("halfway")));
    // The server takes the next upload.
    CHECK(fx.upload("after", theme_text()).status == 201);
}

namespace {

/// Reads @p fd until the server closes it or 2 s pass; true when it closed.
bool read_to_close(int fd, std::string* got = nullptr) {
    char buf[4096];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
        if (got) {
            got->append(buf, static_cast<size_t>(n));
        }
    }
    return n == 0;
}

} // namespace

TEST_CASE("web_setup http: only a POST to a real upload route gets the larger body cap",
          "[web_setup][sounds][http][remote_screen]") {
    UploadServerFx fx;
    const std::string rest = " HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                             "Content-Length: 100000\r\n\r\n";
    // No handler takes these bodies, so libhv would buffer them, before any auth.
    // A path that reads as the upload route once decoded or cut at '#' is not the
    // string the router matches, so it matches no handler either.
    for (const std::string& line :
         {std::string("POST /setup/api/upload/other"), std::string("PUT /setup/api/upload/sound"),
          std::string("GET /setup/api/upload/sound"), std::string("POST /setup/api/upload/%73ound"),
          std::string("POST /setup/api/upload/sound#x")}) {
        INFO(line);
        const int fd = fx.send_raw(line + rest, "");
        REQUIRE(fd >= 0);
        std::string got;
        CHECK(read_to_close(fd, &got)); // refused without waiting for 100 KB
        CHECK((got.empty() || got.find(" 413 ") != std::string::npos));
        ::close(fd);
    }
}

TEST_CASE("web_setup http: a stalled upload is ended at its deadline, its file removed",
          "[web_setup][sounds][http][remote_screen]") {
    UploadServerFx fx(80);
    const int fd = fx.open_upload("stalled", 50000, 1000);
    REQUIRE(fd >= 0);
    REQUIRE(wait_for([&] { return fx.part_has_bytes("stalled"); }));
    CHECK(read_to_close(fd)); // the server hangs up on it
    CHECK(no_partial_files(fx.user()));
    ::close(fd);
    CHECK(fx.upload("next", theme_text()).status == 201);
}

TEST_CASE("web_setup http: an upload ends when its browser is unpaired mid-body",
          "[web_setup][sounds][http][remote_screen]") {
    UploadServerFx fx;
    const int fd = fx.open_upload("unpaired", 50000, 1000);
    REQUIRE(fd >= 0);
    REQUIRE(wait_for([&] { return fx.part_has_bytes("unpaired"); }));
    fx.pairing->forget_all(); // Forget Paired Browsers
    const std::string more(1000, '{');
    ::send(fd, more.data(), more.size(), MSG_NOSIGNAL);
    CHECK(wait_for([&] { return no_partial_files(fx.user()); }));
    CHECK_FALSE(on_disk(fx.user_file("unpaired")));
    ::close(fd);
}

TEST_CASE("web_setup http: a busy upload slot is told only to a browser that passed auth",
          "[web_setup][sounds][http][remote_screen]") {
    UploadServerFx fx;
    const int fd = fx.open_upload("first", 50000, 1000);
    REQUIRE(fd >= 0);
    REQUIRE(wait_for([&] { return fx.part_has_bytes("first"); }));
    CHECK(fx.upload("second", theme_text(), true, false).status == 401);
    CHECK(fx.upload("second", theme_text()).status == 503);
    ::close(fd);
}

TEST_CASE("web_setup sounds: a temp file never follows a planted link, and a theme never "
          "replaces a file",
          "[web_setup][sounds]") {
    SoundsFx fx;
    std::filesystem::create_directories(fx.user());
    const std::string victim = fx.dir.file("victim.txt");
    put(victim, "keep");
    std::filesystem::create_symlink(victim, fx.user_file("planted") + ".part");
    SetupReply r = fx.begin("planted", 10);
    REQUIRE(r.upload);
    r.upload->write("0123456789", 10);
    r.upload.reset();
    std::ifstream in(victim);
    std::string kept;
    std::getline(in, kept);
    CHECK(kept == "keep");

    put(fx.dir.file("a"), "new");
    put(fx.dir.file("b"), "old");
    CHECK_FALSE(rename_no_replace(fx.dir.file("a"), fx.dir.file("b")));
    CHECK(on_disk(fx.dir.file("a")));
    std::ifstream b(fx.dir.file("b"));
    std::string old_text;
    std::getline(b, old_text);
    CHECK(old_text == "old");
    CHECK(rename_no_replace(fx.dir.file("a"), fx.dir.file("c")));
    CHECK_FALSE(on_disk(fx.dir.file("a")));
}
