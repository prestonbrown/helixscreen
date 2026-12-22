// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/log_capture.h"
#include "core/data_root_resolver.h"
#include "wifi_saved_config.h"

#include <algorithm>
#include <fstream>
#include <string>
#include <sys/stat.h>

#include "../catch_amalgamated.hpp"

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

using helix::ConfigDirGuard;
using helix::wifi::store::SavedNetwork;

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

TEST_CASE("load() on an unreadable store returns empty, and saving again works",
          "[network][wifi][savedconfig][store]") {
    ConfigDirGuard guard("store_corrupt");

    for (const char* contents : {"{ this is not valid json [[[", R"({"ssid": "NotAnArray"})"}) {
        CAPTURE(contents);
        std::ofstream(helix::wifi::store::store_path()) << contents;
        CHECK(helix::wifi::store::load().empty());
        CHECK(helix::wifi::store::save({"NetA", "pskA"}));
        const auto nets = helix::wifi::store::load();
        REQUIRE(nets.size() == 1);
        CHECK(nets[0].ssid == "NetA");
    }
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
