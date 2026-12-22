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
using helix::diag::cmdline_matches_any;
using helix::diag::decode_proc_cmdline;
using helix::diag::parse_listeners_for_port;
using helix::diag::parse_log_hints;
using helix::diag::select_moonraker_processes;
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

TEST_CASE("decode_proc_cmdline collapses the NUL-separated argv", "[bundle][ad5x]") {
    SECTION("NULs become spaces and the trailing one is dropped") {
        const std::string raw("python3\0/opt/moonraker/moonraker.py\0-d\0/root/printer_data\0", 58);
        CHECK(decode_proc_cmdline(raw) ==
              "python3 /opt/moonraker/moonraker.py -d /root/printer_data");
    }

    SECTION("a kernel thread has an empty cmdline") {
        CHECK(decode_proc_cmdline(std::string()).empty());
        CHECK(decode_proc_cmdline(std::string(3, '\0')).empty());
    }
}

TEST_CASE("cmdline_matches_any picks out moonraker and klippy", "[bundle][ad5x]") {
    const std::vector<std::string> needles = {"moonraker", "klippy"};

    CHECK(cmdline_matches_any("python3 /opt/moonraker/moonraker.py -d /data", needles));
    CHECK(cmdline_matches_any("/usr/bin/python3 /opt/klipper/klippy/klippy.py /data/printer.cfg",
                              needles));
    CHECK_FALSE(cmdline_matches_any("/usr/sbin/wpa_supplicant -i wlan0", needles));
    CHECK_FALSE(cmdline_matches_any("", needles));

    SECTION("an empty needle must not match everything") {
        CHECK_FALSE(cmdline_matches_any("anything at all", {""}));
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

TEST_CASE("parse_log_hints pulls out only the flags it knows", "[bundle][ad5x]") {
    const auto h =
        parse_log_hints("python3 moonraker.py -d /data/pd -l /data/pd/logs/moonraker.log "
                        "-c /data/pd/config/moonraker.conf");
    CHECK(h.data_path == "/data/pd");
    CHECK(h.log_file == "/data/pd/logs/moonraker.log");
    CHECK(h.config_file == "/data/pd/config/moonraker.conf");

    SECTION("a flag with no value does not consume the next flag") {
        const auto none = parse_log_hints("moonraker -d");
        CHECK(none.data_path.empty());
    }
}

TEST_CASE("select_moonraker_processes reports daemons and never ourselves", "[bundle][ad5x]") {
    // A fixture table, not /proc. Read live, this rule is un-testable: whether
    // the interesting case is present at all is decided by what else the machine
    // is running. A developer box's live table can hold only
    // `tail -f .../klippy.log` and shells: no daemon, and no process the rule has
    // an opinion about.
    const std::vector<helix::diag::ProcMatch> table{
        {101,
         "/usr/bin/python3 /home/pi/moonraker/moonraker/moonraker.py -d /home/pi/printer_data"},
        {102, "/usr/bin/python3 /home/pi/klipper/klippy/klippy.py -l /home/pi/printer_data/logs/"
              "klippy.log"},
        {103, "/usr/bin/helix-screen --moonraker-url http://127.0.0.1:7125"},
        {104, "/usr/lib/systemd/systemd-journald"},
        {105, ""},
    };

    const auto found = select_moonraker_processes(table);

    REQUIRE(found.size() == 2);
    CHECK(found[0].pid == 101);
    CHECK(found[1].pid == 102);
    CHECK(found[0].cmdline.find("moonraker.py") != std::string::npos);
    CHECK(found[1].cmdline.find("klippy.py") != std::string::npos);

    SECTION("a cmdline naming BOTH a daemon and helix-screen is ours, not a daemon") {
        // Not a contrived shape: every line here is one a developer box or a
        // printer running HelixScreen produces by itself. Matching on the daemon
        // needle alone reports all four as Moonraker.
        const std::vector<helix::diag::ProcMatch> ours{
            {201, "/usr/bin/helix-screen --moonraker-url http://127.0.0.1:7125"},
            {202, "grep -rn moonraker /home/dev/helix-screen/src"},
            {203, "cc1plus -o moonraker_local_probe.o /home/dev/helix-screen/src/system/"
                  "moonraker_local_probe.cpp"},
            {204, "/bin/sh -c helix-screen ctl navigate settings # klippy"},
        };
        CHECK(select_moonraker_processes(ours).empty());
    }

    SECTION("klipper in a path is not klippy the daemon") {
        // The needle is "klippy" on purpose: "klipper" would match every tool
        // that merely lives in the klipper directory.
        const std::vector<helix::diag::ProcMatch> tools{
            {301, "/usr/bin/python3 /home/pi/klipper/scripts/calibrate_shaper.py"},
            {302, "/usr/bin/python3 /home/pi/klipper/scripts/flash_usb.py"},
        };
        CHECK(select_moonraker_processes(tools).empty());
    }

    SECTION("RustiCC's daemons are daemons") {
        const std::vector<helix::diag::ProcMatch> rusticc{
            {401, "/usr/bin/rusticc"},
            {402, "/usr/bin/moonruster"},
        };
        const auto rust_found = select_moonraker_processes(rusticc);
        REQUIRE(rust_found.size() == 2);
        CHECK(rust_found[0].pid == 401);
        CHECK(rust_found[1].pid == 402);
    }

    SECTION("nothing running is a real answer, not a failure") {
        CHECK(select_moonraker_processes({}).empty());
    }
}

TEST_CASE("moonraker_loads_python_addons reads the daemon's executable", "[plugin_installer]") {
    using helix::diag::moonraker_loads_python_addons;
    CHECK(moonraker_loads_python_addons({}));
    CHECK(moonraker_loads_python_addons({{1, "/usr/bin/python3 /opt/moonraker/moonraker.py"}}));
    CHECK(moonraker_loads_python_addons({{2, "/usr/bin/tail -f /var/log/moonruster"}}));
    CHECK_FALSE(moonraker_loads_python_addons({{3, "/usr/bin/moonruster -d /etc/klipper"}}));
    CHECK_FALSE(moonraker_loads_python_addons({{4, "moonruster"}, {5, "/usr/bin/rusticc"}}));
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
