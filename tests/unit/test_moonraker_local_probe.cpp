// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_local_probe.cpp
 * @brief Local /proc evidence about Moonraker, for when Moonraker cannot answer.
 *
 * When the WebSocket to 127.0.0.1:7125 is refused instantly, every
 * Moonraker-derived section of a debug bundle (fetched THROUGH Moonraker) carries
 * `{"error": "No response from ..."}`, and the bundle cannot distinguish:
 *
 *   - nothing listening on 7125 at all (service never started, or exited), from
 *   - Moonraker listening on the LAN address only, so a loopback dial is refused
 *     while the printer is perfectly reachable over the network.
 *
 * Those need completely different fixes. These parsers let a bundle tell them
 * apart.
 */

#include "system/moonraker_local_probe.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::diag::candidate_log_paths;
using helix::diag::parse_listeners_for_port;
using helix::diag::split_host_port;

namespace {

constexpr const char* HEADER =
    "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout "
    "inode\n";

// 7125 == 0x1BD5. The address column is the host-order read of a __be32, so
// these little-endian-shaped fixtures are what an x86 (or LE MIPS) kernel emits.
std::string tcp4(const std::string& local_hex_addr, const std::string& port_hex,
                 const std::string& state) {
    return std::string(HEADER) + "   0: " + local_hex_addr + ":" + port_hex + " 00000000:0000 " +
           state + " 00000000:00000000 00:00000000 00000000     0        0 1234 1 x\n";
}

} // namespace

// The bind address is the answer: a Moonraker on the LAN address only refuses a
// loopback dial exactly as one that is not running does, and needs other advice.
TEST_CASE("parse_listeners_for_port reports what listens on the port and where", "[bundle][ad5x]") {
    auto tcp6 = [](const std::string& local_hex_addr) {
        return std::string(HEADER) + "   0: " + local_hex_addr +
               ":1BD5 00000000000000000000000000000000:0000 0A 00000000:00000000 "
               "00:00000000 00000000     0        0 1 1 x\n";
    };
    const struct {
        const char* name;
        std::string table;
        bool v6;
        const char* found; // nullptr: nothing listens
    } rows[] = {
        {"loopback", tcp4("0100007F", "1BD5", "0A"), false, "127.0.0.1:7125"},
        {"one LAN address", tcp4("6E02A8C0", "1BD5", "0A"), false, "192.168.2.110:7125"},
        {"all interfaces", tcp4("00000000", "1BD5", "0A"), false, "0.0.0.0:7125"},
        {"ESTABLISHED", tcp4("0100007F", "1BD5", "01"), false, nullptr},
        {"TIME_WAIT", tcp4("0100007F", "1BD5", "06"), false, nullptr},
        {"another port", tcp4("0100007F", "1F90", "0A"), false, nullptr},
        {"header only", HEADER, false, nullptr},
        {"empty file", "", false, nullptr},
        {"garbage", "garbage\n", false, nullptr},
        {"tcp6 wildcard", tcp6("00000000000000000000000000000000"), true, "[::]:7125"},
        {"tcp6 loopback", tcp6("00000000000000000000000001000000"), true, "[::1]:7125"},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto found = parse_listeners_for_port(r.table, 7125, r.v6);
        if (r.found) {
            REQUIRE(found.size() == 1);
            CHECK(found[0] == r.found);
        } else {
            CHECK(found.empty());
        }
    }
}

TEST_CASE("split_host_port reads the endpoint off a base URL", "[bundle][ad5x]") {
    const struct {
        const char* url;
        uint16_t fallback;
        const char* host; // nullptr: the split fails
        uint16_t port;
    } rows[] = {
        {"http://127.0.0.1:7125", 0, "127.0.0.1", 7125},
        // A URL with a scheme and no port takes the scheme's port, not the fallback
        {"http://printer.local", 7125, "printer.local", 80},
        {"http://192.168.1.5:7125/server/info", 0, "192.168.1.5", 7125},
        {"http://[::1]:7125", 0, "::1", 7125},
        {"fd00::1", 7125, "fd00::1", 7125},
        {"10.0.0.5:7125", 0, "10.0.0.5", 7125},
        {"", 0, nullptr, 0},
        {"http://", 0, nullptr, 0},
    };
    for (const auto& r : rows) {
        CAPTURE(r.url);
        std::string host;
        uint16_t port = 0;
        const bool ok = r.fallback ? split_host_port(r.url, host, port, r.fallback)
                                   : split_host_port(r.url, host, port);
        CHECK(ok == (r.host != nullptr));
        if (r.host) {
            CHECK(host == r.host);
            CHECK(port == r.port);
        }
    }
}

