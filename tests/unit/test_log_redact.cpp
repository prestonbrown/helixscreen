// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// helix::redact: tokens, address scopes and the text scrubbers. The failure that matters is a part
// of the input surviving into the output.

#include "../../include/core/log_redact.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::redact::mac;
using helix::redact::ssid;

namespace {

// Lowercase a copy so containment checks are case-insensitive — a redactor
// that merely changed case would otherwise pass.
std::string lower(std::string s) {
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool leaks(const std::string& token, const std::string& secret) {
    return lower(token).find(lower(secret)) != std::string::npos;
}

} // namespace

TEST_CASE("redact::ssid and redact::mac emit a fixed token that cannot carry the input",
          "[redact][privacy]") {
    // Always the prefix and six hex digits, whatever the input, so no name or address fits in it.
    // The names are invented: a real one committed here would be the disclosure this prevents.
    const std::string long_name(4096, 'x');
    struct Row {
        std::string (*redact)(std::string_view);
        const char* prefix;
        std::string input;
    };
    const Row rows[] = {
        {ssid, "net#", "Pretzel Logic Cafe"},
        {ssid, "net#", "Basement Lab 5G"},
        {ssid, "net#", "((o))"},
        {ssid, "net#", "DIRECT-xy-ExamplePrn-1A2B"},
        {ssid, "net#", "\xf0\x9f\x8f\xa0 Casa"}, // SSIDs are bytes, not UTF-8
        {ssid, "net#", long_name},
        {mac, "mac#", "a4:83:e7:1f:2b:9c"},
        {mac, "mac#", "A4-83-E7-1F-2B-9C"},
        {mac, "mac#", "ff:ff:ff:ff:ff:ff"},
    };
    for (const auto& row : rows) {
        const std::string token = row.redact(row.input);
        INFO("input=" << row.input << " token=" << token);
        CHECK(token.size() == 10);
        CHECK(token.rfind(row.prefix, 0) == 0);
        CHECK(token.find_first_not_of("0123456789abcdef", 4) == std::string::npos);
        // Same input, same token, so "X failed, then X succeeded" stays readable.
        CHECK(row.redact(row.input) == token);
    }

    const std::set<std::string> four{ssid("Pretzel Logic Cafe"), ssid("Basement Lab 5G"),
                                     ssid("tin can and string"), ssid("((o))")};
    CHECK(four.size() == 4);
    CHECK(ssid("aa:bb:cc:dd:ee:ff") != mac("aa:bb:cc:dd:ee:ff"));
    CHECK(ssid("") == "net#<none>");
    CHECK(mac("") == "mac#<none>");
}

TEST_CASE("redact::tokens change when the salt changes", "[redact][privacy]") {
    // Per-boot salting is what stops tokens being correlated across sessions or
    // matched against a precomputed table. ssid(), mac() and ip() go through
    // one digest with the boot salt; ip_with_salt() is the one way to hand that
    // digest a salt of a test's own choosing.
    using helix::redact::ip_with_salt;

    const std::string a = ip_with_salt("203.0.113.5", 0x1111111111111111ULL);
    const std::string b = ip_with_salt("203.0.113.5", 0x2222222222222222ULL);
    REQUIRE(a != b);

    // Same salt, same token: the salt is the only varying input, so the hash
    // itself is deterministic.
    REQUIRE(ip_with_salt("203.0.113.5", 0x1111111111111111ULL) == a);
}

using helix::redact::ip_scope;
using helix::redact::ips_in_text;
using helix::redact::IpScope;

TEST_CASE("redact::ip_scope tells a local address from a routable one and from no address",
          "[redact][privacy][1352]") {
    // Routable rows use the RFC5737 and RFC3849 documentation ranges.
    struct Row {
        IpScope want;
        std::vector<const char*> texts;
    };
    const Row rows[] = {
        {IpScope::Local,
         {"192.168.1.100", "192.168.0.1", "10.0.0.5", "10.255.255.254", "172.16.0.1",
          "172.31.255.254", "127.0.0.1", "127.0.0.53", "169.254.10.20", "100.64.0.1",
          "100.127.255.255", "0.0.0.0", "224.0.0.251", "255.255.255.255"}},
        {IpScope::Local,
         {"::1", "::", "fe80::1", "fe80::dead:beef:1:2", "FE80::1", "febf::1", // top of fe80::/10
          "fc00::1", "fd12:3456:789a::1", "fdff:ffff::1",                      // top of fc00::/7
          "ff02::fb", "::ffff:192.168.1.100"}},
        // Including just outside each private block.
        {IpScope::Global,
         {"203.0.113.5", "198.51.100.7", "192.0.2.1", "172.15.0.1", "172.32.0.1", "192.169.0.1",
          "100.63.0.1", "100.128.0.1", "9.255.255.255", "11.0.0.1", "126.0.0.1", "128.0.0.1"}},
        {IpScope::Global,
         {"2001:db8::1", "2001:db8:85a3::8a2e:370:7334", "2001:0db8:0000:0000:0000:0000:0000:0001",
          "fbff::1", "fe00::1", "fec0::1", "::ffff:203.0.113.5"}},
        {IpScope::NotAnIp,
         {"", "hello world", "1.2.3", "1.2.3.4.5", "256.1.1.1",
          "192.168.001.1",            // leading zeros
          "0.99.115", "2026.08.25.1", // a version, a date
          "aa:bb:cc:dd:ee:ff",        // a MAC
          "12:34:56.789",             // a log timestamp
          "1:2:3:4:5:6:7:8:9", "2001:db8::1::2", "gggg::1"}},
    };
    for (const auto& row : rows) {
        for (const char* text : row.texts) {
            INFO(text);
            CHECK(ip_scope(text) == row.want);
        }
    }
}

TEST_CASE("redact::ip leaves private addresses alone and tokenises routable ones",
          "[redact][privacy][1352]") {
    REQUIRE(helix::redact::ip("192.168.1.100") == "192.168.1.100");
    REQUIRE(helix::redact::ip("fe80::1") == "fe80::1");
    REQUIRE(helix::redact::ip("not an address") == "not an address");

    const std::string v4 = helix::redact::ip("203.0.113.5");
    INFO("v4=" << v4);
    REQUIRE_FALSE(leaks(v4, "203.0.113.5"));
    REQUIRE(v4.rfind("ip#", 0) == 0);

    const std::string v6 = helix::redact::ip("2001:db8:85a3::8a2e:370:7334");
    INFO("v6=" << v6);
    REQUIRE_FALSE(leaks(v6, "2001:db8:85a3::8a2e:370:7334"));
    REQUIRE_FALSE(leaks(v6, "8a2e:370:7334"));
    REQUIRE(v6.rfind("ip#", 0) == 0);
}

TEST_CASE("redact::ips_in_text leaves local addresses and dotted lookalikes as they are",
          "[redact][privacy][1352]") {
    // A false positive on a version string silently destroys a bundle's version data.
    const char* unchanged[] = {
        "[WS] connecting to 192.168.1.50:7125",
        "trusted_clients = 192.168.1.0/24, 10.0.0.0/8",
        "bound 127.0.0.1:7125",
        "iface wlan0 addr fe80::1%wlan0 scope link",
        "ula fd12:3456:789a::1 up",
        "avahi joined ff02::fb",
        "no lease, fell back to 169.254.10.20",
        "HelixScreen 0.99.115 (LVGL 9.5.0)",
        "klipper v0.12.0-266-g7ed3e3e5",
        "firmware v1.2.3.4 loaded",
        "sequence 1.2.3.4.5 rejected",
        "snapshot 2026.08.25.1",
        "moonraker 0.9.3 on port 7125",
        "took 3.14159 seconds",
        "[10:04:30.373] [debug] nothing sensitive here",
    };
    for (const char* line : unchanged) {
        INFO(line);
        CHECK(ips_in_text(line) == line);
    }
}

TEST_CASE("redact::ips_in_text replaces routable addresses and keeps what surrounds them",
          "[redact][privacy][1352]") {
    const std::string v4 = ips_in_text("GET http://203.0.113.5:7125/printer/info failed");
    INFO("v4=" << v4);
    REQUIRE_FALSE(leaks(v4, "203.0.113.5"));
    REQUIRE(v4.find("ip#") != std::string::npos);
    REQUIRE(v4.find(":7125/printer/info failed") != std::string::npos);
    REQUIRE(v4.find("GET http://") == 0);

    // A sentence-final period is punctuation, not a fifth octet.
    const std::string dot = ips_in_text("reached 198.51.100.7.");
    INFO("dot=" << dot);
    REQUIRE_FALSE(leaks(dot, "198.51.100.7"));
    REQUIRE(dot.back() == '.');

    const std::string v6 = ips_in_text("wlan0 inet6 2001:db8:85a3::8a2e:370:7334/64 scope global");
    INFO("v6=" << v6);
    REQUIRE_FALSE(leaks(v6, "2001:db8:85a3::8a2e:370:7334"));
    REQUIRE(v6.find("ip#") != std::string::npos);
    REQUIRE(v6.find("/64 scope global") != std::string::npos);

    // A line carrying both: the private one survives, the routable one does not.
    const std::string both = ips_in_text("lan 192.168.1.50 wan 203.0.113.5");
    INFO("both=" << both);
    REQUIRE(both.find("192.168.1.50") != std::string::npos);
    REQUIRE_FALSE(leaks(both, "203.0.113.5"));
}

// telemetry_text: free text bound for anonymous telemetry (#1813)

using helix::redact::telemetry_text;

TEST_CASE("redact::telemetry_text removes paths, addresses, hosts and user names",
          "[redact][telemetry_text]") {
    SECTION("absolute and home-relative paths") {
        const std::string out = telemetry_text(
            "[ERROR] Cannot write /home/alice/printer_data/config/helixscreen.env", {}, 200);
        INFO(out);
        CHECK_FALSE(leaks(out, "alice"));
        CHECK_FALSE(leaks(out, "printer_data"));
        CHECK(out == "[ERROR] Cannot write <path>");

        CHECK(telemetry_text("missing ~/helixscreen/bin", {}, 200) == "missing <path>");
        CHECK(telemetry_text("dir=/usr/data/helixscreen: not writable", {}, 200) ==
              "dir=<path>: not writable");
        CHECK(telemetry_text("rm '/opt/helixscreen.old' failed (exit 1):", {}, 200) ==
              "rm '<path>' failed (exit 1):");
    }

    SECTION("IP literals of every scope") {
        const std::string out =
            telemetry_text("connect 192.168.1.50:7125 then 203.0.113.5 and fe80::1", {}, 200);
        INFO(out);
        CHECK_FALSE(leaks(out, "192.168.1.50"));
        CHECK_FALSE(leaks(out, "203.0.113.5"));
        CHECK_FALSE(leaks(out, "fe80::1"));
        CHECK(out == "connect <ip> then <ip> and <ip>");
    }

    SECTION("host names, URLs and user@host") {
        const std::string out = telemetry_text(
            "fetch https://mirror.example.net/a?token=x from printer.local as pi@k1max.lan", {},
            200);
        INFO(out);
        CHECK_FALSE(leaks(out, "mirror.example.net"));
        CHECK_FALSE(leaks(out, "token"));
        CHECK_FALSE(leaks(out, "printer.local"));
        CHECK_FALSE(leaks(out, "k1max"));
        CHECK(out == "fetch <url> from <host> as <user@host>");
    }

    SECTION("the device's own names, wherever they stand") {
        const std::string out = telemetry_text("user prestonb on K1C-7F3A, owner=prestonb",
                                               {"prestonb", "K1C-7F3A"}, 200);
        INFO(out);
        CHECK_FALSE(leaks(out, "prestonb"));
        CHECK_FALSE(leaks(out, "K1C-7F3A"));
        CHECK(out == "user <id> on <id>, owner=<id>");
        // A name is replaced as a word, never inside a longer one.
        CHECK(telemetry_text("pipeline ok", {"pipe"}, 200) == "pipeline ok");
    }

    SECTION("identifiers match in any case") {
        CHECK(telemetry_text("on MyPrinter and myprinter", {"myprinter"}, 200) ==
              "on <id> and <id>");
    }

    SECTION("short, generic and all-digit identifiers are ignored") {
        CHECK(telemetry_text("pi user root printer klipper admin",
                             {"pi", "user", "root", "printer", "klipper", "admin", "abc"},
                             200) == "pi user root printer klipper admin");
        // An all-digit identifier never splits an address.
        CHECK(telemetry_text("at 10.1680.1.5 and 10.0.168.1", {"1680", "168"}, 200) ==
              "at 10.1680.1.5 and <ip>");
    }

    SECTION("host:port and ip:port drop everything after the address") {
        CHECK(telemetry_text("reach printer.local:7125 failed", {}, 200) == "reach <host> failed");
        const std::string out =
            telemetry_text("GET 192.168.1.50:7125/printer/info?api_key=abc123 401", {}, 200);
        INFO(out);
        CHECK_FALSE(leaks(out, "abc123"));
        CHECK(out == "GET <ip> 401");
    }

    SECTION("scheme-less URLs") {
        const std::string out = telemetry_text("from github.com/foo/bar?token=abc", {}, 200);
        INFO(out);
        CHECK_FALSE(leaks(out, "abc"));
        CHECK(out == "from <path>");
    }

    SECTION("paths after any punctuation") {
        for (const char* shape :
             {"a,/home/alice/x", "->/home/alice/x", "-o/home/alice/x", "~alice/x"}) {
            const std::string out = telemetry_text(std::string("see ") + shape, {}, 200);
            INFO(shape << " -> " << out);
            CHECK_FALSE(leaks(out, "alice"));
            CHECK(out == "see <path>");
        }
        CHECK(telemetry_text("see </home/alice/x>", {}, 200) == "see <<path>>");
    }

    SECTION("credential values") {
        for (const char* shape : {"pass=hunter2", "password=hunter2", "token=hunter2",
                                  "api_key=hunter2", "secret:hunter2", "auth=hunter2",
                                  "Authorization: Bearer hunter2", "PASSWORD= hunter2"}) {
            const std::string out = telemetry_text(shape, {}, 200);
            INFO(shape << " -> " << out);
            CHECK_FALSE(leaks(out, "hunter2"));
            CHECK(out.find("<redacted>") != std::string::npos);
        }
    }

    SECTION("MAC addresses") {
        const std::string out =
            telemetry_text("wlan0 aa:bb:cc:dd:ee:0f and AA-BB-CC-DD-EE-0F", {}, 200);
        INFO(out);
        CHECK(out == "wlan0 <mac> and <mac>");
    }

    SECTION("diagnostic words survive") {
        CHECK(telemetry_text("install.sh failed (exit 1): settings.json missing", {}, 200) ==
              "install.sh failed (exit 1): settings.json missing");
        CHECK(telemetry_text("[2/6] Downloaded ... FAILED (interrupted)", {}, 200) ==
              "[2/6] Downloaded ... FAILED (interrupted)");
        CHECK(telemetry_text("need 120MB, have 80MB on v1.0.3", {}, 200) ==
              "need 120MB, have 80MB on v1.0.3");
    }
}

TEST_CASE("redact::telemetry_text caps the length without splitting a character",
          "[redact][telemetry_text]") {
    CHECK(telemetry_text("abcdefghij", {}, 4) == "abcd");
    // "é" is two bytes; a cut through it backs off to the character before.
    CHECK(telemetry_text("abc\xC3\xA9xyz", {}, 4) == "abc");
    // A placeholder is never left half-written.
    CHECK(telemetry_text("bad /etc/x", {}, 7) == "bad ");
    // A literal '<' that begins no placeholder is text, not a cut point.
    CHECK(telemetry_text("need <100MB free", {}, 9) == "need <100");
    CHECK(telemetry_text("", {}, 10).empty());
}

TEST_CASE("redact::names_in_text scrubs the network name and keeps the error readable",
          "[redact][privacy][wifi]") {
    struct Row {
        const char* line;
        const char* name; // no part of it may survive
        const char* kept; // the error around it stays readable
    };
    const Row rows[] = {
        {"CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"My Home WiFi\" auth_failures=1 "
         "reason=WRONG_KEY",
         "Home", "\" auth_failures=1 reason=WRONG_KEY"},
        // nmcli quotes the name in single quotes.
        {"Error: No network with SSID 'Home Net' found.", "Home Net", "' found."},
        // wpa_supplicant escapes a quote inside the name.
        {"ssid=\"Bob\\\"s Net\" reason=WRONG_KEY", "s Net", "\" reason=WRONG_KEY"},
        {"assoc failed ssid=Neighbor5G, bssid=aa:bb:cc:dd:ee:ff", "Neighbor5G",
         ", bssid=aa:bb:cc:dd:ee:ff"},
        {"ssid=\"A b\" then ssid=\"C d\"", "C d", "\" then ssid=\""},
        {"ssid=\"unterminated", "unterminated", "ssid=\""},
        // wpa_supplicant's SET_NETWORK command names it after a space.
        {"Command failed: SET_NETWORK 0 ssid \"Home Net\" (error code: -2)", "Home Net",
         "\" (error code: -2)"},
    };
    for (const Row& r : rows) {
        const std::string out = helix::redact::names_in_text(r.line);
        CAPTURE(r.line, out);
        CHECK(out.find(r.name) == std::string::npos);
        CHECK(out.find(r.kept) != std::string::npos);
    }
    // Same network, same token as ssid().
    CHECK(helix::redact::names_in_text("ssid=\"My Home WiFi\"") ==
          "ssid=\"" + helix::redact::ssid("My Home WiFi") + "\"");
    for (const char* untouched : {"scan_ssid=1 key_mgmt=WPA-PSK", "no network name here", ""}) {
        CHECK(helix::redact::names_in_text(untouched) == untouched);
    }
}

// The known-name form feeds toasts the user reads, so it replaces the name only
// where it stands alone and leaves the words around it whole.
TEST_CASE("redact::names_in_text with a known name replaces it only where it stands alone",
          "[redact][privacy][wifi]") {
    using helix::redact::names_in_text;
    using helix::redact::ssid;
    const std::string auth = "Incorrect password or network authentication failed";

    SECTION("a one-letter name") {
        CHECK(names_in_text(auth, "a") == auth);
        CHECK(names_in_text("Network 'a' is not in range", "a") ==
              "Network '" + ssid("a") + "' is not in range");
    }
    SECTION("a name that is also part of a word") {
        CHECK(names_in_text(auth, "on") == auth);
        CHECK(names_in_text("Network not found: on", "on") == "Network not found: " + ssid("on"));
    }
    SECTION("a name with spaces") {
        CHECK(names_in_text("Network 'Home Net' is not in range", "Home Net") ==
              "Network '" + ssid("Home Net") + "' is not in range");
        CHECK(names_in_text("Home Network down", "Home Net") == "Home Network down");
    }
    SECTION("a name equal to a word in the message is caught at its boundaries") {
        const std::string out = names_in_text("Network 'Network' is not in range", "Network");
        CHECK(out.find("Network") == std::string::npos);
        CHECK(out.find("is not in range") != std::string::npos);
    }
    SECTION("a token the shape pass wrote is not scanned again") {
        const std::string shaped = names_in_text("ssid=\"net\" failed");
        CHECK(names_in_text("ssid=\"net\" failed", "net") == shaped);
    }
}
