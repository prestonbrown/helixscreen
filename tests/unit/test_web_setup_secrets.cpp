// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_secrets.cpp
 * @brief No secret the device keeps reaches a browser through Web Setup's bundle or log
 *        downloads, even a paired one.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/raw_http_client.h"
#include "../test_helpers/scoped_env.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/update_queue.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "web_setup_files.h"

#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <zlib.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using helix::test::raw_http;
using helix::test::raw_http_dechunk;
using helix::test::ScopedTempDir;

namespace {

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