// Paths come from the daemon's own argv: a hardcoded list of platform data roots
// would read as knowledge on a layout nobody can see.
TEST_CASE("candidate_log_paths derives log locations from daemon argv", "[bundle][ad5x]") {
    const struct {
        const char* name;
        std::vector<helix::diag::ProcMatch> procs;
        const char* wanted;
        const char* first; // nullptr: no candidate
    } rows[] = {
        {"-d datapath",
         {{101, "python3 /opt/moonraker/moonraker.py -d /root/printer_data"}},
         "moonraker.log",
         "/root/printer_data/logs/moonraker.log"},
        {"-l naming the wanted file",
         {{101, "moonraker -l /mnt/UDISK/printer_data/logs/moonraker.log"}},
         "moonraker.log",
         "/mnt/UDISK/printer_data/logs/moonraker.log"},
        {"the other daemon's -l",
         {{102, "python3 /opt/klipper/klippy/klippy.py -l "
                "/usr/data/printer_data/logs/klippy.log"}},
         "moonraker.log",
         "/usr/data/printer_data/logs/moonraker.log"},
        {"--datapath=",
         {{101, "moonraker --datapath=/data/pd"}},
         "moonraker.log",
         "/data/pd/logs/moonraker.log"},
        {"-c config file",
         {{102, "klippy.py -c /home/pi/printer_data/config/printer.cfg"}},
         "klippy.log",
         "/home/pi/printer_data/logs/klippy.log"},
        {"relative path", {{101, "moonraker -d printer_data"}}, "moonraker.log", nullptr},
        {"no usable argv", {{101, "moonraker"}}, "moonraker.log", nullptr},
        {"no processes", {}, "moonraker.log", nullptr},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto paths = candidate_log_paths(r.procs, r.wanted);
        if (r.first) {
            REQUIRE_FALSE(paths.empty());
            CHECK(paths[0] == r.first);
        } else {
            CHECK(paths.empty());
        }
    }

    // Two daemons naming one directory give one candidate
    const auto paths =
        candidate_log_paths({{101, "moonraker -d /root/printer_data"},
                             {102, "klippy.py -l /root/printer_data/logs/klippy.log"}},
                            "moonraker.log");
    CHECK(paths == std::vector<std::string>{"/root/printer_data/logs/moonraker.log"});
}

TEST_CASE("is_moonraker_server names Moonraker itself, never a companion",
          "[plugin_installer][2252]") {
    using helix::diag::is_moonraker_server;
    CHECK(
        is_moonraker_server("/home/pi/moonraker-env/bin/python "
                            "/home/pi/moonraker/moonraker/moonraker.py -d /home/pi/printer_data"));
    CHECK(is_moonraker_server("/home/pi/moonraker-env/bin/python -m moonraker -d /x"));
    CHECK(is_moonraker_server("/home/pi/moonraker-env/bin/python -u /home/pi/moonraker-env/bin/"
                              "moonraker -d /x"));
    CHECK(is_moonraker_server("/usr/bin/moonruster -d /etc/klipper"));
    CHECK_FALSE(is_moonraker_server("/home/pi/moonraker-obico-env/bin/python3 -m "
                                    "moonraker_obico.app -c /x/moonraker-obico.cfg"));
    CHECK_FALSE(is_moonraker_server("/home/pi/env/bin/python /home/pi/moonraker-telegram-bot/bot/"
                                    "main.py -c /home/pi/printer_data/config/moonraker.conf"));
    CHECK_FALSE(is_moonraker_server("/home/pi/klippy-env/bin/python /home/pi/klipper/klippy/"
                                    "klippy.py /home/pi/printer_data/config/printer.cfg"));
    CHECK_FALSE(is_moonraker_server("/usr/bin/tail -f /home/pi/printer_data/logs/moonraker.log"));
    CHECK_FALSE(is_moonraker_server(""));
}
