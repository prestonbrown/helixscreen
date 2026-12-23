// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "wifi_backend_mock.h"
#include "wifi_backend_wpa_supplicant.h"
#include "wifi_saved_config.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <fstream>
#include <future>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using helix::ConfigDirGuard;
using helix::wifi::detail::is_volatile_path;
using helix::wifi::store::SavedNetwork;

namespace {

constexpr const char* kConfigBody = "ctrl_interface=/var/run/wpa_supplicant\n"
                                    "update_config=1\n"
                                    "\n"
                                    "network={\n"
                                    "\tssid=\"TestNet\"\n"
                                    "\tpsk=\"testpass\"\n"
                                    "}\n";

/// Only the pure virtuals, with the protected event dispatch exposed.
class DispatchingStubBackend : public WifiBackend {
  public:
    using WifiBackend::dispatch_event;

    WiFiError start() override {
        return WiFiErrorHelper::success();
    }
    void stop() override {}
    bool is_running() const override {
        return true;
    }
    WiFiError trigger_scan() override {
        return WiFiErrorHelper::success();
    }
    WiFiError get_scan_results(std::vector<WiFiNetwork>&) override {
        return WiFiErrorHelper::success();
    }
    WiFiError connect_network(const std::string&, const std::string&, bool) override {
        return WiFiErrorHelper::success();
    }
    WiFiError disconnect_network() override {
        return WiFiErrorHelper::success();
    }
    ConnectionStatus get_status() override {
        return {};
    }
    bool supports_5ghz() const override {
        return false;
    }
};

} // namespace

/**
 * A HelixScreen-owned credential store, independent of wpa_supplicant's own
 * config file.
 *
 * A real Adventurer 5M logged a SAVE_CONFIG that replied "OK" and still never
 * reached wpa_supplicant's config file — with no symlink in sight for
 * mirror_to_persistent() to copy onto. We cannot tell, without the device in
 * hand, whether the wrong daemon's config was verified or the write landed
 * somewhere non-persistent. This store sidesteps the question: every
 * successful connect is recorded here too, so a startup reconciliation pass
 * can restore it into wpa_supplicant regardless of what happened to the
 * vendor's own file.
 *
 * Also covered: the 0600 file mode, and that no password reaches the log.
 */

TEST_CASE("The store saves, replaces by SSID and forgets networks",
          "[network][wifi][savedconfig][store]") {
    ConfigDirGuard guard("store_roundtrip");

    CHECK(helix::wifi::store::load().empty()); // no file yet

    REQUIRE(helix::wifi::store::save({"MyHomeNet", "oldpassword"}));
    REQUIRE(helix::wifi::store::save({"MyHomeNet", "newpassword"}));
    REQUIRE(helix::wifi::store::save({"OtherNet", "otherpass"}));

    auto nets = helix::wifi::store::load();
    REQUIRE(nets.size() == 2);
    for (const auto& n : nets) {
        CHECK(n.psk == (n.ssid == "MyHomeNet" ? "newpassword" : "otherpass"));
    }

    REQUIRE(helix::wifi::store::remove("MyHomeNet"));
    nets = helix::wifi::store::load();
    REQUIRE(nets.size() == 1);
    CHECK(nets[0].ssid == "OtherNet");

    // Removing an SSID that was never there is not an error.
    CHECK(helix::wifi::store::remove("NeverSaved"));
    CHECK(helix::wifi::store::load().size() == 1);
}

TEST_CASE("The store file mode is exactly 0600", "[network][wifi][savedconfig][store]") {
    ConfigDirGuard guard("store_mode");

    REQUIRE(helix::wifi::store::save({"NetA", "pskA"}));

    const std::string path = helix::wifi::store::store_path();
    struct stat st {};
    REQUIRE(::stat(path.c_str(), &st) == 0);

    // Assert the ACTUAL mode bits, not just that save() ran. 0600 = rw for
    // the owner, nothing for group or other — this file holds every PSK on
    // the device.
    CHECK((st.st_mode & 07777) == 0600);
}

