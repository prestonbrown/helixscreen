// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_ui_test_fixture.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "runtime_config.h"
#include "system/moonraker_local_probe.h"

#include <filesystem>
#include <lvgl.h>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::diag::candidate_log_paths;
using helix::diag::LocalIncludePlan;
using helix::diag::parse_listeners_for_port;
using helix::diag::plan_local_include;
using helix::diag::ProcMatch;
using helix::diag::split_host_port;

// Local /proc evidence about Moonraker, for when Moonraker cannot answer.
//
// When the WebSocket to 127.0.0.1:7125 is refused instantly, every
// Moonraker-derived section of a debug bundle (fetched THROUGH Moonraker) carries
// `{"error": "No response from ..."}`, and the bundle cannot distinguish:
//
//   - nothing listening on 7125 at all (service never started, or exited), from
//   - Moonraker listening on the LAN address only, so a loopback dial is refused
//     while the printer is perfectly reachable over the network.
//
// Those need completely different fixes. These parsers let a bundle tell them
// apart.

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

// The local-write fallback decision, against a real Creality K2
//
// On stock K2 firmware Moonraker is launched as
//   moonraker.py -c /usr/share/moonraker/moonraker.conf
// while the file manager's only writable config root is
//   /mnt/UDISK/printer_data/config
// so GET /server/files/config/moonraker.conf is a 404 and no HTTP call exists
// that can reach the file. HelixScreen runs on that printer as root, and the
// config it needs to edit is a local file, so the fallback is to write it
// directly, but only once we know exactly which file and which line.

namespace {

/// What /proc looks like on the K2: moonraker pointed at a vendor config, plus
/// klippy, which plan_local_include() must not mistake for moonraker.
std::vector<ProcMatch> k2_procs() {
    return {
        {412, "/usr/bin/python3 /usr/share/klipper/klippy/klippy.py "
              "/mnt/UDISK/printer_data/config/printer.cfg -l "
              "/mnt/UDISK/printer_data/logs/klippy.log -a /tmp/klippy_uds"},
        {455, "/usr/bin/python3 /usr/share/moonraker/moonraker/moonraker.py -c "
              "/usr/share/moonraker/moonraker.conf"},
    };
}

const char* kK2Root = "/mnt/UDISK/printer_data/config";

} // namespace

TEST_CASE("plan_local_include writes beside a config the file API cannot reach",
          "[local_include]") {
    const struct {
        const char* name;
        std::vector<ProcMatch> procs;
        const char* root;
        const char* vendor_config;
    } rows[] = {
        {"K2 -c vendor config, klippy beside it", k2_procs(), kK2Root,
         "/usr/share/moonraker/moonraker.conf"},
        {"-d with no -c",
         {{455, "python3 /opt/moonraker/moonraker.py -d /var/lib/printer_data"}},
         kK2Root,
         "/var/lib/printer_data/config/moonraker.conf"},
        {"-c beats -d",
         {{455, "python3 moonraker.py -d /var/lib/printer_data -c /etc/moonraker/moonraker.conf"}},
         kK2Root,
         "/etc/moonraker/moonraker.conf"},
        {"sibling sharing the root's prefix",
         {{455, "python3 moonraker.py -c /mnt/UDISK/printer_data/config_backup/moonraker.conf"}},
         kK2Root,
         "/mnt/UDISK/printer_data/config_backup/moonraker.conf"},
        {"trailing slash on the root", k2_procs(), "/mnt/UDISK/printer_data/config/",
         "/usr/share/moonraker/moonraker.conf"},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto plan = plan_local_include(r.procs, r.root);
        REQUIRE(plan.viable);
        CHECK(plan.error.empty());
        CHECK(plan.vendor_config_abs == r.vendor_config);
        CHECK(plan.helix_conf_abs == "/mnt/UDISK/printer_data/config/helixscreen.conf");
        // The file API addresses the same file relative to the config root.
        CHECK(plan.helix_conf_upload == "helixscreen.conf");
        // Absolute, because a bare name would resolve against the vendor config's
        // directory, and an include of a missing file stops Moonraker.
        CHECK(plan.include_line == "[include /mnt/UDISK/printer_data/config/helixscreen.conf]");
    }
}

