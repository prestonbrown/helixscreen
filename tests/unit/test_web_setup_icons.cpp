// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_icons.cpp
 * @brief Web Setup's custom icons: what an upload must pass before anything is stored,
 *        the in-use delete refusal, the one-deep revert, and the streamed upload route.
 */

#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/raw_http_client.h"
#include "../test_helpers/unique_temp_dir.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "user_icons.h"
#include "web_setup_files.h"
#include "web_setup_icons.h"
#include "web_setup_sounds.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using helix::test::raw_http;
using helix::test::ScopedTempDir;

namespace {

std::string read_whole(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool on_disk(const std::string& p) {
    std::error_code ec;
    return std::filesystem::exists(p, ec);
}

/// The names of the files in @p dir.
std::vector<std::string> files_in(const std::string& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        names.push_back(e.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

struct IconsFx {
    ScopedTempDir dir{"web_setup_icons"};
    uint64_t free = uint64_t{1} << 40;
    std::vector<std::string> users; ///< what used_by answers for "flux"
    int changed = 0;
    std::unique_ptr<IconsEndpoint> ep;
    std::string png; ///< a valid 32 px PNG's bytes

    IconsFx() {
        std::filesystem::create_directories(icons());
        REQUIRE(helix::test::write_square_png(dir.file("square.png"), 32, 32));
        png = read_whole(dir.file("square.png"));
        put("flux.png", png);
        IconsEndpoint::Env env;
        env.icons_dir = icons();
        env.cache_dir = dir.file("cache");
        env.free_bytes = [this](const std::string&) { return free; };
        env.used_by = [this](const std::string& name) {
            return name == "flux" ? users : std::vector<std::string>{};
        };
        env.icons_changed = [this] { ++changed; };
        ep = std::make_unique<IconsEndpoint>(std::move(env));
    }
    std::string icons() const {
        return dir.file("icons");
    }
    void put(const std::string& name, const std::string& bytes) {
        helix::test::write_bytes(icons() + "/" + name, bytes.data(), bytes.size());
    }
    SetupReply begin(const std::string& name, size_t length) {
        return ep->handle(SetupRoute::UploadIcon, std::to_string(length), "name=" + name);
    }
    /// A whole upload through the endpoint, as the server streams it.
    SetupReply upload(const std::string& name, const std::string& bytes) {
        SetupReply r = begin(name, bytes.size());
        if (!r.upload) {
            return r;
        }
        REQUIRE(r.upload->write(bytes.data(), bytes.size()));
        SetupReply done = r.upload->finish();
        r.upload.reset();
        return done;
    }
    SetupReply post(SetupRoute route, const std::string& name) {
        return ep->handle(route, nlohmann::json{{"name", name}}.dump(), "");
    }
    static std::string reason(const SetupReply& r) {
        return nlohmann::json::parse(r.body, nullptr, false).value("reason", "");
    }
};

} // namespace

TEST_CASE("web_setup icons: an upload is refused before a byte when it cannot be kept",
          "[web_setup][icons]") {
    IconsFx fx;
    // Names never form a path.
    for (const char* bad : {"..%2Fx", "../x", "a/b", "", "Flux", "a.png", "x%00y",
                            "123456789012345678901234567890123"}) {
        CAPTURE(bad);
        const auto r = fx.begin(bad, 100);
        CHECK(r.status == 400);
        CHECK(IconsFx::reason(r) == "bad_name");
        CHECK_FALSE(r.upload);
    }
    CHECK(IconsFx::reason(fx.begin("ok", 0)) == "empty");
    const auto big = fx.begin("ok", user_icons::kMaxSourceBytes + 1);
    CHECK(big.status == 413);
    CHECK(fx.begin("ok", user_icons::kMaxSourceBytes).upload);

    // A name the folder has, whatever the extension.
    const auto taken = fx.begin("flux", 100);
    CHECK(taken.status == 409);
    CHECK(IconsFx::reason(taken) == "exists");

    fx.free = 100;
    CHECK(fx.begin("ok", 100).status == 507);
    fx.free = uint64_t{1} << 40;

    for (size_t i = 1; i < user_icons::kMaxIcons; ++i) {
        fx.put("i" + std::to_string(i) + ".png", fx.png);
    }
    const auto full = fx.begin("ok", 100);
    CHECK(full.status == 409);
    CHECK(IconsFx::reason(full) == "limit");
    CHECK(fx.changed == 0);
}

TEST_CASE("web_setup icons: a picture is placed only once it converts", "[web_setup][icons]") {
    IconsFx fx;
    const auto ok = fx.upload("bolt", fx.png);
    CHECK(ok.status == 201);
    CHECK(read_whole(fx.icons() + "/bolt.png") == fx.png);
    CHECK(fx.changed == 1);
    // Converted before it was placed: the cache is already there.
    const std::string key = user_icons::cache_key(fx.icons() + "/bolt.png");
    CHECK(on_disk(user_icons::cache_file(fx.dir.file("cache"), "bolt", key)));

    // The extension comes from the bytes, not from anything the browser said.
    REQUIRE(helix::test::write_square_jpg(fx.dir.file("photo.jpg"), 32, 32));
    CHECK(fx.upload("photo", read_whole(fx.dir.file("photo.jpg"))).status == 201);
    CHECK(on_disk(fx.icons() + "/photo.jpg"));

    const std::string gif = "GIF89a\x01\x00\x01\x00\x80\x00\x00";
    const auto not_image = fx.upload("anim", gif);
    CHECK(not_image.status == 400);
    CHECK(IconsFx::reason(not_image) == "not_image");

    REQUIRE(
        helix::test::write_square_png(fx.dir.file("tall.png"), 4, user_icons::kMaxSourceSide + 1));
    const auto tall = fx.upload("tall", read_whole(fx.dir.file("tall.png")));
    CHECK(tall.status == 400);
    CHECK(IconsFx::reason(tall) == "too_many_pixels");

    const auto cut = fx.upload("cut", fx.png.substr(0, 60));
    CHECK(cut.status == 400);
    CHECK(IconsFx::reason(cut) == "undecodable");

    // Nothing refused reached the folder, and no temp file stayed.
    CHECK(files_in(fx.icons()) == std::vector<std::string>{"bolt.png", "flux.png", "photo.jpg"});
    CHECK(fx.changed == 2);
}

TEST_CASE("web_setup icons: an icon a tile shows is not deleted; a delete reverts",
          "[web_setup][icons]") {
    IconsFx fx;
    fx.users = {"Voron: Macro Button"};
    const auto refused = fx.post(SetupRoute::DeleteIcon, "flux");
    CHECK(refused.status == 409);
    auto body = nlohmann::json::parse(refused.body, nullptr, false);
    CHECK(body.value("reason", "") == "in_use");
    CHECK(body["used_by"] == nlohmann::json::array({"Voron: Macro Button"}));
    CHECK(on_disk(fx.icons() + "/flux.png"));
    CHECK(fx.post(SetupRoute::DeleteIcon, "nope").status == 404);

    fx.users.clear();
    CHECK(fx.post(SetupRoute::DeleteIcon, "flux").status == 200);
    CHECK_FALSE(on_disk(fx.icons() + "/flux.png"));
    CHECK(fx.changed == 1);

    // The revert puts the same bytes back under the same name, once.
    CHECK(fx.ep->handle(SetupRoute::RevertIcons, "{}", "").status == 200);
    CHECK(read_whole(fx.icons() + "/flux.png") == fx.png);
    CHECK(fx.changed == 2);
    const auto again = fx.ep->handle(SetupRoute::RevertIcons, "{}", "");
    CHECK(again.status == 404);
    CHECK(IconsFx::reason(again) == "nothing_to_revert");

    // A forgotten revert is gone.
    CHECK(fx.post(SetupRoute::DeleteIcon, "flux").status == 200);
    fx.ep->forget();
    CHECK(fx.ep->handle(SetupRoute::RevertIcons, "{}", "").status == 404);
    CHECK_FALSE(on_disk(fx.icons() + "/flux.png"));
}

TEST_CASE("web_setup icons: reverting an upload removes it unless a tile took it",
          "[web_setup][icons]") {
    IconsFx fx;
    std::filesystem::remove(fx.icons() + "/flux.png");
    REQUIRE(fx.upload("flux", fx.png).status == 201);
    fx.users = {"Voron: Macro Button"};
    const auto refused = fx.ep->handle(SetupRoute::RevertIcons, "{}", "");
    CHECK(refused.status == 409);
    CHECK(IconsFx::reason(refused) == "in_use");
    CHECK(on_disk(fx.icons() + "/flux.png"));

    fx.users.clear();
    CHECK(fx.ep->handle(SetupRoute::RevertIcons, "{}", "").status == 200);
    CHECK_FALSE(on_disk(fx.icons() + "/flux.png"));
}

TEST_CASE("web_setup icons: an upload's revert removes only the file it placed",
          "[web_setup][icons]") {
    IconsFx fx;
    std::filesystem::remove(fx.icons() + "/flux.png");
    REQUIRE(fx.upload("flux", fx.png).status == 201);

    // Removed by hand, and another picture put in under the same icon name.
    std::filesystem::remove(fx.icons() + "/flux.png");
    REQUIRE(helix::test::write_square_jpg(fx.icons() + "/Flux.jpg", 32, 32));
    const auto other = fx.ep->handle(SetupRoute::RevertIcons, "{}", "");
    CHECK(other.status == 409);
    CHECK(IconsFx::reason(other) == "changed_on_device");
    CHECK(on_disk(fx.icons() + "/Flux.jpg"));
    // The revert is spent.
    CHECK(fx.ep->handle(SetupRoute::RevertIcons, "{}", "").status == 404);

    // Same name, same extension, other bytes: not the placed file either.
    std::filesystem::remove(fx.icons() + "/Flux.jpg");
    REQUIRE(fx.upload("flux", fx.png).status == 201);
    std::filesystem::remove(fx.icons() + "/flux.png");
    REQUIRE(helix::test::write_square_png(fx.icons() + "/flux.png", 40, 40));
    CHECK(IconsFx::reason(fx.ep->handle(SetupRoute::RevertIcons, "{}", "")) == "changed_on_device");
    CHECK(on_disk(fx.icons() + "/flux.png"));
}

TEST_CASE("web_setup icons: a download is named by the icon, never by the folder's file",
          "[web_setup][icons]") {
    IconsFx fx;
    fx.put("My \"Fav\" Icon.png", fx.png);
    const auto r = fx.ep->handle(SetupRoute::DownloadIcon, "", "name=my__fav__icon");
    REQUIRE(r.download);
    CHECK(r.filename == "my__fav__icon.png");
    CHECK(r.content_type == "image/png");

    // The server sends no filename it could not quote safely.
    CHECK(is_safe_attachment_name("my__fav__icon.png"));
    CHECK(is_safe_attachment_name("debug bundle.tar.gz"));
    CHECK_FALSE(is_safe_attachment_name("a\"b.png"));
    CHECK_FALSE(is_safe_attachment_name("a\r\nSet-Cookie: x.png"));
    CHECK_FALSE(is_safe_attachment_name("a\\b.png"));
    CHECK_FALSE(is_safe_attachment_name(""));

    // Only a regular file at that very path is served.
    REQUIRE(::symlink((fx.icons() + "/flux.png").c_str(), fx.dir.file("link.png").c_str()) == 0);
    CHECK_FALSE(FileDownload::open(fx.dir.file("link.png")));
    REQUIRE(::mkfifo(fx.dir.file("pipe.png").c_str(), 0600) == 0);
    CHECK_FALSE(FileDownload::open(fx.dir.file("pipe.png"))); // and the open does not block
    CHECK(FileDownload::open(fx.icons() + "/flux.png"));
}

TEST_CASE("web_setup icons: a conversion that cannot be written is out of space, not a bad file",
          "[web_setup][icons]") {
    IconsFx fx;
    helix::test::write_bytes(fx.dir.file("not_a_dir"), "x", 1);
    IconsEndpoint::Env env;
    env.icons_dir = fx.icons();
    env.cache_dir = fx.dir.file("not_a_dir"); // a file: nothing can be written under it
    env.free_bytes = [](const std::string&) { return uint64_t{1} << 40; };
    IconsEndpoint ep(std::move(env));
    SetupReply r = ep.handle(SetupRoute::UploadIcon, std::to_string(fx.png.size()), "name=bolt");
    REQUIRE(r.upload);
    REQUIRE(r.upload->write(fx.png.data(), fx.png.size()));
    const auto done = r.upload->finish();
    CHECK(done.status == 507);
    CHECK(IconsFx::reason(done) == "write_failed");
    CHECK_FALSE(on_disk(fx.icons() + "/bolt.png"));
}

TEST_CASE("web_setup icons: one list converts a few icons; the rest wait for the next",
          "[web_setup][icons]") {
    IconsFx fx;
    for (const char* n : {"a", "b", "c", "d", "e"}) {
        fx.put(std::string(n) + ".png", fx.png);
    }
    auto statuses = [&] {
        auto j =
            nlohmann::json::parse(fx.ep->handle(SetupRoute::GetIcons, "", "").body, nullptr, false);
        std::vector<std::string> out;
        for (auto& icon : j["icons"]) {
            out.push_back(icon["status"].get<std::string>());
        }
        return out;
    };
    // Six unconverted icons (a to e, flux): four converted, two left for later.
    CHECK(statuses() == std::vector<std::string>{"ok", "ok", "ok", "ok", "pending", "pending"});
    CHECK(statuses() == std::vector<std::string>{"ok", "ok", "ok", "ok", "ok", "ok"});
}

TEST_CASE("web_setup icons: the list names each file's state and the tiles showing it",
          "[web_setup][icons]") {
    IconsFx fx;
    fx.users = {"Voron: Macro Button"};
    fx.put("broken.png", "\x89PNG\r\n\x1a\n");
    REQUIRE(helix::test::write_color_png(fx.icons() + "/logo.png", 32, 32));
    const auto r = fx.ep->handle(SetupRoute::GetIcons, "", "");
    REQUIRE(r.status == 200);
    auto j = nlohmann::json::parse(r.body, nullptr, false);
    REQUIRE(j["icons"].size() == 3);
    CHECK(j["icons"][0]["name"] == "broken");
    CHECK(j["icons"][0]["status"] == "undecodable");
    CHECK_FALSE(j["icons"][0].contains("style"));
    CHECK(j["icons"][1]["name"] == "flux");
    CHECK(j["icons"][1]["status"] == "ok");
    CHECK(j["icons"][1]["style"] == "mono");
    CHECK(j["icons"][1]["used_by"] == nlohmann::json::array({"Voron: Macro Button"}));
    CHECK(j["icons"][2]["name"] == "logo");
    CHECK(j["icons"][2]["style"] == "color");
    CHECK(j["max_bytes"] == user_icons::kMaxSourceBytes);

    const auto dl = fx.ep->handle(SetupRoute::DownloadIcon, "", "name=flux");
    CHECK(dl.download);
    CHECK(dl.content_type == "image/png");
    CHECK(fx.ep->handle(SetupRoute::DownloadIcon, "", "name=../flux").status == 404);
}

TEST_CASE("web_setup icons: the tiles a layout shows an icon on", "[web_setup][icons]") {
    const auto layout = nlohmann::json::parse(R"({
      "home": {"pages": [
        {"id": "main", "widgets": [
          {"id": "favorite_macro", "config": {"macro": "PARK", "icon": "custom:flux"}},
          {"id": "favorite_macro:2", "config": {"icon": "play"}},
          {"id": "power_device", "config": {"icon": "custom:flux"}}]},
        {"id": "p2", "widgets": [{"id": "thermistor", "config": {"icon": "custom:fluxx"}}]}]},
      "controls": [{"id": "fan_stack", "config": {"icon": "custom:flux"}}]
    })");
    CHECK(widgets_showing(layout, "custom:flux") ==
          std::vector<std::string>{"fan_stack", "favorite_macro", "power_device"});
    CHECK(widgets_showing(layout, "custom:none").empty());
    CHECK(widgets_showing(nlohmann::json(), "custom:flux").empty());
}

namespace {

struct IconServerFx : IconsFx {
    std::shared_ptr<ScreenFrameStore> store = std::make_shared<ScreenFrameStore>();
    std::shared_ptr<PairingStore> pairing = std::make_shared<PairingStore>(
        "123456", std::vector<std::string>{"tok"}, PairingStore::Persist{});
    std::mutex mutex;
    std::unique_ptr<ScreenHttpServer> server;

    IconServerFx() {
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
        REQUIRE(server->start(cfg));
    }
    ~IconServerFx() {
        server->stop();
    }
    helix::test::RawHttpReply send(const std::string& method, const std::string& path,
                                   const std::string& body, bool touch = true, bool paired = true) {
        std::vector<std::pair<std::string, std::string>> h = {{"Content-Type", "application/json"}};
        if (touch) {
            h.push_back({"X-Helix-Touch", "1"});
        }
        if (paired) {
            h.push_back({kPairHeaderName, "tok"});
        }
        return raw_http(server->port(), method, path, h, body);
    }
};

} // namespace

TEST_CASE("web_setup http: an icon upload needs a paired, same-site browser",
          "[web_setup][icons][http][remote_screen]") {
    IconServerFx fx;
    CHECK(is_setup_upload_route(true, "/setup/api/upload/icon"));
    CHECK_FALSE(is_setup_upload_route(false, "/setup/api/upload/icon"));

    CHECK(fx.send("POST", "/setup/api/upload/icon?name=bolt", fx.png, true, false).status == 401);
    CHECK(fx.send("POST", "/setup/api/upload/icon?name=bolt", fx.png, false).status == 403);
    CHECK(fx.send("GET", "/setup/api/icons", "", true, false).status == 401);
    CHECK(fx.send("POST", "/setup/api/icons/delete", R"({"name":"flux"})", true, false).status ==
          401);
    CHECK(files_in(fx.icons()) == std::vector<std::string>{"flux.png"});

    // A picture over the 32 KB request cap streams through to the folder.
    REQUIRE(helix::test::write_square_bmp(fx.dir.file("big.bmp"), 200, 60));
    const std::string bmp = read_whole(fx.dir.file("big.bmp"));
    REQUIRE(bmp.size() > kMaxRequestBodyBytes);
    CHECK(fx.send("POST", "/setup/api/upload/icon?name=bolt", bmp).status == 201);
    CHECK(read_whole(fx.icons() + "/bolt.bmp") == bmp);
    CHECK(fx.send("POST", "/setup/api/upload/icon?name=../bolt", fx.png).status == 400);
    CHECK(files_in(fx.icons()) == std::vector<std::string>{"bolt.bmp", "flux.png"});
}

TEST_CASE("web_setup files: a file that shrinks mid-download fails the transfer",
          "[web_setup][files]") {
    ScopedTempDir dir("web_setup_shrink");
    const std::string path = dir.file("big.bin");
    const std::string bytes(200 * 1024, 'x');
    helix::test::write_bytes(path, bytes.data(), bytes.size());
    auto d = FileDownload::open(path);
    REQUIRE(d);
    std::string piece;
    REQUIRE(d->next(piece) == SetupDownload::Piece::More);
    std::filesystem::resize_file(path, piece.size() + 10);
    std::string rest;
    CHECK(d->next(rest) == SetupDownload::Piece::Failed);

    // A file that stays whole ends Done.
    auto whole = FileDownload::open(path);
    REQUIRE(whole);
    std::string all;
    SetupDownload::Piece p = SetupDownload::Piece::More;
    while (p == SetupDownload::Piece::More) {
        std::string next;
        p = whole->next(next);
        all += next;
    }
    CHECK(p == SetupDownload::Piece::Done);
    CHECK(all.size() == piece.size() + 10);
}