// SSIDs are arbitrary octets. Quotes and backslashes are refused by the wpa_supplicant wire
// protocol, not by the store; invalid UTF-8 must neither throw (which would hang the connect
// UI) nor be rewritten, or every reconnect appends another cleartext-PSK record (#1229).
TEST_CASE("Odd SSIDs and passwords are stored byte for byte, once each",
          "[network][wifi][savedconfig][store][1229]") {
    struct Row {
        const char* name;
        std::string ssid;
        std::string psk;
    };
    const Row rows[] = {
        {"quotes", R"(Joe's "Cafe" WiFi)", R"(p"a\s\sw"ord)"},
        {"backslashes", R"(back\slash\net)", "plainpass"},
        {"non-ASCII UTF-8", "Caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac WiFi", "plainpass"},
        {"invalid UTF-8", std::string("Router") + "\xff" + "\xc0" + "Net", "otherpass"},
    };
    ConfigDirGuard guard("store_odd_bytes");

    size_t stored = 0;
    for (const auto& row : rows) {
        INFO(row.name);
        REQUIRE(helix::wifi::store::save({row.ssid, "first"}));
        REQUIRE(helix::wifi::store::save({row.ssid, row.psk}));
        ++stored;
        const auto nets = helix::wifi::store::load();
        REQUIRE(nets.size() == stored); // replaced, not appended, and the others intact
        CHECK(std::any_of(nets.begin(), nets.end(), [&](const SavedNetwork& n) {
            return n.ssid == row.ssid && n.psk == row.psk;
        }));
    }
}

TEST_CASE("A file truncated mid-PSK does not leak the PSK into the log",
          "[network][wifi][savedconfig][store]") {
    // nlohmann's parse_error::what() embeds a "last read: '<token>'" fragment
    // — the raw text the lexer had buffered when it hit end of input. If the
    // on-disk store is ever truncated or corrupted partway through a "psk"
    // string value (the exact failure class this feature exists to work
    // around: the reporting device's own vendor atomic-write already proved
    // unreliable), that fragment IS a chunk of a real cleartext password.
    // parse_store()'s catch block must never pass e.what() to spdlog.
    ConfigDirGuard guard("store_truncated_psk");

    const std::string secret_psk = "TotallySecretPassphrase987654XYZ";
    const std::string path = helix::wifi::store::store_path();
    {
        std::ofstream out(path, std::ios::binary);
        // Well-formed up to and including the opening quote of the psk
        // value, then cut off mid-string — no closing quote, no closing
        // braces or brackets. The lexer is scanning the psk string literal
        // itself at the moment it hits EOF.
        out << "[\n  {\n    \"ssid\": \"TestNet\",\n    \"psk\": \"" << secret_psk;
    }

    helix::TextLogCapture log;
    const auto nets = helix::wifi::store::load();
    CHECK(nets.empty()); // corrupt file still degrades to "no networks", not a throw

    INFO("Captured log: " << log.get_captured());
    CHECK_FALSE(log.contains(secret_psk));
    // Guard against a partial-token leak too, not just the full string — the
    // lexer's buffered fragment need not be the whole value to still be
    // dangerous.
    CHECK_FALSE(log.contains(secret_psk.substr(secret_psk.size() - 10)));
}

/**
 * Keeping wpa_supplicant's saved config off volatile storage.
 *
 * wpa_supplicant writes its config atomically — temp file plus rename() — and
 * that rename replaces a persistence SYMLINK with a regular file. On a firmware
 * that points `-c` at /var/run and symlinks it to persistent storage, the first
 * SAVE_CONFIG destroys the link and every credential afterwards is written to
 * RAM, then lost at power-off.
 *
 * Device-verified on a Snapmaker U1 (2026-07-29): restored the symlink, ran one
 * save_config, and it came back a 166-byte regular file on tmpfs while the
 * persistent file still had zero network blocks. Seeding the persistent file by
 * hand and rebooting — with the vendor's own restore path disabled — brought
 * WiFi up, proving boot reads that file.
 *
 * These tests pin the two halves that make the repair safe:
 *   - we only mirror when there is genuinely somewhere durable to mirror TO
 *   - a healthy platform (persistent config, no symlink) is left completely alone
 */

TEST_CASE("Volatile filesystems are recognised", "[network][wifi][savedconfig]") {
    SECTION("/dev/shm is tmpfs") {
        // Present on every Linux CI box and on the printers.
        struct stat st {};
        if (::stat("/dev/shm", &st) == 0) {
            CHECK(is_volatile_path("/dev/shm"));
        }
    }

    SECTION("an ordinary on-disk path is not volatile") {
        // The repo itself lives on real storage.
        CHECK_FALSE(is_volatile_path("."));
    }

    SECTION("a nonexistent path is treated as persistent") {
        // statfs fails; assuming persistent means we do nothing, which is the
        // safe direction — we never rewrite a file we failed to understand.
        CHECK_FALSE(is_volatile_path("/nonexistent/helix/path/xyz"));
    }
}