TEST_CASE("plan_local_include refuses when a local write is wrong or unsafe", "[local_include]") {
    const struct {
        const char* name;
        std::vector<ProcMatch> procs;
        const char* root;
    } rows[] = {
        {"K1: -d config already under the root",
         {{455, "python3 /usr/share/moonraker/moonraker/moonraker.py -d /usr/data/printer_data"}},
         "/usr/data/printer_data/config"},
        {"config directly in the root",
         {{455, "python3 moonraker.py -c /mnt/UDISK/printer_data/config/moonraker.conf"}},
         kK2Root},
        {"config in a subdirectory of the root",
         {{455, "python3 moonraker.py -c /mnt/UDISK/printer_data/config/vendor/moonraker.conf"}},
         kK2Root},
        {"klippy alone",
         {{412, "/usr/bin/python3 /usr/share/klipper/klippy/klippy.py "
                "/mnt/UDISK/printer_data/config/printer.cfg -l "
                "/mnt/UDISK/printer_data/logs/klippy.log"}},
         kK2Root},
        {"no processes", {}, kK2Root},
        {"no path flags", {{455, "python3 /usr/share/moonraker/moonraker/moonraker.py"}}, kK2Root},
        {"no writable root", k2_procs(), ""},
        {"relative root", k2_procs(), "printer_data/config"},
        {"relative -c", {{455, "python3 moonraker.py -c moonraker.conf"}}, kK2Root},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto plan = plan_local_include(r.procs, r.root);
        CHECK_FALSE(plan.viable);
        CHECK_FALSE(plan.error.empty());
    }
}

// Symlinked trees, the AD5M
//
// /root/printer_data/config is a symlink to /opt/config (verified on the device,
// 2026-08-15), so Moonraker's -c and the file manager's root name ONE directory
// two ways. A literal prefix test calls that a local-write case and would edit a
// vendor file behind Moonraker's back on a printer whose config the file API
// addresses perfectly well.

TEST_CASE("AD5M: a config reached through a symlinked root is not a local-write case",
          "[local_include]") {
    namespace fs = std::filesystem;

    // Build the real shape rather than assert on strings: plan_local_include()
    // resolves through the filesystem, so the link has to exist.
    const fs::path base =
        fs::temp_directory_path() / ("helix-linkplan-" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base / "opt" / "config", ec);
    fs::create_directories(base / "root" / "printer_data", ec);
    fs::create_symlink(base / "opt" / "config", base / "root" / "printer_data" / "config", ec);
    if (ec) {
        fs::remove_all(base, ec);
        SKIP("cannot create symlinks here: " + ec.message());
    }

    const std::string root = (base / "opt" / "config").string();
    const std::string reported =
        (base / "root" / "printer_data" / "config" / "moonraker.conf").string();
    std::vector<ProcMatch> procs = {
        {455, "/usr/bin/python3 /opt/moonraker/moonraker.py -c " + reported}};

    auto plan = plan_local_include(procs, root);

    CHECK_FALSE(plan.viable);
    CHECK(plan.error.find("already inside the writable config root") != std::string::npos);

    fs::remove_all(base, ec);
}

// moonraker_is_remote subject lifecycle
//
// The subject is the UI-facing mirror of helix::is_moonraker_on_same_host()
// evaluated against the live websocket endpoint. Default is 0 (local/
// unknown); it flips on every connected edge, so a mid-session printer
// switch re-truths every gated affordance.

namespace {
struct RemoteSubjectFixture : public LVGLUITestFixture {
    lv_subject_t* subject() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "moonraker_is_remote");
        REQUIRE(s != nullptr);
        return s;
    }

    /// set_moonraker_is_remote() defers through UpdateQueue; drain before
    /// asserting or the write has not happened yet.
    void set_remote_and_drain(bool remote) {
        get_printer_state().set_moonraker_is_remote(remote);
        helix::ui::UpdateQueue::instance().drain();
    }
};
} // namespace

TEST_CASE_METHOD(RemoteSubjectFixture, "moonraker_is_remote flips per connected edge",
                 "[subjects][network]") {
    set_remote_and_drain(true);
    REQUIRE(lv_subject_get_int(subject()) == 1);
    REQUIRE(get_printer_state().is_moonraker_remote());

    // Printer switch: same session, opposite verdict
    set_remote_and_drain(false);
    REQUIRE(lv_subject_get_int(subject()) == 0);
    REQUIRE_FALSE(get_printer_state().is_moonraker_remote());
}