TEST_CASE("A symlink to persistent storage is remembered and mirrored",
          "[network][wifi][savedconfig][regression]") {
    // The U1 shape: a config path that is a symlink onto durable storage, which
    // wpa_supplicant's rename() later replaces with a regular file.
    helix::test::ScopedTempDir dir("helix_durable_wpa", helix::test::kDurableTempRoot);
    const std::string durable = dir.file("durable.conf");
    const std::string link = dir.file("link.conf");

    std::ofstream(durable) << "ctrl_interface=/var/run/wpa_supplicant\nupdate_config=1\n";
    REQUIRE(::symlink(durable.c_str(), link.c_str()) == 0);
    REQUIRE(::chmod(durable.c_str(), 0644) == 0);

    helix::wifi::remember_persistent_target(link);
    // The target is stored as a realpath(), which also resolves symlinked prefixes.
    char resolved[PATH_MAX];
    REQUIRE(::realpath(durable.c_str(), resolved) != nullptr);
    CHECK(helix::wifi::persistent_target() == std::string(resolved));

    // wpa_supplicant replaces the symlink with a real file holding the new credentials.
    ::unlink(link.c_str());
    std::ofstream(link) << kConfigBody;
    REQUIRE(helix::wifi::mirror_to_persistent(link));

    const std::string mirrored = helix::text_io::read_file(durable).value_or("");
    CHECK(mirrored.find("ssid=\"TestNet\"") != std::string::npos);
    CHECK(mirrored.find("psk=\"testpass\"") != std::string::npos);
    // Tightening the mode could lock a vendor UI out of its own config.
    struct stat st {};
    REQUIRE(::stat(durable.c_str(), &st) == 0);
    CHECK((st.st_mode & 07777) == 0644);
    CHECK(::stat((durable + ".helix.tmp").c_str(), &st) != 0);
}

TEST_CASE("An empty saved config is not mirrored over a good one",
          "[network][wifi][savedconfig][regression]") {
    // Copying an empty file onto the durable target would erase the user's
    // saved network — worse than doing nothing.
    helix::test::ScopedTempDir dir("helix_durable_guard", helix::test::kDurableTempRoot);
    const std::string durable = dir.file("durable.conf");
    const std::string link = dir.file("link.conf");

    {
        std::ofstream out(durable);
        out << kConfigBody;
    }
    REQUIRE(::symlink(durable.c_str(), link.c_str()) == 0);
    helix::wifi::remember_persistent_target(link);

    ::unlink(link.c_str());
    { std::ofstream out(link); } // empty

    CHECK_FALSE(helix::wifi::mirror_to_persistent(link));
    CHECK(helix::text_io::read_file(durable).value_or("").find("ssid=\"TestNet\"") !=
          std::string::npos);
}

TEST_CASE("WifiBackend event handlers run outside the registry lock", "[wifi][events]") {
    DispatchingStubBackend backend;
    int late_calls = 0;
    backend.register_event_callback("SCAN_COMPLETE", [&](const std::string&) {
        // Re-entering the registry from a handler deadlocks if dispatch holds its lock.
        backend.register_event_callback("CONNECTED", [&](const std::string&) { late_calls++; });
    });

    // Detached so a deadlock fails the test instead of hanging it.
    std::promise<void> finished;
    auto done = finished.get_future();
    std::thread([&backend, p = std::move(finished)]() mutable {
        backend.dispatch_event("SCAN_COMPLETE");
        p.set_value();
    }).detach();
    REQUIRE(done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    backend.dispatch_event("CONNECTED");
    CHECK(late_calls == 1);

    // The first handler registered for an event keeps it.
    int second = 0;
    backend.register_event_callback("CONNECTED", [&](const std::string&) { second++; });
    backend.dispatch_event("CONNECTED");
    CHECK(late_calls == 2);
    CHECK(second == 0);
}

TEST_CASE("forget_network removes the SSID from HelixScreen's own credential store",
          "[wifi][forget][store]") {
    // reconcile_saved_networks() re-adds anything left in the store at every backend init,
    // so the store file itself must lose the entry.
    ConfigDirGuard guard("forget_store");

    REQUIRE(helix::wifi::store::save({"StoredOnlyNet", "somepassword"}));
    REQUIRE(helix::wifi::store::load().size() == 1);

    WifiBackendMock backend;
    REQUIRE(backend.start().success());

    // Never connected through this backend instance — the store is the ONLY
    // place this credential exists, exactly the Adventurer 5M scenario
    // wifi_saved_config.h documents (SAVE_CONFIG replied OK but never wrote
    // the vendor config).
    WiFiError result = backend.forget_network("StoredOnlyNet");
    CHECK(result.success());

    auto remaining = helix::wifi::store::load();
    CHECK(remaining.empty());
}
