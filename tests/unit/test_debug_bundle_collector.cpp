// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_constants.h"
#include "app_globals.h"
#include "board_identity.h"
#include "config.h"
#include "core/file_io.h"
#include "core/update_queue.h"
#include "freeze_report.h"
#include "helix_version.h"
#include "platform_table.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"
#include "printer_versions_state.h"
#include "system/debug_bundle_collector.h"
#include "system/diag_upload_gate.h"
#include "system/kernel_log.h"
#include "system/log_collector.h"
#include "system/update_checker.h"
#include "test_helpers/scoped_env.h"
#include "test_helpers/scoped_update_urls.h"
#include "test_helpers/unique_temp_dir.h"
#include "timezone_env.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <zlib.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

class DebugBundleTestFixture {
  public:
    DebugBundleTestFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_debug_bundle_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);
    }

    ~DebugBundleTestFixture() {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    void write_file(const std::string& filename, const std::string& content) {
        std::ofstream ofs((temp_dir_ / filename).string());
        ofs << content;
    }

    fs::path temp_dir_;
};

TEST_CASE("DebugBundleCollector: a local log fallback names its file and its age",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::string path = "/home/pi/printer_data/logs/klippy.log";
    CHECK(DebugBundleCollector::local_log_source_line(path, 0, 600) ==
          "[read from local disk: /home/pi/printer_data/logs/klippy.log, last written "
          "1970-01-01T00:00:00Z (10 min before this bundle)]");
    CHECK(DebugBundleCollector::local_log_source_line(path, 0, 5 * 3600) ==
          "[read from local disk: /home/pi/printer_data/logs/klippy.log, last written "
          "1970-01-01T00:00:00Z (5 h before this bundle)]");
    CHECK(DebugBundleCollector::local_log_source_line(path, 0, 9 * 86400) ==
          "[read from local disk: /home/pi/printer_data/logs/klippy.log, last written "
          "1970-01-01T00:00:00Z (9 days before this bundle)]");
    CHECK(DebugBundleCollector::local_log_source_line(path, 600, 0) ==
          "[read from local disk: /home/pi/printer_data/logs/klippy.log, last written "
          "1970-01-01T00:10:00Z (after this bundle's clock)]");
}

// collect() forks systemctl/dmesg and walks /proc.
TEST_CASE_METHOD(LVGLTestFixture, "DebugBundleCollector: collect() assembles every section",
                 "[debug-bundle][slow]") {
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.set_klipper_version("v9.9.9-bundle-race-probe");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(state.versions_state().get_klipper_version_raw() == "v9.9.9-bundle-race-probe");

    helix::BundleOptions opts;
    opts.ui_perf_json = R"({"frames": {"drawn": 12}})";
    const json bundle = helix::DebugBundleCollector::collect(opts);
    CHECK(bundle["ui_perf"]["frames"]["drawn"] == 12);
    CHECK(bundle["diag_upload_marked"] == json(helix::diag::marked_build()));

    for (const char* key :
         {"version", "timestamp", "system", "printer", "settings", "diagnostics", "event_journal",
          "moonraker", "filament_system", "update", "kernel_log", "touch"}) {
        INFO(key);
        REQUIRE(bundle.contains(key));
    }
    // With no evdev raw source the section says it is unavailable, not all zeroes.
    CHECK(bundle["touch"].contains("available"));
    CHECK_FALSE(bundle["version"].get<std::string>().empty());
    CHECK_FALSE(bundle["timestamp"].get<std::string>().empty());
    CHECK(bundle["git_hash"] == std::string(helix_git_hash()));
    CHECK(bundle["moonraker"].is_object());
    CHECK(bundle["filament_system"].is_object());
    // With no plugin journal to read, the bundle carries the screen's own.
    CHECK(bundle["event_journal"]["source"] == "screen");
    CHECK(bundle["event_journal"]["entries"].is_array());
    // Not an error stub.
    CHECK_FALSE(bundle["update"].contains("error"));
    CHECK(bundle["update"]["suppressed"].is_boolean());
    CHECK(bundle["kernel_log"].contains("source"));
    CHECK(bundle["kernel_log"].contains("uptime_s"));
    if (bundle["kernel_log"]["source"] == "none")
        CHECK(bundle["kernel_log"].contains("note"));
    // No snapshot was passed in, so none of the live printer state is in it.
    CHECK(bundle["printer"].dump().find("bundle-race-probe") == std::string::npos);

    // The system section and the diagnostics section come from one snapshot.
    const json& sys = bundle["system"];
    const json& ident = bundle["diagnostics"]["identity"];
    const json& mach = bundle["diagnostics"]["machine"];
    if (std::filesystem::exists("/etc/os-release")) {
        CHECK(sys.contains("os_pretty_name"));
    }
    // A host without a buddy table leaves the key out rather than ship an empty one.
    std::ifstream buddy("/proc/buddyinfo");
    const bool have_buddy = buddy.good();
    CHECK(sys.contains("buddyinfo") == have_buddy);
    if (have_buddy) {
        REQUIRE(sys.contains("buddyinfo"));
        CHECK(sys["buddyinfo"].get<std::string>().rfind("Node", 0) == 0);
    }
    CHECK(sys.at("platform") == ident.at("platform_key"));
    CHECK(sys.at("host_arch") == ident.at("host_arch"));
    CHECK(sys.at("cpu_cores") == mach.at("cpu_cores"));
    CHECK(sys.at("total_ram_mb") == json(mach.at("mem_total_kb").get<uint64_t>() / 1024));
    CHECK(sys.at("uptime_seconds") ==
          json(static_cast<int>(mach.at("uptime_seconds").get<double>())));
}

TEST_CASE("DebugBundleCollector: collect_system_info() projects its Diagnostics",
          "[debug-bundle]") {
    // A synthetic snapshot: the values are distinctive on purpose, so the test
    // goes red the moment collect_system_info() computes anything itself
    // instead of reading the snapshot it was handed.
    helix::diagnostics::Diagnostics diag;
    diag.identity.platform_key = "k1c-sim";
    diag.identity.host_arch = "arm-sim";
    diag.machine.cpu_cores = 7;
    diag.machine.mem_total_kb = 3ULL * 1024 * 1024;
    diag.machine.uptime_seconds = 3610.9;

    // The census adds the kernel's fragmentation tables; a host that let the
    // screen read neither leaves the two keys out.
    helix::diag::HostCensus census;
    json sys = helix::DebugBundleCollector::collect_system_info(diag, census);

    CHECK(sys.at("platform") == json("k1c-sim"));
    CHECK(sys.at("host_arch") == json("arm-sim"));
    CHECK(sys.at("total_ram_mb") == json(3072));
    CHECK(sys.at("cpu_cores") == json(7));
    CHECK(sys.at("uptime_seconds") == json(3610));
    CHECK_FALSE(sys.contains("buddyinfo"));
    CHECK_FALSE(sys.contains("pagetypeinfo"));

    census.buddyinfo = "Node 0, zone   Normal 235778 372375 125423  42473\n";
    census.pagetypeinfo = "Page block order: 9\nPages per block:  512\n";
    sys = helix::DebugBundleCollector::collect_system_info(diag, census);
    // Both checks come before the lookups: a missing key must fail the case,
    // not throw out of an assertion and take the run down with it.
    REQUIRE(sys.contains("buddyinfo"));
    REQUIRE(sys.contains("pagetypeinfo"));
    CHECK(sys["buddyinfo"] == json(census.buddyinfo));
    CHECK(sys["pagetypeinfo"] == json(census.pagetypeinfo));

    // When /proc/pagetypeinfo was skipped during a print, the bundle records
    // the skip rather than omitting the key or reading the file.
    census.pagetypeinfo.clear();
    census.pagetypeinfo_skipped = helix::diag::kPagetypeinfoSkippedPrinting;
    sys = helix::DebugBundleCollector::collect_system_info(diag, census);
    REQUIRE(sys.contains("pagetypeinfo"));
    CHECK(sys["pagetypeinfo"] == json("skipped: printing"));
}

TEST_CASE("DebugBundleCollector: the system section names network drivers and the free-memory "
          "floor",
          "[debug-bundle][oom_kill]") {
    helix::diagnostics::Diagnostics diag;
    helix::diag::HostCensus census;
    json sys = helix::DebugBundleCollector::collect_system_info(diag, census);
    CHECK_FALSE(sys.contains("min_free_kbytes"));
    CHECK_FALSE(sys.contains("net_interfaces"));

    census.min_free_kbytes = 3952;
    census.net_interfaces = {{"eth1", "cdc_ncm", "USB 10/100 LAN"}, {"lo", "", ""}};
    sys = helix::DebugBundleCollector::collect_system_info(diag, census);
    REQUIRE(sys.contains("min_free_kbytes"));
    REQUIRE(sys.contains("net_interfaces"));
    CHECK(sys["min_free_kbytes"] == json(3952));
    REQUIRE(sys["net_interfaces"].size() == 2);
    CHECK(sys["net_interfaces"][0] ==
          json({{"name", "eth1"}, {"driver", "cdc_ncm"}, {"usb_product", "USB 10/100 LAN"}}));
    CHECK(sys["net_interfaces"][1] == json({{"name", "lo"}}));

    // A MAC-based interface name does not carry the MAC out.
    census.net_interfaces = {{"enx00e04c680abc", "r8152", ""}, {"wlx7cdd90a1b2c3", "rtl8xxxu", ""}};
    sys = helix::DebugBundleCollector::collect_system_info(diag, census);
    REQUIRE(sys["net_interfaces"].size() == 2);
    CHECK(sys["net_interfaces"][0].value("name", "") == "enx[MAC]");
    CHECK(sys["net_interfaces"][1].value("name", "") == "wlx[MAC]");
    CHECK(helix::DebugBundleCollector::redact_mac_interface_name("enxtoo_short") == "enxtoo_short");
}

TEST_CASE("DebugBundleCollector: gzip_compress() round-trips correctly", "[debug-bundle]") {
    std::string original = "Hello, this is a test string for gzip compression. "
                           "It should round-trip correctly through compress and decompress. "
                           "Adding some repeated content to make compression worthwhile. "
                           "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";

    auto compressed = helix::DebugBundleCollector::gzip_compress(original);

    REQUIRE_FALSE(compressed.empty());
    // Compressed should generally be smaller than original for this data
    REQUIRE(compressed.size() < original.size());

    // Decompress with zlib to verify round-trip
    z_stream zs{};
    REQUIRE(inflateInit2(&zs, MAX_WBITS + 16) == Z_OK);

    zs.next_in = compressed.data();
    zs.avail_in = static_cast<uInt>(compressed.size());

    std::vector<uint8_t> decompressed(original.size() * 2);
    zs.next_out = decompressed.data();
    zs.avail_out = static_cast<uInt>(decompressed.size());

    int ret = inflate(&zs, Z_FINISH);
    REQUIRE((ret == Z_STREAM_END || ret == Z_OK));

    std::string result(reinterpret_cast<char*>(decompressed.data()), zs.total_out);
    inflateEnd(&zs);

    REQUIRE(result == original);
}

TEST_CASE("DebugBundleCollector: mains-monitor objects join the printer-state query",
          "[debug-bundle]") {
    const std::string plain = helix::DebugBundleCollector::printer_objects_query({});
    REQUIRE(plain == "/printer/objects/query"
                     "?heater_bed&extruder&print_stats&toolhead&motion_report"
                     "&fan&display_status&virtual_sdcard");

    // Moonraker answers a query naming an unpublished object with an error, so
    // the join must stay conditional: a printer without a mains monitor keeps
    // the plain query.
    const std::string monitored =
        helix::DebugBundleCollector::printer_objects_query({"power_loss_check"});
    REQUIRE(monitored.find("&power_loss_check") != std::string::npos);
    REQUIRE(monitored.substr(0, plain.size()) == plain);
}

TEST_CASE("DebugBundleCollector: collect_printer_info() renders a snapshot without PrinterState",
          "[debug-bundle]") {
    // The section is pure assembly now, so the whole state table is reachable
    // without a live printer — and without the LVGL subject reads that used to
    // happen on the upload worker.
    helix::PrinterSnapshot snap;
    snap.captured = true;
    snap.model = "Adventurer 5X";
    snap.klipper_version = "v0.13.0-746-ZMOD";
    snap.connection_state = 2; // connected
    snap.klippy_state = 2;     // shutdown

    const json printer = helix::DebugBundleCollector::collect_printer_info(snap);
    CHECK(printer["model"] == "Adventurer 5X");
    CHECK(printer["klipper_version"] == "v0.13.0-746-ZMOD");
    CHECK(printer["connection_state"] == "connected");
    CHECK(printer["klippy_state"] == "shutdown");

    SECTION("a Klippy that never reported reads as unreported, not as its placeholder") {
        snap.klippy_state_reported = false;
        const json out = helix::DebugBundleCollector::collect_printer_info(snap);
        CHECK(out["klippy_state"] == "unreported");
    }

    SECTION("out-of-range enums are dropped rather than indexing off the table") {
        helix::PrinterSnapshot bad;
        bad.captured = true;
        bad.connection_state = 99;
        bad.klippy_state = -1;
        const json out = helix::DebugBundleCollector::collect_printer_info(bad);
        CHECK_FALSE(out.contains("connection_state"));
        CHECK_FALSE(out.contains("klippy_state"));
    }

    SECTION("an uncaptured snapshot still yields a well-formed object") {
        const json out = helix::DebugBundleCollector::collect_printer_info({});
        REQUIRE(out.is_object());
        CHECK_FALSE(out.contains("klipper_version"));
    }
}

// walk_include_tree() — the traversal that shipped a UAF in v0.99.112

namespace {
/// Fetcher backed by a table; anything not in the table is a 404.
helix::ConfigFetcher table_fetcher(const std::map<std::string, std::string>& files) {
    return [files](const std::string& path) {
        auto it = files.find(path);
        if (it == files.end())
            return helix::ConfigFetchResult{404, ""};
        return helix::ConfigFetchResult{200, it->second};
    };
}
} // namespace

TEST_CASE("DebugBundleCollector: walk_include_tree follows a multi-include root",
          "[debug-bundle]") {
    // THE REGRESSION CASE. The walk binds a name to queue[i] and pushes onto
    // `queue` while still iterating the remaining [include] patterns of the same
    // file. With `const std::string&` the first push reallocated (an
    // initializer-list vector has capacity exactly 1) and every later pattern
    // read freed memory — SIGBUS on the AD5X's mips build. Two includes in the
    // root is the minimum that reproduces it, so this must stay >= 2.
    const std::vector<std::string> available = {"printer.cfg", "a.cfg", "b.cfg", "c.cfg"};
    auto fetch = table_fetcher({
        {"printer.cfg", "[include a.cfg]\n[include b.cfg]\n[include c.cfg]\n"},
        {"a.cfg", "[stepper_x]\nstep_pin: PA1\n"},
        {"b.cfg", "[stepper_y]\nstep_pin: PA2\n"},
        {"c.cfg", "[stepper_z]\nstep_pin: PA3\n"},
    });

    std::string truncated = "sentinel";
    size_t bytes = 0;
    const json files = helix::DebugBundleCollector::walk_include_tree("printer.cfg", available,
                                                                      fetch, &truncated, &bytes);

    REQUIRE(files.is_object());
    CHECK(files.size() == 4);
    CHECK(files.contains("printer.cfg"));
    CHECK(files.contains("a.cfg"));
    CHECK(files.contains("b.cfg"));
    CHECK(files.contains("c.cfg"));
    CHECK(truncated.empty());
    CHECK(bytes > 0);
}

TEST_CASE("DebugBundleCollector: walk_include_tree terminates on an include cycle",
          "[debug-bundle]") {
    const std::vector<std::string> available = {"printer.cfg", "loop.cfg"};
    auto fetch = table_fetcher({
        {"printer.cfg", "[include loop.cfg]\n"},
        {"loop.cfg", "[include printer.cfg]\n[include loop.cfg]\n"},
    });

    const json files =
        helix::DebugBundleCollector::walk_include_tree("printer.cfg", available, fetch);
    CHECK(files.size() == 2); // seen-set stops the cycle
}

TEST_CASE("DebugBundleCollector: walk_include_tree resolves nested relative includes",
          "[debug-bundle]") {
    // An include inside mod/base.cfg is relative to mod/, and a glob must not
    // cross a '/'.
    const std::vector<std::string> available = {"printer.cfg", "mod/base.cfg", "mod/ifs.cfg",
                                                "mod/sub/deep.cfg"};
    auto fetch = table_fetcher({
        {"printer.cfg", "[include mod/base.cfg]\n"},
        {"mod/base.cfg", "[include ifs.cfg]\n[include *.cfg]\n"},
        {"mod/ifs.cfg", "[ifs]\n"},
        {"mod/sub/deep.cfg", "[deep]\n"},
    });

    const json files =
        helix::DebugBundleCollector::walk_include_tree("printer.cfg", available, fetch);
    CHECK(files.contains("mod/ifs.cfg"));
    CHECK_FALSE(files.contains("mod/sub/deep.cfg")); // '*' does not cross '/'
}

TEST_CASE("DebugBundleCollector: walk_include_tree reports HTTP errors but skips 404s",
          "[debug-bundle]") {
    const std::vector<std::string> available = {"printer.cfg", "gone.cfg", "broken.cfg"};
    auto fetch = [](const std::string& path) {
        if (path == "printer.cfg")
            return helix::ConfigFetchResult{200, "[include gone.cfg]\n[include broken.cfg]\n"};
        if (path == "broken.cfg")
            return helix::ConfigFetchResult{500, ""};
        return helix::ConfigFetchResult{404, ""};
    };

    const json files =
        helix::DebugBundleCollector::walk_include_tree("printer.cfg", available, fetch);
    CHECK_FALSE(files.contains("gone.cfg")); // a stale include is Klipper's problem, not ours
    REQUIRE(files.contains("broken.cfg"));
    CHECK(files["broken.cfg"]["error"] == "HTTP 500");
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts secrets and identifiers",
          "[debug-bundle][sanitize][privacy][1352]") {
    struct Row {
        std::string input;
        const char* expected;
    };
    const Row rows[] = {
        {"a@b.co", "[REDACTED_EMAIL]"},
        {"first.last+tag@mail.example.co.uk", "[REDACTED_EMAIL]"},
        {"x@y-z.io", "[REDACTED_EMAIL]"},
        {"admin@123.com", "[REDACTED_EMAIL]"},
        {"https://discord.com/api/webhooks/123456/abcdef-token", "[REDACTED_WEBHOOK]"},
        {"https://api.telegram.org/bot123456:ABC-DEF1234ghIkl-zyx57W2v1u123ew11/sendMessage",
         "[REDACTED_WEBHOOK]"},
        {"https://api.pushover.net/1/messages.json", "[REDACTED_WEBHOOK]"},
        {"https://ntfy.sh/my-printer-alerts", "[REDACTED_WEBHOOK]"},
        {"https://maker.ifttt.com/trigger/print_done/with/key/abc123", "[REDACTED_WEBHOOK]"},
        {"ghp_" + std::string(36, 'a'), "[REDACTED_TOKEN]"},
        // A mixed-case or non-hex 40-character string is a token, not a git SHA
        {"3E887b9ee0c1d2a4b5f6e7d8c9b0a1f2e3d4c5b6", "[REDACTED_TOKEN]"},
        {"$2b$12$R9h/cIPz0gi.URNNX3kh2OPST9/PgBkqquzi", "[REDACTED_HASH]"},
        {"aZ9kQ2mX7pL4vB8nR1tY6wE3uI5oP0sDfGhJkLzx", "[REDACTED_TOKEN]"},
    };
    for (const Row& r : rows) {
        INFO("input: " << r.input);
        CHECK(helix::DebugBundleCollector::sanitize_value(r.input) == r.expected);
    }

    // Redactions inside a line keep the text around them
    struct Inline {
        const char* input;
        std::vector<const char*> gone;
        std::vector<const char*> kept;
    };
    const Inline inline_rows[] = {
        {"notify user@example.com on error", {"user@example.com"}, {"[REDACTED_EMAIL]"}},
        {"http://admin:s3cret@192.168.1.100:8080/api",
         {"admin", "s3cret"},
         {"[REDACTED_CREDENTIALS]"}},
        {"aa:bb:cc:dd:ee:ff", {"aa:bb:cc:dd:ee:ff"}, {"[REDACTED_MAC]"}},
        // A routable address identifies a household; a routable IPv6 even more
        // directly than the MAC on the same object
        {"203.0.113.5", {"203.0.113.5"}, {}},
        {"2001:db8:85a3::8a2e:370:7334", {"2001:db8:85a3::8a2e:370:7334", "8a2e:370:7334"}, {}},
        {"[WS] handshake with 198.51.100.7:7125 timed out", {"198.51.100.7"}, {":7125 timed out"}},
        // A sensitive key's value goes, quoted or bare, whatever the separator
        {"PASSWORD=Hunter2", {"Hunter2"}, {"PASSWORD=[REDACTED]"}},
        {"mqtt_password: 'two words'", {"two words"}, {"mqtt_password: [REDACTED]"}},
        {"psk=\"my home wifi\" key_mgmt=WPA-PSK", {"my home wifi"}, {"psk=[REDACTED] key_mgmt"}},
        {"wpa_passphrase=Sunny1", {"Sunny1"}, {"wpa_passphrase=[REDACTED]"}},
        {"passwd = 1234", {"1234"}, {"passwd = [REDACTED]"}},
        {"client_secret: s3cr3t", {"s3cr3t"}, {"client_secret: [REDACTED]"}},
        {"{\"api_key\": \"f00dcafe\", \"x\": 1}",
         {"f00dcafe"},
         {"\"api_key\": [REDACTED], \"x\": 1"}},
        {"GET /api/files?apikey=F00D&path=a", {"F00D"}, {"apikey=[REDACTED]&path=a"}},
        {"auth: Basic dXNlcjpwYXNz", {"dXNlcjpwYXNz"}, {"auth: Basic [REDACTED]"}},
        // An unquoted value runs to the end of the line, or to the next key
        {"password: correct horse battery staple", {"horse", "staple"}, {"password: [REDACTED]"}},
        {"password = two words, user = bob", {"two words"}, {"password = [REDACTED], user = bob"}},
        // An Authorization value keeps only its scheme name, whatever the scheme
        {"Authorization: Token 9944b09199c62bcf",
         {"9944b09199c62bcf"},
         {"Authorization: Token [REDACTED]"}},
        {"Authorization: Digest username=\"bob\", response=\"6629fae4\"",
         {"bob", "6629fae4"},
         {"Authorization: Digest [REDACTED]"}},
        // A webhook id in the path is the secret, on any host
        {"POST https://ha.local:8123/api/webhook/print_done_a8f3c2 -> 200",
         {"print_done_a8f3c2"},
         {"https://ha.local:8123/api/webhook/[REDACTED] -> 200"}},
        {"https://hooks.example.net/webhooks/T0123/B456/xyz?fmt=json",
         {"T0123", "xyz"},
         {"/webhooks/[REDACTED]?fmt=json"}},
        // An escaped quote does not end a quoted value
        {"{\"password\": \"ab\\\"cd\", \"x\": 1}",
         {"ab", "cd"},
         {"\"password\": [REDACTED], \"x\": 1"}},
        {"{'password': 'ab\\'cd', 'x': 1}", {"cd"}, {"'password': [REDACTED], 'x': 1"}},
        // A KDF or crypt record, a PIN hash and a token list inside a log line
        {"stored record pbkdf2-sha512$210000$0011223344556677889900aabbccddee$"
         "ffeeddccbbaa99887766554433221100 for user",
         {"0011223344556677889900aabbccddee"},
         {"stored record"}},
        {"history: $6$rounds=5000$saltsalt$abcdefXYZ", {"saltsalt"}, {}},
        {"$argon2id$v=19$m=65536,t=3,p=4$c29tZXNhbHQ$RdescudvJCsgt3ub", {"c29tZXNhbHQ"}, {}},
        {"lock: loaded pin_hash=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
         "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa from settings",
         {"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
          "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
         {"pin_hash"}},
        {"web: paired_tokens=[tokA1b2c3d4e5f6, tokG7h8i9j0k1l2] loaded",
         {"tokA1b2c3d4e5f6", "tokG7h8i9j0k1l2"},
         {"paired_tokens"}},
    };
    for (const Inline& r : inline_rows) {
        const auto result = helix::DebugBundleCollector::sanitize_value(r.input);
        INFO("input: " << r.input << " -> " << result);
        for (const char* gone : r.gone) {
            CHECK(result.find(gone) == std::string::npos);
        }
        for (const char* kept : r.kept) {
            CHECK(result.find(kept) != std::string::npos);
        }
    }
}

TEST_CASE("DebugBundleCollector: sanitize_value fails closed on a pattern that gives up",
          "[debug-bundle][sanitize][privacy]") {
    // A boundary-dense word run makes the email pattern backtrack past the
    // matcher's step limit before it reaches the address: the line is withheld.
    std::string dense;
    while (dense.size() < 3900)
        dense += "a-b.c_";
    CHECK(helix::DebugBundleCollector::sanitize_value(dense + " owner@example.com") ==
          "[REDACTED]");

    const std::string out =
        helix::DebugBundleCollector::sanitize_value(dense + " password=hunter2");
    CHECK(out.find("hunter2") == std::string::npos);
}

TEST_CASE("DebugBundleCollector: sanitize_value passes diagnostic text through",
          "[debug-bundle][sanitize][privacy][1352]") {
    const char* keep[] = {
        "hello world",
        // FIXED_TMP_OK: read-only input: a string the sanitizer must keep as it is
        "/tmp/printer_data",
        // The input shaper logs its live config as <name>@<freq><unit>
        "Input shaper config: X=mzv@40.2Hz, Y=ei@52.0Hz",
        // Private and local addresses are identical in millions of houses and
        // are the whole diagnostic value of the network section (core/log_redact.h)
        "192.168.1.100",
        "10.0.0.5",
        "172.16.4.9",
        "127.0.0.1",
        "169.254.10.20",
        "100.64.0.1",
        "fe80::1",
        "fd12:3456:789a::1",
        "::1",
        "[WS] connecting to 192.168.1.50:7125",
        // An over-eager IP rule would silently eat version numbers
        "0.99.115",
        "HelixScreen 0.99.115 (LVGL 9.5.0)",
        "v1.2.3.4",
        "1.2.3.4.5",
        "2026.08.25.1",
        "[10:04:30.373] [debug] nothing sensitive here",
        // A lowercase 40-hex git SHA
        "3e887b9ee0c1d2a4b5f6e7d8c9b0a1f2e3d4c5b6",
        // An SSID is arbitrary user text no regex can tell from log content, so
        // the call sites redact it; the sanitizer must leave it alone
        "Status: connected=true ssid='Pretzel Logic Cafe' signal=66%",
        // Settings that only name a credential carry no secret
        "enable_api_key = True",
        "force_logins: false",
        "[authorization]",
        "secrets_path = /home/pi/printer_data/moonraker.secrets",
        "max_token_count = 5",
        "Token expired, re-authenticating",
        // Local socket and file URLs name a path, never a credential
        "Klippy UDS: unix:///home/pi/printer_data/comms/klippy.sock",
        "Loading file:///home/pi/printer_data/config/printer.cfg",
    };
    for (const char* v : keep) {
        INFO(v);
        CHECK(helix::DebugBundleCollector::sanitize_value(v) == v);
    }
}

TEST_CASE("DebugBundleCollector: sanitize_json redacts hardware serials and routable addresses",
          "[debug-bundle][privacy][1352]") {
    // Shape of /machine/system_info. A board or SD serial is a permanent hardware
    // identifier; Klipper's `serial:` is a device path and names the MCU.
    const json in = R"({
        "cpu_info": {"cpu_count": 4, "model": "Raspberry Pi 4 Model B Rev 1.4",
                     "serial_number": "100000003f9a1b2c"},
        "sd_info": {"manufacturer": "Sandisk", "capacity": "29.7 GiB",
                    "serial_number": "0xa1b2c3d4"},
        "ip_addresses": [{"address": "192.168.1.50"}, {"address": "fe80::1"},
                         {"address": "fd12:3456:789a::1"},
                         {"address": "2001:db8:85a3::8a2e:370:7334"}],
        "mcu": {"serial": "/dev/ttyAMA0", "baud": 250000},
        "mcu host": {"serial": "/dev/serial/by-id/usb-Klipper_stm32f446xx-if00"},
        "device": {"serialNumber": "SN-67890"}
    })"_json;

    const json out = helix::DebugBundleCollector::sanitize_json(in);

    const std::pair<const char*, json> rows[] = {
        {"/cpu_info/serial_number", "[REDACTED]"},
        {"/sd_info/serial_number", "[REDACTED]"},
        {"/device/serialNumber", "[REDACTED]"},
        {"/cpu_info/model", "Raspberry Pi 4 Model B Rev 1.4"},
        {"/cpu_info/cpu_count", 4},
        {"/sd_info/manufacturer", "Sandisk"},
        {"/sd_info/capacity", "29.7 GiB"},
        {"/ip_addresses/0/address", "192.168.1.50"},
        {"/ip_addresses/1/address", "fe80::1"},
        {"/ip_addresses/2/address", "fd12:3456:789a::1"},
        {"/mcu/serial", "/dev/ttyAMA0"},
        {"/mcu/baud", 250000},
    };
    for (const auto& [pointer, want] : rows) {
        INFO(pointer);
        CHECK(out.at(json::json_pointer(pointer)) == want);
    }
    // A long by-id path hits the value rules, but not the key rule.
    CHECK(out["mcu host"]["serial"] != "[REDACTED]");
    CHECK(out.dump().find("2001:db8") == std::string::npos);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "DebugBundleCollector: the snapshot reads the journal from a ready plugin",
                 "[debug-bundle]") {
    auto& ps = get_printer_state();
    PrinterStateTestAccess::reset(ps);
    ps.init_subjects(false);
    auto& plugin = ps.plugin_status_state();

    CHECK_FALSE(helix::DebugBundleCollector::snapshot_printer_state().journal_from_plugin);

    helix::PluginFeatureEntry journal;
    journal.version = helix::kJournalFeatureMinVersion;
    journal.available = true;
    journal.enabled = true;
    plugin.set_installed(true);
    plugin.set_features({{helix::kJournalFeatureName, journal}});
    const helix::PrinterSnapshot snap = helix::DebugBundleCollector::snapshot_printer_state();
    REQUIRE(snap.captured);
    CHECK(snap.journal_from_plugin);

    plugin.set_features({});
    plugin.set_installed(false);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE("DebugBundleCollector: filter_filament_objects keeps every backend's objects",
          "[debug-bundle][filament][klipper-status]") {
    const std::pair<json, json> rows[] = {
        // The AFC, MMU, toolchanger and runout sensor names, among ordinary objects
        {{"AFC", "AFC_stepper lane1", "AFC_stepper lane2", "AFC_hub Turtle_1",
          "AFC_extruder extruder", "AFC_buffer TN_1", "AFC_lane lane3", "AFC_BoxTurtle Turtle_1",
          "mmu", "toolchanger", "tool T0", "tool T1", "filament_switch_sensor runout",
          "filament_motion_sensor encoder", "extruder", "heater_bed", "fan", "print_stats",
          "toolhead"},
         {"AFC", "AFC_stepper lane1", "AFC_stepper lane2", "AFC_hub Turtle_1",
          "AFC_extruder extruder", "AFC_buffer TN_1", "AFC_lane lane3", "AFC_BoxTurtle Turtle_1",
          "mmu", "toolchanger", "tool T0", "tool T1", "filament_switch_sensor runout",
          "filament_motion_sensor encoder"}},
        {{"extruder",
          "heater_bed",
          "gcode_macro OPENAMS_LOAD",
          "fan",
          "oams_manager",
          "oams oams1",
          "fps fps1",
          "filament_group T0",
          "ace",
          "ace_instance_1",
          "filament_hub",
          "ifs",
          "zmod_ifs",
          "box_stepper slot1",
          "filament_rack",
          "filament_detect",
          "filament_feed left",
          "print_task_config",
          "pin_watch",
          "medusahc"},
         {"oams_manager", "oams oams1", "fps fps1", "filament_group T0", "ace", "ace_instance_1",
          "filament_hub", "ifs", "zmod_ifs", "box_stepper slot1", "filament_rack",
          "filament_detect", "filament_feed left", "print_task_config", "pin_watch", "medusahc"}},
        {json::array(), json::array()},
        {json::object(), json::array()},
        {42, json::array()},
    };
    for (const auto& [objects, want] : rows) {
        CAPTURE(objects.dump());
        CHECK(helix::DebugBundleCollector::filter_filament_objects(objects) == want);
    }
}

TEST_CASE("DebugBundleCollector: filter_triage_objects picks triage objects and their instances",
          "[debug-bundle][klipper-status]") {
    json objects = json::array(
        {"webhooks", "configfile", "idle_timeout", "pause_resume", "gcode_move", "bed_mesh",
         "probe", "beacon", "probe_eddy_current btt", "heaters", "z_tilt", "exclude_object",
         "system_stats", "mcu", "mcu nhk",
         // Not triage objects, including ones that share a base's first letters.
         "extruder", "toolhead", "gcode_macro PROBE_CALIBRATE", "temperature_sensor mcu_temp",
         "mcu_temp", "bed_mesh_calibrate", "save_variables", "oams_manager"});

    auto filtered = helix::DebugBundleCollector::filter_triage_objects(objects);
    CHECK(filtered ==
          json::array({"webhooks", "configfile", "idle_timeout", "pause_resume", "gcode_move",
                       "bed_mesh", "probe", "beacon", "probe_eddy_current btt", "heaters", "z_tilt",
                       "exclude_object", "system_stats", "mcu", "mcu nhk"}));
    CHECK(helix::DebugBundleCollector::filter_triage_objects(json(42)).empty());
}

TEST_CASE("DebugBundleCollector: objects_query_path encodes names and narrows configfile",
          "[debug-bundle][klipper-status]") {
    CHECK(helix::DebugBundleCollector::objects_query_path(
              json::array({"webhooks", "configfile", "mcu nhk"})) ==
          "/printer/objects/query?webhooks&configfile=warnings&mcu%20nhk");
}

TEST_CASE("DebugBundleCollector: bound_status summarizes oversized fields",
          "[debug-bundle][klipper-status]") {
    json matrix = json::array();
    for (int r = 0; r < 40; ++r) {
        json row = json::array();
        for (int c = 0; c < 30; ++c)
            row.push_back(0.123456 * r * c);
        matrix.push_back(row);
    }
    json status = {{"bed_mesh", {{"profile_name", "default"}, {"mesh_matrix", matrix}}},
                   {"oams_manager", {{"lanes", json::array({{{"pressure", 0.42}}})}}}};

    json bounded = helix::DebugBundleCollector::bound_status(status);

    CHECK(bounded["bed_mesh"]["profile_name"] == "default");
    CHECK(bounded["oams_manager"] == status["oams_manager"]);
    const json& mm = bounded["bed_mesh"]["mesh_matrix"];
    CHECK(mm["shape"] == json::array({40, 30}));
    CHECK(mm["length"] == 40);
    CHECK(mm["omitted_bytes"].get<size_t>() == matrix.dump().size());
    CHECK(bounded.dump().size() < 1024);
}

TEST_CASE("DebugBundleCollector: bound_status drops the largest objects past the total cap",
          "[debug-bundle][klipper-status]") {
    // Each object is under the field cap, so only the total cap can act.
    json status = json::object();
    status["small"] = {{"state", "ready"}};
    for (int i = 0; i < 4; ++i)
        status["big" + std::to_string(i)] = {{"blob", std::string(3000 + i * 10, 'x')}};

    json bounded = helix::DebugBundleCollector::bound_status(status, 4096, 7000);

    CHECK(bounded["small"] == status["small"]);
    CHECK(bounded["big3"].contains("omitted_bytes"));
    CHECK(bounded["big2"].contains("omitted_bytes"));
    CHECK(bounded["big1"] == status["big1"]);
    CHECK(bounded["big0"] == status["big0"]);
    CHECK(helix::DebugBundleCollector::bound_status(json("x")) == json("x"));
}

TEST_CASE("DebugBundleCollector: bound_response bounds and redacts update status",
          "[debug-bundle][klipper-status]") {
    json resp = {
        {"result",
         {{"busy", false},
          {"version_info",
           {{"klipper_openams",
             {{"version", "v1.2.0-3-gabc1234"},
              {"remote_url", "https://user:hunter2@github.com/openams/klipper_openams.git"},
              {"api_key", "abcdef"},
              {"commits_behind", json::array({{{"message", std::string(5000, 'm')}}})}}}}}}}};

    json out = helix::DebugBundleCollector::bound_response(resp, "version_info");
    const json& repo = out["result"]["version_info"]["klipper_openams"];

    CHECK(repo["version"] == "v1.2.0-3-gabc1234");
    CHECK(repo["remote_url"].get<std::string>().find("hunter2") == std::string::npos);
    CHECK(repo["api_key"] == "[REDACTED]");
    CHECK(repo["commits_behind"]["length"] == 1);
    CHECK(out["result"]["busy"] == false);
}

TEST_CASE("DebugBundleCollector: bound_response keeps klippy webhooks state",
          "[debug-bundle][klipper-status]") {
    json resp = {{"result",
                  {{"status",
                    {{"webhooks", {{"state", "shutdown"}, {"state_message", "MCU 'nhk' shutdown"}}},
                     {"moonraker_notifier",
                      {{"webhook", "https://discord.com/api/webhooks/123/abc"},
                       {"url", "https://discord.com/api/webhooks/456/def"}}}}}}}};

    json out = helix::DebugBundleCollector::bound_response(resp, "status");
    const json& status = out["result"]["status"];

    CHECK(status["webhooks"]["state"] == "shutdown");
    CHECK(status["webhooks"]["state_message"] == "MCU 'nhk' shutdown");
    CHECK(status["moonraker_notifier"]["webhook"] == "[REDACTED]");
    CHECK(status["moonraker_notifier"]["url"] == "[REDACTED_WEBHOOK]");
}

TEST_CASE("DebugBundleCollector: collect_klipper_status carries an object-list error",
          "[debug-bundle][klipper-status]") {
    json err = {{"error", "HTTP 500 from /printer/objects/list"}};
    CHECK(helix::DebugBundleCollector::collect_klipper_status("", err) == err);
    CHECK(helix::DebugBundleCollector::collect_klipper_status("", json::array()) == json::object());
    CHECK(helix::DebugBundleCollector::fetch_object_list("").contains("error"));
}

TEST_CASE("DebugBundleCollector: extract_gcode_macro_names lists bare macro names, capped",
          "[debug-bundle][filament][macro-names]") {
    // The bundle strips printer.cfg, so this list is what says a macro exists.
    const std::pair<json, json> rows[] = {
        {{"gcode_macro A_CHANGE_FILAMENT", "gcode_macro _G28", "extruder", "toolhead",
          "gcode_button estop", "gcode_macro", "gcode_macro "},
         {"A_CHANGE_FILAMENT", "_G28"}},
        {{42, "gcode_macro KEPT", json::object()}, {"KEPT"}},
        {json::array(), json::array()},
        {json::object(), json::array()},
        {42, json::array()},
    };
    for (const auto& [objects, want] : rows) {
        CAPTURE(objects.dump());
        CHECK(helix::DebugBundleCollector::extract_gcode_macro_names(objects) == want);
    }

    json many = json::array();
    for (size_t i = 0; i < helix::DebugBundleCollector::kMaxGcodeMacroNames + 50; ++i) {
        many.push_back("gcode_macro M" + std::to_string(i));
    }
    const auto macros = helix::DebugBundleCollector::extract_gcode_macro_names(many);
    REQUIRE(macros.size() == helix::DebugBundleCollector::kMaxGcodeMacroNames);
    CHECK(macros[0] == "M0");
}

// printer.cfg + [include] tree [debug-bundle][printer-config]

TEST_CASE("DebugBundleCollector: parse_include_patterns finds Klipper includes",
          "[debug-bundle][printer-config]") {
    const std::string body = "[include mod/base.cfg]\r\n"
                             "[include  spaced.cfg ]\n"
                             "[include mod/*.cfg]\n"
                             "[printer]\n"
                             "kinematics: corexy\n"
                             "# [include commented.cfg]\n"
                             "  [include indented.cfg]\n"
                             "gcode: [include inline.cfg]\n"
                             "[include unterminated.cfg\n";

    auto pats = helix::DebugBundleCollector::parse_include_patterns(body);

    REQUIRE(pats.size() == 3);
    CHECK(pats[0] == "mod/base.cfg"); // trailing CR stripped
    CHECK(pats[1] == "spaced.cfg");   // surrounding whitespace trimmed
    CHECK(pats[2] == "mod/*.cfg");

    // A Klipper section header must start at column 0, so an indented or
    // commented "[include ...]" is an option continuation, not a section - and
    // treating one as an include would fetch files the printer never loads.
    for (const auto& p : pats) {
        CHECK(p != "commented.cfg");
        CHECK(p != "indented.cfg");
        CHECK(p != "inline.cfg");
        CHECK(p != "unterminated.cfg");
    }
}

TEST_CASE("DebugBundleCollector: resolve_include_pattern matches like Klipper, from the includer",
          "[debug-bundle][printer-config]") {
    const std::vector<std::string> files = {"printer.cfg",          "mod/base.cfg",
                                            "mod/ifs.cfg",          "mod/sub/deep.cfg",
                                            "mod/sub/x/deeper.cfg", "mod/notcfg.txt"};
    struct Row {
        const char* pattern;
        const char* from;
        std::vector<std::string> want;
    };
    const Row rows[] = {
        {"printer.cfg", "printer.cfg", {"printer.cfg"}},
        {"./printer.cfg", "printer.cfg", {"printer.cfg"}},
        {"*.cfg", "printer.cfg", {"printer.cfg"}},
        {"mod/*.cfg", "printer.cfg", {"mod/base.cfg", "mod/ifs.cfg"}},
        {"mod/?ase.cfg", "printer.cfg", {"mod/base.cfg"}},
        {"mod/**/*.cfg",
         "printer.cfg",
         {"mod/base.cfg", "mod/ifs.cfg", "mod/sub/deep.cfg", "mod/sub/x/deeper.cfg"}},
        {"mod/**.cfg", "printer.cfg", {"mod/base.cfg", "mod/ifs.cfg"}},
        {"ifs.cfg", "mod/base.cfg", {"mod/ifs.cfg"}},
        {"other.cfg", "printer.cfg", {}},
    };
    for (const auto& r : rows) {
        CAPTURE(r.pattern, r.from);
        CHECK(helix::DebugBundleCollector::resolve_include_pattern(r.pattern, r.from, files) ==
              r.want);
    }
}

TEST_CASE("DebugBundleCollector: config bodies sanitize per line, not whole-file",
          "[debug-bundle][printer-config][sanitize]") {
    // A whole printer.cfg exceeds sanitize_value()'s 4 KB guard, which would
    // return [REDACTED_LONG_VALUE] for the entire file. sanitize_text_block()
    // is what keeps the config readable while still redacting the secrets that
    // actually turn up in one.
    std::string body = "[printer]\nkinematics: corexy\n"
                       "[gcode_macro NOTIFY]\n"
                       "gcode: RUN_SHELL_COMMAND CMD=curl https://api.telegram.org/bot123/send\n"
                       "[spoolman]\nserver: http://user:hunter2@spool.local:7912\n"
                       "# owner: someone@example.com\n";
    body += std::string(5000, 'x'); // push the file past the 4 KB guard
    body += "\n";

    const std::string clean = helix::DebugBundleCollector::sanitize_text_block(body);

    // Structure survives - the whole file was NOT collapsed to one marker.
    CHECK(clean.find("kinematics: corexy") != std::string::npos);
    CHECK(clean.find("[gcode_macro NOTIFY]") != std::string::npos);

    // Secrets do not.
    CHECK(clean.find("api.telegram.org/bot123") == std::string::npos);
    CHECK(clean.find("hunter2") == std::string::npos);
    CHECK(clean.find("someone@example.com") == std::string::npos);
    CHECK(clean.find("[REDACTED_CREDENTIALS]") != std::string::npos);
    CHECK(clean.find("[REDACTED_EMAIL]") != std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_report_txt reads and sanitizes the report",
                 "[debug-bundle][crash][privacy]") {
    CHECK(helix::DebugBundleCollector::collect_crash_report_txt(temp_dir_.string()).empty());

    write_file("crash_report.txt", "=== HelixScreen Crash Report ===\nSignal: 11 (SIGSEGV)\n"
                                   "wlan0 mac=aa:bb:cc:dd:ee:ff\n");
    const auto result = helix::DebugBundleCollector::collect_crash_report_txt(temp_dir_.string());
    INFO("result=" << result);
    CHECK(result.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    CHECK(result.find("[REDACTED_MAC]") != std::string::npos);
    CHECK(result.find("SIGSEGV") != std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_device_id hashes the telemetry device id",
                 "[debug-bundle]") {
    const std::string device_file = (temp_dir_ / "telemetry_device.json").string();
    CHECK(helix::DebugBundleCollector::collect_device_id(device_file).empty());

    write_file("telemetry_device.json",
               json{{"uuid", "550e8400-e29b-41d4-a716-446655440000"}, {"salt", "random_salt_value"}}
                   .dump());
    auto result = helix::DebugBundleCollector::collect_device_id(device_file);
    REQUIRE_FALSE(result.empty());
    CHECK(result.find("550e8400") == std::string::npos); // never the raw UUID
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_log_tail_from_paths tails the first file present",
                 "[debug-bundle][log]") {
    const std::string missing = (temp_dir_ / "nonexistent.log").string();
    CHECK(helix::DebugBundleCollector::collect_log_tail_from_paths({missing}, 10).empty());

    std::string lines;
    for (int i = 1; i <= 10; i++) {
        lines += "test log line " + std::to_string(i) + "\n";
    }
    write_file("helix.log", lines);
    const auto result = helix::DebugBundleCollector::collect_log_tail_from_paths(
        {missing, (temp_dir_ / "helix.log").string()}, 5);
    CHECK(result.find("test log line 10") != std::string::npos);
    CHECK(result.find("test log line 6") != std::string::npos);
    CHECK(result.find("test log line 5") == std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_txt sanitizes what it returns",
                 "[debug-bundle][privacy]") {
    write_file("crash.txt", "{\"signal\":11,\"iface\":\"wlan0\",\"mac\":\"aa:bb:cc:dd:ee:ff\"}\n");

    auto result = helix::DebugBundleCollector::collect_crash_txt(temp_dir_.string());

    REQUIRE_FALSE(result.empty());
    INFO("result=" << result);
    REQUIRE(result.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    REQUIRE(result.find("[REDACTED_MAC]") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: the watchdog's OOM report leaves crash_txt for its own field",
          "[debug-bundle][oom_kill]") {
    std::string crash_txt = "signal:9\n"
                            "name:SIGKILL\n"
                            "timestamp:1797030013\n"
                            "kill_cause:oom_kill_on_system\n"
                            "kill_oom_report:[ 1530.1] kthreadd invoked oom-killer: order=0\n"
                            "kill_oom_report:[ 1530.2] Out of memory: Killed process 1708\n";
    const auto report = helix::DebugBundleCollector::take_kill_oom_report(crash_txt);
    REQUIRE(report.size() == 2);
    CHECK(report[0] == "[ 1530.1] kthreadd invoked oom-killer: order=0");
    CHECK(report[1] == "[ 1530.2] Out of memory: Killed process 1708");
    CHECK(crash_txt == "signal:9\nname:SIGKILL\ntimestamp:1797030013\n"
                       "kill_cause:oom_kill_on_system\n");
    CHECK(helix::DebugBundleCollector::crash_record_epoch(crash_txt) == 1797030013);

    std::string plain = "signal:11\nname:SIGSEGV\n";
    CHECK(helix::DebugBundleCollector::take_kill_oom_report(plain).empty());
    CHECK(plain == "signal:11\nname:SIGSEGV\n");
    CHECK(helix::DebugBundleCollector::crash_record_epoch(plain) == -1);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: the crash record is chosen by rotation, not its clock",
                 "[debug-bundle][oom_kill]") {
    // A board without an RTC stamps a crash before NTP with its boot-time clock, so the
    // newest record can carry the oldest stamp.
    write_file("crash_1.txt", "signal:9\nname:SIGKILL\ntimestamp:1797030013\n");
    write_file("crash_2.txt", "signal:6\nname:SIGABRT\ntimestamp:1797039999\n");
    CHECK(helix::DebugBundleCollector::find_crash_txt(temp_dir_.string()).find("SIGKILL") !=
          std::string::npos);
    write_file("crash.txt", "signal:11\nname:SIGSEGV\ntimestamp:1600000000\n");
    CHECK(helix::DebugBundleCollector::find_crash_txt(temp_dir_.string()).find("SIGSEGV") !=
          std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: a bundle carries the last freeze report, sanitized",
                 "[debug-bundle][freeze]") {
    helix::ScopedEnv config_dir("HELIX_CONFIG_DIR", temp_dir_.c_str());
    REQUIRE(helix::freeze_report::path() == (temp_dir_ / "freeze_report.txt").string());
    CHECK_FALSE(helix::DebugBundleCollector::collect().contains("freeze_report"));

    helix::freeze_report::Freeze freeze;
    freeze.what = "main loop stopped";
    freeze.stalled_ms = 20001;
    freeze.log_tail = "link to aa:bb:cc:dd:ee:ff up";
    REQUIRE(helix::freeze_report::save(freeze));

    const auto bundle = helix::DebugBundleCollector::collect();
    REQUIRE(bundle.contains("freeze_report"));
    const auto text = bundle["freeze_report"].get<std::string>();
    CHECK(text.find("main loop stopped for 20001 ms") != std::string::npos);
    CHECK(text.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
}

namespace {

// A fully-populated, everything-works baseline. Individual tests flip one field
// so a failure names the field that broke rather than the whole struct.
helix::UpdateDiagnostics healthy_diag() {
    helix::UpdateDiagnostics d;
    d.install_root = "/opt/helixscreen";
    d.install_parent_writable = true;
    d.install_root_writable = true;
    d.self_update_supported = true;
    d.externally_managed = false;
    d.channel = "stable";
    d.r2_base_url = "https://releases.helixscreen.org";
    d.last_check_status = "up_to_date";
    d.platform_asset_name = "helixscreen-pi32.zip";
    return d;
}

} // namespace

// The three writability/support fields and the policy flag reach the bundle as
// they are, because WHICH route is open is the diagnostic. Suppression comes from
// the support answer or the firmware flag alone; the bundle field and the subject
// the XML binds to are the same function (compute_update_install_suppressed).
TEST_CASE("DebugBundleCollector: build_update_info reports each install shape distinctly",
          "[debug-bundle][update]") {
    struct Row {
        const char* name;
        bool parent_writable;
        bool root_writable;
        bool supported;
        bool managed;
        bool suppressed;
    };
    const Row rows[] = {
        {"healthy", true, true, true, false, false},
        // Neither writable nor escalatable: a read-only rootfs
        {"read-only tree", false, false, false, false, true},
        // Standalone display: /opt is root-owned but install.sh replaces the
        // service-owned root in place
        {"in-place updatable", false, true, true, false, false},
        // Supported through root escalation alone, which the shipped systemd
        // unit (NoNewPrivileges=true) blocks
        {"sudo only", false, false, true, false, false},
        // HELIX_DISABLE_AUTO_UPDATES: policy, not physics
        {"firmware managed", true, true, true, true, true},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto d = healthy_diag();
            d.install_parent_writable = r.parent_writable;
            d.install_root_writable = r.root_writable;
            d.self_update_supported = r.supported;
            d.externally_managed = r.managed;

            json upd = helix::DebugBundleCollector::build_update_info(d);

            CHECK(upd["install_parent_writable"].get<bool>() == r.parent_writable);
            CHECK(upd["install_root_writable"].get<bool>() == r.root_writable);
            CHECK(upd["self_update_supported"].get<bool>() == r.supported);
            CHECK(upd["externally_managed"].get<bool>() == r.managed);
            CHECK(upd["suppressed"].get<bool>() == r.suppressed);
        }
    }

    SECTION("the healthy record carries every field, and no empty optional ones") {
        json upd = helix::DebugBundleCollector::build_update_info(healthy_diag());
        CHECK(upd["install_root"].get<std::string>() == "/opt/helixscreen");
        CHECK(upd["channel"].get<std::string>() == "stable");
        CHECK(upd["r2_base_url"].get<std::string>() == "https://releases.helixscreen.org");
        CHECK(upd["last_check_status"].get<std::string>() == "up_to_date");
        CHECK(upd["platform_asset_name"].get<std::string>() == "helixscreen-pi32.zip");
        // An empty "available_version" would read like a failed lookup
        CHECK_FALSE(upd.contains("available_version"));
        CHECK_FALSE(upd.contains("last_check_error"));
    }
}

TEST_CASE("DebugBundleCollector: build_update_info carries the error, scrubbed, and says unknown",
          "[debug-bundle][update][privacy]") {
    auto d = healthy_diag();
    d.last_check_status = "error";
    d.available_version = "0.99.107";
    d.last_check_error = "HTTP 403 from manifest";
    // A self-hosted mirror can carry basic-auth credentials in the URL.
    d.r2_base_url = "https://deploy:hunter2@mirror.example.com/releases";
    d.install_root = "/home/pi/helixscreen";

    json upd = helix::DebugBundleCollector::build_update_info(d);
    CHECK(upd["last_check_status"] == "error");
    CHECK(upd["available_version"] == "0.99.107");
    CHECK(upd["last_check_error"] == "HTTP 403 from manifest");
    const auto url = upd["r2_base_url"].get<std::string>();
    CHECK(url.find("hunter2") == std::string::npos);
    CHECK(url.find("[REDACTED_CREDENTIALS]") != std::string::npos);
    // Which root the install lives under is the point of the field.
    CHECK(upd["install_root"] == "/home/pi/helixscreen");

    // An empty snapshot means UpdateChecker::init() never ran.
    d.channel.clear();
    d.r2_base_url.clear();
    upd = helix::DebugBundleCollector::build_update_info(d);
    CHECK(upd["channel"] == "unknown");
    CHECK(upd["r2_base_url"] == "unknown");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "DebugBundleCollector: the update section is the live state, from init() on",
                 "[debug-bundle][update]") {
    auto* config = helix::Config::get_instance();
    auto& checker = UpdateChecker::instance();
    // Cycle the singleton down so only the init() below can have filled the snapshot.
    checker.init();
    checker.shutdown();
    REQUIRE(checker.config_snapshot().channel.empty());
    checker.init(); // no check_for_updates(): most bundles come from a device that never checked

    const auto snap = checker.config_snapshot();
    REQUIRE_FALSE(snap.channel.empty());
    REQUIRE_FALSE(snap.r2_base_url.empty());

    json upd = helix::DebugBundleCollector::collect_update_info();
    for (const char* key :
         {"install_root", "install_parent_writable", "self_update_supported", "externally_managed",
          "suppressed", "channel", "r2_base_url", "last_check_status", "platform_asset_name"}) {
        INFO("missing key: " << key);
        REQUIRE(upd.contains(key));
    }
    CHECK(upd["install_parent_writable"] ==
          compute_self_update_supported(app_get_install_root(), /*can_escalate=*/false));
    CHECK(upd["self_update_supported"] == self_update_supported());
    // A writable parent implies support; escalation covers some layouts without it.
    if (upd["install_parent_writable"].get<bool>()) {
        CHECK(upd["self_update_supported"].get<bool>());
    }
    CHECK(upd["externally_managed"] == updates_externally_managed());
    CHECK(upd["suppressed"] == update_install_suppressed());
    CHECK(upd["platform_asset_name"] == UpdateChecker::platform_asset_name());
    CHECK(upd["channel"] == snap.channel);
    CHECK(snap.channel == UpdateChecker::channel_name(checker.get_channel()));
    // The effective URL: default applied and normalized, never "unknown".
    CHECK(upd["r2_base_url"] == snap.r2_base_url);
    CHECK(snap.r2_base_url != "unknown");
    CHECK(snap.r2_base_url.back() != '/');
    const auto status = upd["last_check_status"].get<std::string>();
    CHECK((status == "idle" || status == "checking" || status == "update_available" ||
           status == "up_to_date" || status == "error"));

    config->set<int>("/update/channel", 1);
    checker.refresh_config_snapshot();
    CHECK(checker.config_snapshot().channel == "beta");
    config->set<int>("/update/channel", 2);
    checker.refresh_config_snapshot();
    CHECK(helix::DebugBundleCollector::collect_update_info()["channel"] == "dev");

    // The snapshot lives on the singleton, which the fixture does not reset.
    config->set<int>("/update/channel", 0);
    checker.refresh_config_snapshot();
}

TEST_CASE_METHOD(HelixTestFixture, "UpdateChecker: settings.json r2_url is ignored",
                 "[debug-bundle][update]") {
    // Point the state dir at scratch so a real /var/lib/helixscreen on the
    // developer machine cannot feed the trusted update_urls.json lookup.
    helix::test::ScopedUpdateUrls urls("helix_r2");
    REQUIRE(UpdateChecker::effective_r2_base_url() ==
            std::string(UpdateChecker::kDefaultR2BaseUrl));

    auto* config = helix::Config::get_instance();
    // The base URL is root-owned authority; a settings.json copy is ignored.
    config->set<std::string>("/update/r2_url", "https://mirror.example.com/rel///");
    REQUIRE(UpdateChecker::effective_r2_base_url() ==
            std::string(UpdateChecker::kDefaultR2BaseUrl));
}

// condense_klipper_log — repeating-shape collapse

namespace {

int count_lines_with(const std::string& hay, const std::string& needle) {
    int n = 0;
    std::istringstream st(hay);
    std::string l;
    while (std::getline(st, l)) {
        if (l.find(needle) != std::string::npos)
            ++n;
    }
    return n;
}

int line_count(const std::string& s) {
    if (s.empty())
        return 0;
    return 1 + static_cast<int>(std::count(s.begin(), s.end(), '\n'));
}

/// Klipper's per-second Stats line: the noise the first implementation targeted.
std::string stats_lines(int n, int t0 = 0) {
    std::string s;
    for (int i = 0; i < n; ++i)
        s += "Stats " + std::to_string(t0 + i) + ".0: sysload=0.5 print_stall=7\n";
    return s;
}

/// ZMOD's 4-line toolhead parameter dump: the noise it MISSED, which is what
/// made the shipped payload reach less far than the raw tail it replaced.
std::string toolhead_spam(int n) {
    std::string s;
    for (int i = 0; i < n; ++i) {
        s += "toolhead: max_velocity: 600.000000\n";
        s += "max_accel: " + std::string(i % 2 ? "10000" : "5000") + ".000000\n";
        s += "minimum_cruise_ratio: 0.500000\n";
        s += "square_corner_velocity: 9.000000\n";
    }
    return s;
}

} // namespace

TEST_CASE("DebugBundleCollector: condense_klipper_log collapses NON-Stats periodic noise",
          "[debug-bundle][klippy]") {
    // Regression: the first implementation special-cased the "Stats " prefix, so
    // ZMOD's toolhead dump (7916 repetitions on a real AD5X log) passed through
    // untouched and crowded the events out of the shipped payload.
    std::string raw = toolhead_spam(2000) + "Setting active filament T2\n" +
                      "MCU 'mcu' shutdown: Timer too close\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "Timer too close") == 1);
    REQUIRE(count_lines_with(out, "Setting active filament") == 1);
    // 8000 spam lines in; the collapse must cut them down hard.
    REQUIRE(count_lines_with(out, "max_velocity") <= 240);
    REQUIRE(line_count(out) < 1000);
}

TEST_CASE("DebugBundleCollector: condense_klipper_log collapses serial chatter with varying bytes",
          "[debug-bundle][klippy]") {
    // A Creality CFS logs every RS-485 poll with its payload, as hex tokens and
    // as a Python bytes literal. The bytes change every poll, so only folding
    // hex and bytes payloads makes these lines one shape.
    std::string raw;
    for (int i = 0; i < 2000; ++i) {
        const std::string hx = fmt::format("{:x}", i % 256);
        const char printable = static_cast<char>('(' + i % 40);
        raw += "[INFO] 2026-10-20 10:12:18,798 [root] [reactor:invoke:53] "
               "cmd_485_send_data_with_response params: 0xf7 0x1 0x" +
               hx + " 0x0 0xa 0x1a 0x28\n";
        raw += "[WARNING] 2026-10-20 10:12:22,827 [root] [threading:run:910] Serial_485: got "
               "{'#msgid': 9, '#msg': b'\\xf7\\x01\\t\\x" +
               hx + std::string(1, printable) + "\\x00', '#name': '#unknown'}\n";
    }
    raw += "!! {\"code\":\"key852\", \"msg\":\"check extruder filament sensor\"}\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "key852") == 1);
    REQUIRE(count_lines_with(out, "cmd_485_send_data_with_response") <= 40 + 200);
    REQUIRE(count_lines_with(out, "Serial_485: got") <= 40 + 200);
}

TEST_CASE("DebugBundleCollector: condense_klipper_log keeps rare lines and recent repeats",
          "[debug-bundle][klippy]") {
    SECTION("a shape under the threshold is kept in full") {
        std::string raw = stats_lines(10);
        auto out = helix::DebugBundleCollector::condense_klipper_log(raw, /*max_repeats=*/40,
                                                                     /*tail_lines=*/0);
        REQUIRE(count_lines_with(out, "Stats ") == 10);
    }

    SECTION("over the threshold, the MOST RECENT occurrences survive") {
        std::string raw = stats_lines(100) + "event\n";
        auto out = helix::DebugBundleCollector::condense_klipper_log(raw, /*max_repeats=*/10,
                                                                     /*tail_lines=*/0);
        REQUIRE(count_lines_with(out, "Stats ") == 10);
        REQUIRE(out.find("Stats 99.0") != std::string::npos); // newest kept
        REQUIRE(out.find("Stats 89.0") == std::string::npos); // 11th-newest dropped
    }

    SECTION("original order is preserved") {
        std::string raw =
            stats_lines(50) + "FIRST EVENT\n" + stats_lines(50, 100) + "SECOND EVENT\n";
        auto out = helix::DebugBundleCollector::condense_klipper_log(raw, /*max_repeats=*/5,
                                                                     /*tail_lines=*/0);
        auto a = out.find("FIRST EVENT");
        auto b = out.find("SECOND EVENT");
        REQUIRE(a != std::string::npos);
        REQUIRE(b != std::string::npos);
        REQUIRE(a < b);
    }
}

TEST_CASE("DebugBundleCollector: condense_klipper_log ships the tail verbatim",
          "[debug-bundle][klippy]") {
    // The shutdown dump lives in the last lines and must never be thinned, even
    // though it repeats shapes heavily (81 identical is_shutdown lines on a real
    // AD5X log).
    std::string raw = stats_lines(500);
    for (int i = 0; i < 50; ++i)
        raw += "Receive: " + std::to_string(i) + " is_shutdown static_string_id=Timer too close\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw, /*max_repeats=*/5,
                                                                 /*tail_lines=*/50);

    REQUIRE(count_lines_with(out, "is_shutdown") == 50);
}

TEST_CASE("DebugBundleCollector: condense_klipper_log handles degenerate input",
          "[debug-bundle][klippy]") {
    REQUIRE(helix::DebugBundleCollector::condense_klipper_log("").empty());

    // No repetition at all: passed through intact.
    std::string events = "Extract filament 3 with length 90\nUnlocking filament 3";
    REQUIRE(helix::DebugBundleCollector::condense_klipper_log(events) == events);

    // max_repeats=0 with no verbatim tail drops every repeating shape.
    REQUIRE(helix::DebugBundleCollector::condense_klipper_log(stats_lines(20), 0, 0).empty());

    // tail_lines larger than the input keeps everything.
    auto all = helix::DebugBundleCollector::condense_klipper_log(stats_lines(5), 1, 999);
    REQUIRE(count_lines_with(all, "Stats ") == 5);
}

TEST_CASE("DebugBundleCollector: log_tail ships the whole ring, not the 2000-line floor",
          "[debug-bundle][klippy]") {
    struct Row {
        int requested;
        int ring;
        int want;
    };
    const Row rows[] = {
        {0, 7568, 7568},      {0, 20000, 20000},
        {0, 2000, 2000},      {0, 0, 2000},   // no ring installed: a bound, never unbounded
        {-1, 0, 2000},        {50, 7568, 50}, // an explicit request wins in both directions
        {30000, 7568, 30000},
    };
    for (const Row& r : rows) {
        CAPTURE(r.requested, r.ring);
        CHECK(helix::DebugBundleCollector::resolve_log_tail_lines(r.requested, r.ring) == r.want);
    }
}

namespace {

using LFE = helix::DebugBundleCollector::LogFileEntry;

/// Verbatim from a live Raspberry Pi's /server/files/list?root=logs. Note
/// crowsnest.log.2026-08-11 (940 KB) is NEWER than every klippy rotation.
std::vector<LFE> pi_logs_root() {
    return {
        {"moonraker.log", 5800, 1786499650.12},
        {"crowsnest.log.2026-08-11", 940700, 1786420807.17},
        {"crowsnest.log.2026-08-10", 940700, 1786334411.19},
        {"moonraker.log.2026-08-09", 6048, 1786312964.48},
        {"moonraker.log.2026-08-08", 5923, 1786212464.31},
        {"mainsail-access.log", 0, 1785988807.40},
        {"crowsnest.log", 940700, 1781891605.91},
        {"klippy.log", 2604, 1781891557.42},
        {"klippy.log.2026-06-08", 2604, 1780931356.03},
        {"klippy.log.2026-05-22", 2604, 1779449296.39},
    };
}

/// Verbatim from a live AD5M — same family as Vger1700's AD5X. The klippy log is
/// printer.log here, rotations carry an hour suffix, and nested mod/ files exist.
std::vector<LFE> ad5m_logs_root() {
    return {
        {"moonraker.log", 4674, 1786499650.14},
        {"moonraker.log.2026-08-11", 6634, 1786434810.86},
        {"moonraker.log.2026-08-10", 23304, 1786373729.02},
        {"printer.log", 187010, 1786369835.39},
        {"boot.log", 3335, 1786369831.22},
        {"mod/init.log", 6960, 1786369118.39},
        {"printer.log.2026-06-13_15", 180687, 1781379596.73},
        {"mod/init.log.1", 7082, 1781379419.38},
        {"printer.log.2026-06-12_12", 95071, 1781282495.09},
        {"printer.log.2026-05-21_14", 7961683, 1779386713.19},
    };
}

const std::vector<std::string> kKlippyStems = {"klippy.log", "printer.log"};
const std::vector<std::string> kMoonrakerStems = {"moonraker.log"};

} // namespace

TEST_CASE("DebugBundleCollector: pick_rotated_sibling finds the crash's real log",
          "[debug-bundle][klippy]") {
    struct Row {
        const char* name;
        std::vector<LFE> files;
        std::vector<std::string> stems;
        const char* want;
    };
    const Row rows[] = {
        // A webcam log days newer than any klippy rotation is not the crash's log.
        {"Pi klippy", pi_logs_root(), kKlippyStems, "klippy.log.2026-06-08"},
        {"Pi moonraker", pi_logs_root(), kMoonrakerStems, "moonraker.log.2026-08-09"},
        // Klippy's log is printer.log here, with an hour suffix
        {"AD5M klippy", ad5m_logs_root(), kKlippyStems, "printer.log.2026-06-13_15"},
        {"AD5M moonraker", ad5m_logs_root(), kMoonrakerStems, "moonraker.log.2026-08-11"},
        {"never the active file", {{"moonraker.log", 999999, 9999999999.0}}, kMoonrakerStems, ""},
        {"never a nested path", {{"mod/printer.log.1", 9999, 9999999999.0}}, kKlippyStems, ""},
        {"never another daemon's",
         {{"crowsnest.log.2026-08-11", 940700, 9999999999.0},
          {"mainsail-error.log.1", 10, 9999999999.0}},
         kKlippyStems,
         ""},
        {"numeric suffixes, newest first",
         {{"moonraker.log", 100, 500.0},
          {"moonraker.log.1", 100, 400.0},
          {"moonraker.log.2", 100, 300.0}},
         kMoonrakerStems,
         "moonraker.log.1"},
        {"a stem does not bleed into a longer name",
         {{"printer.log_backup.1", 500, 9999999999.0},
          {"printer.logger.2", 500, 9999999999.0},
          {"printer.log.2026-01-01", 500, 100.0}},
         kKlippyStems,
         "printer.log.2026-01-01"},
        {"empty listing", {}, kKlippyStems, ""},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        CHECK(helix::DebugBundleCollector::pick_rotated_sibling(r.files, r.stems) == r.want);
    }
}

TEST_CASE("DebugBundleCollector: condense threshold preserves EVERY proc_stats shutdown block",
          "[debug-bundle][klippy]") {
    // moonraker.log dumps ~30 host-CPU samples on each Klippy shutdown, and shutdowns come
    // in clusters: Klipper's repeat threshold would thin the first block, the incident.
    auto proc_stats_block = [](int base) {
        std::string s;
        for (int i = 0; i < 30; ++i)
            s += "System Time: " + std::to_string(base + i) + ".05, Usage: 4.1%, Memory: None\n";
        return s;
    };
    const std::string raw = proc_stats_block(1786462400) + "Klippy has shutdown\n" +
                            std::string(120, 'x') + "\n" + proc_stats_block(1786462600) +
                            "Klippy has shutdown\n";

    const auto out = helix::DebugBundleCollector::condense_klipper_log(
        raw, helix::DebugBundleCollector::kMoonrakerCondenseMaxRepeats, /*tail_lines=*/0);
    CHECK(count_lines_with(out, "System Time: 17864624") == 30);
    CHECK(count_lines_with(out, "System Time: 17864626") == 30);
}

// condense_klipper_log — Klipper config-dump elision

namespace {

/// Klipper's startup config dump (configfile.py log_config): the whole printer
/// config bracketed by a header line and a 23-'=' terminator. Every line is a
/// distinct shape, so shape-collapse keeps all of them.
std::string config_dump(int body_lines, bool with_header = true) {
    std::string s;
    if (with_header)
        s += "===== Config file =====\n";
    for (int i = 0; i < body_lines; ++i)
        s += "cfg_key_" + std::to_string(i) + " = value_" + std::to_string(i) + "\n";
    s += "=======================\n";
    return s;
}

} // namespace

TEST_CASE("DebugBundleCollector: condense_klipper_log elides every config dump in the window",
          "[debug-bundle][klippy]") {
    // Two restarts inside one window: a head-truncated dump followed by a
    // complete one. Both must go, and the event between them must survive.
    std::string raw = config_dump(6666, /*with_header=*/false) +
                      "MCU 'mcu' shutdown: Timer too close\n" + config_dump(400) +
                      "mcu 'mcu': Starting serial\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "cfg_key_") == 0);
    REQUIRE(count_lines_with(out, "Timer too close") == 1);
    REQUIRE(count_lines_with(out, "Starting serial") == 1);
    REQUIRE(count_lines_with(out, "config dump") == 2);
}

TEST_CASE("DebugBundleCollector: config-dump elision does not eat unrelated content",
          "[debug-bundle][klippy]") {
    const std::string event = "MCU 'mcu' shutdown: Timer too close";
    const std::string rule = "=======================\nafter\n";
    struct Row {
        const char* name;
        std::string raw;
        std::vector<std::string> kept;
    };
    const Row rows[] = {
        // Klipper's dump holds no runtime "Stats " line, so this rule is not its terminator.
        {"a terminator after runtime output",
         stats_lines(30) + event + "\n" + rule,
         {event, "after"}},
        // The head-truncated rule drops everything before it, so only near the start.
        {"a terminator deep in the window",
         stats_lines(6000) + event + "\n" + rule,
         {event, "after"}},
        // Dropping to end of input would discard where the shutdown lives.
        {"a header with no terminator",
         event + "\n===== Config file =====\ncfg = 1\n",
         {event, "cfg = 1"}},
        {"a shorter '=' run", "==========\nreal event\n", {"==========", "real event"}},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto out = helix::DebugBundleCollector::condense_klipper_log(r.raw);
        for (const auto& line : r.kept) {
            CHECK(count_lines_with(out, line) == 1);
        }
        CHECK(count_lines_with(out, "config dump") == 0);
    }
}

TEST_CASE("DebugBundleCollector: sanitize_json drops a subtree past the depth limit",
          "[debug-bundle]") {
    json deep = {{"leaf", "user@example.com"}};
    for (int i = 0; i < 40; ++i)
        deep = json{{"n", deep}};

    const std::string out = helix::DebugBundleCollector::sanitize_json(deep).dump();
    CHECK(out.find("user@example.com") == std::string::npos);
    CHECK(out.find("[REDACTED]") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: the bundle names the board as platform_model", "[debug-bundle]") {
    const auto* mips = helix::platform::find("mips");
    const auto* pi = helix::platform::find("pi");
    REQUIRE(mips != nullptr);
    REQUIRE(pi != nullptr);

    using helix::board::Board;
    CHECK(helix::DebugBundleCollector::platform_model_for(mips, Board::Creator5) ==
          "FlashForge Creator 5");
    CHECK(helix::DebugBundleCollector::platform_model_for(mips, Board::K1) == "Creality K1");
    CHECK(helix::DebugBundleCollector::platform_model_for(pi, Board::Generic).empty());
    CHECK(helix::DebugBundleCollector::platform_model_for(nullptr, Board::Generic).empty());
    CHECK(helix::DebugBundleCollector::platform_model_for(
              helix::platform::find("ad5m"), Board::Ad5m) == "FlashForge Adventurer 5M");
    const auto* armv7 = helix::platform::find("armv7");
    REQUIRE(armv7 != nullptr);
    CHECK(helix::DebugBundleCollector::platform_model_for(armv7, Board::Cc1) ==
          "Elegoo Centauri Carbon");
    CHECK(helix::DebugBundleCollector::platform_model_for(armv7, Board::Ad5m) ==
          "FlashForge Adventurer 5M");
}

TEST_CASE("DebugBundleCollector: kernel_log keeps kill and crash lines only", "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::string text =
        "[    1.000000] Booting Linux on physical CPU 0x0\n"
        "[  100.000000] usb 1-1: new high-speed USB device number 2\n"
        "[ 5000.100000] python3 invoked oom-killer: gfp_mask=0x100cca, order=0\n"
        "[ 5000.200000] Out of memory: Killed process 812 (python3) total-vm:200000kB\n"
        "[ 5000.300000] oom_reaper: reaped process 812 (python3), now anon-rss:0kB\n"
        "[ 6000.000000] helix-screen[901]: segfault at 0 ip 00400000 sp 7fff0000 error 4\n"
        "[ 6001.000000] eth0: link up, 100Mbps\n";

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    CHECK(section["source"] == "dmesg");
    REQUIRE(section["lines"].size() == 4);
    CHECK(section["matched"] == 4);
    CHECK(section["truncated"] == false);
    for (const auto& l : section["lines"]) {
        const std::string s = l.get<std::string>();
        CHECK(s.find("Booting") == std::string::npos);
        CHECK(s.find("usb 1-1") == std::string::npos);
        CHECK(s.find("link up") == std::string::npos);
    }
    CHECK(section["lines"][1].get<std::string>().find("Killed process 812") != std::string::npos);
    CHECK(section["lines"][3].get<std::string>().find("segfault") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log recognizes each kill and fault spelling",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    CHECK(
        DebugBundleCollector::is_kernel_kill_line("Memory cgroup out of memory: Killed process 5"));
    CHECK(DebugBundleCollector::is_kernel_kill_line(
        "oom-kill:constraint=CONSTRAINT_NONE,task=python3,pid=812"));
    CHECK(DebugBundleCollector::is_kernel_kill_line("traps: a[1] general protection fault ip:1"));
    CHECK(DebugBundleCollector::is_kernel_kill_line(
        "do_page_fault(): sending SIGSEGV to python3 for invalid read access"));
    CHECK(DebugBundleCollector::is_kernel_kill_line("python3[3]: unhandled level 2 translation "
                                                    "fault (11) at 0x0"));
    CHECK(DebugBundleCollector::is_kernel_kill_line("Unhandled fault: page domain fault (0x01b)"));
    CHECK_FALSE(DebugBundleCollector::is_kernel_kill_line("mmc0: new high speed SDHC card"));
    CHECK_FALSE(DebugBundleCollector::is_kernel_kill_line(""));
}

TEST_CASE("DebugBundleCollector: kernel_log keeps only the newest lines up to its cap",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    std::string text;
    for (int i = 0; i < 50; ++i)
        text += "Out of memory: Killed process " + std::to_string(1000 + i) + " (x)\n";
    std::string padding;
    for (int i = 0; i < 400; ++i)
        padding += "word ";
    text += "segfault " + padding + "\n";

    const json capped = DebugBundleCollector::filter_kernel_log(text, "dmesg", 5);
    REQUIRE(capped["lines"].size() == 5);
    CHECK(capped["matched"] == 51);
    CHECK(capped["truncated"] == true);
    CHECK(capped["lines"][0].get<std::string>().find("1046") != std::string::npos);
    CHECK(capped["lines"][4].get<std::string>().size() ==
          DebugBundleCollector::kKernelLogMaxLineBytes);

    const json dflt = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    CHECK(dflt["lines"].size() == DebugBundleCollector::kKernelLogMaxLines);
}

namespace {

/// One line as dmesg prints it, with the kernel's since-boot stamp.
std::string kline(int sec, int usec, const std::string& msg) {
    std::string s = std::to_string(sec);
    while (s.size() < 5)
        s.insert(s.begin(), ' ');
    std::string u = std::to_string(usec);
    while (u.size() < 6)
        u.insert(u.begin(), '0');
    return "[" + s + "." + u + "] " + msg;
}

/// A row of an OOM report's task table: a process of @p name holding @p rss_pages.
std::string task_row(int pid, const std::string& name, int rss_pages) {
    std::ostringstream row;
    row << '[' << std::setw(6) << pid << "] " << std::setw(5) << 1000 << ' ' << std::setw(5) << pid
        << ' ' << std::setw(8) << 123456 << ' ' << std::setw(6) << rss_pages << ' ' << std::setw(10)
        << 123456 << ' ' << std::setw(8) << 0 << ' ' << std::setw(13) << 0 << ' ' << name;
    return row.str();
}

/// The kernel's OOM report for one kill on a 1 GB single-node box, as an arm64
/// Linux 6.x prints it, ending with the line that names the victim.
std::string oom_report(int at_s, const std::string& invoker, const std::string& driver_frame,
                       const std::vector<std::string>& task_rows, int victim_pid,
                       const std::string& victim_name) {
    std::string text;
    int usec = 100;
    const auto add = [&](const std::string& msg) { text += kline(at_s, usec += 7, msg) + "\n"; };
    add(invoker + " invoked oom-killer: gfp_mask=0x100cca(GFP_KERNEL|__GFP_COMP|"
                  "__GFP_NOMEMALLOC), order=3, oom_score_adj=0");
    add("CPU: 3 PID: 65 Comm: " + invoker + " Tainted: G           OE     6.1.63 #1");
    add("Hardware name: Snapmaker U1 (DT)");
    add("Workqueue: events_unbound drv_ioctl_event_helper");
    add("Call trace:");
    add(" dump_backtrace+0x0/0x1d0");
    add(" show_stack+0x18/0x70");
    add(" dump_stack+0xb4/0x100");
    add(" dump_header+0x48/0x25c");
    add(" out_of_memory+0x140/0x4c4");
    add(" __alloc_pages_slowpath+0x6dc/0xbb0");
    add(" kmalloc_order+0x54/0xb4");
    add(" " + driver_frame);
    add("Mem-Info:");
    add("active_anon:81234 inactive_anon:4567 isolated_anon:0");
    add(" active_file:12345 inactive_file:23456 isolated_file:0");
    add(" unevictable:0 dirty:123 writeback:0");
    add(" slab_reclaimable:23456 slab_unreclaimable:12345");
    add(" mapped:12345 shmem:456 pagetables:1234");
    add(" bounce:0 free:30123 free_pcp:123 free_cma:0");
    add("Node 0 active_anon:81234kB inactive_anon:4567kB active_file:12345kB "
        "inactive_file:23456kB unevictable:0kB isolated(anon):0kB isolated(file):0kB "
        "mapped:12345kB dirty:123kB writeback:0kB shmem:456kB writeback(tmp):0kB "
        "kernel_stack:2345kB pagetables:4936kB all_unreclaimable? no");
    add("Node 0 Normal free:118736kB min:13568kB low:16960kB high:20352kB "
        "reserved_high_atomic:0KB active_anon:81234kB inactive_anon:4567kB "
        "active_file:12345kB inactive_file:23456kB unevictable:0kB "
        "slab_reclaimable:23456kB slab_unreclaimable:12345kB");
    add("Free pages in per-order free lists: (number of chunks)");
    add("Node 0, zone   Normal: 12034 6789 2345 12 0 0 0 0 0 0 0");
    add("120340 total pagecache pages");
    add("0 pages in swap cache");
    add("Free swap  = 0kB");
    add("Total swap = 0kB");
    add("0 pages RAM protected");
    add("Tasks state (memory values in pages):");
    add("[  pid  ]   uid  tgid total_vm      rss pgtables_bytes swapents oom_score_adj name");
    for (const auto& row : task_rows)
        add(row);
    add("oom-kill:constraint=CONSTRAINT_NONE,nodemask=(null),cpuset=/,mems_allowed=0,global_oom,"
        "task_memcg=/user.slice/user-1000.slice/session-3.scope,task=" +
        victim_name + ",pid=" + std::to_string(victim_pid) + ",uid=1000");
    add("Out of memory: Killed process " + std::to_string(victim_pid) + " (" + victim_name +
        ") total-vm:812345kB, anon-rss:300123kB, file-rss:12345kB, shmem-rss:0kB, PGD:2345kB, "
        "oom_score_adj: 200");
    return text;
}

std::string join(const std::vector<std::string>& lines) {
    std::string all;
    for (const auto& l : lines)
        all += l + '\n';
    return all;
}

/// The number @p line opens with after @p from, 0 when it opens with no digit there.
size_t leading_number(const std::string& line, size_t from) {
    size_t value = 0;
    for (size_t i = from; i < line.size() && line[i] >= '0' && line[i] <= '9'; ++i)
        value = value * 10 + static_cast<size_t>(line[i] - '0');
    return value;
}

} // namespace

TEST_CASE("DebugBundleCollector: kernel_log reads whole OOM reports from dmesg",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    // A dmesg of our own on PATH, so the collector's own pipe reads the reports.
    const helix::test::ScopedTempDir scratch("helix_oom_dmesg");
    const std::string first =
        oom_report(164525, "kworker/u17:5", "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
                   {task_row(4086, "helix-screen", 75031), task_row(1453, "python3", 34250)}, 4086,
                   "helix-screen");
    const std::string second =
        oom_report(164563, "kworker/u17:5", "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
                   {task_row(1453, "python3", 34250)}, 1453, "python3");
    const std::string ring =
        kline(100, 0, "usb 1-1: new high-speed USB device number 2") + "\n" + first +
        kline(164525, 999000, "oom_reaper: reaped process 4086 (helix-screen), now anon-rss:0kB") +
        "\n" + kline(164563, 500000, "eth0: link up, 100Mbps") + "\n" + second +
        kline(999999, 0, "random: crng init done") + "\n";
    REQUIRE(helix::text_io::write_file(scratch.file("kernel.log"), ring));
    REQUIRE(helix::text_io::write_file(scratch.file("dmesg"),
                                       "#!/bin/sh\ncat \"" + scratch.file("kernel.log") + "\"\n"));
    fs::permissions(scratch.file("dmesg"), fs::perms::owner_exec, fs::perm_options::add);
    const char* old_path = std::getenv("PATH");
    const std::string shadowed_path = scratch.path() + ":" + (old_path ? old_path : "");
    helix::ScopedEnv path_env("PATH", shadowed_path.c_str());

    const json section = DebugBundleCollector::collect_kernel_log();

    REQUIRE(section["source"] == "dmesg");
    // The kill lines stand beside the reports.
    CHECK(section["lines"].size() == 7);
    CHECK(section["matched"] == 7);
    CHECK(section.value("reports_matched", 0) == 2);
    CHECK(section.value("reports_truncated", true) == false);
    REQUIRE(section["oom_reports"].size() == 2);
    const auto report = section["oom_reports"][0].get<std::vector<std::string>>();
    const std::string all = join(report);
    CHECK(report.size() == static_cast<size_t>(std::count(first.begin(), first.end(), '\n')));
    CHECK(section["oom_reports"][1].size() ==
          static_cast<size_t>(std::count(second.begin(), second.end(), '\n')));
    // Which allocation, from which driver, and who held the memory.
    CHECK(report[0].find("kworker/u17:5 invoked oom-killer") != std::string::npos);
    CHECK(all.find(" drm_atomic_commit+0x2a8/0x310 [rockchip_drm]") != std::string::npos);
    CHECK(all.find("Mem-Info:") != std::string::npos);
    CHECK(all.find(task_row(4086, "helix-screen", 75031)) != std::string::npos);
    CHECK(all.find("Out of memory: Killed process 4086 (helix-screen)") != std::string::npos);
    CHECK(section["oom_reports"][1].back().get<std::string>().find(
              "Out of memory: Killed process 1453 (python3)") != std::string::npos);

    // A memory cgroup's report is kept the same way.
    const std::string memcg =
        kline(5000, 100000, "python3 invoked oom-killer: gfp_mask=0x100cca, order=0") + "\n" +
        kline(5000, 100100, "memory: usage 307200kB, limit 307200kB, failcnt 12") + "\n" +
        kline(5000, 100135, task_row(812, "python3", 76800)) + "\n" +
        kline(5000, 100200, "Memory cgroup out of memory: Killed process 812 (python3)") + "\n" +
        kline(6000, 0, "eth0: link up, 100Mbps") + "\n";
    const json bounded = DebugBundleCollector::filter_kernel_log(memcg, "dmesg");
    REQUIRE(bounded["oom_reports"].size() == 1);
    CHECK(bounded["oom_reports"][0].size() == 4);
}

TEST_CASE("DebugBundleCollector: an oversized OOM report loses its middle but keeps its end",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    constexpr size_t cap = DebugBundleCollector::kKernelOomReportMaxLines;
    constexpr size_t reserve = DebugBundleCollector::kKernelOomReportTailReserve;
    const size_t rows = cap + 50;

    // Three closing lines (oom-kill:, 4.x "or sacrifice child", "Killed process").
    std::string text = kline(300, 0, "kworker invoked oom-killer: order=3") + "\n";
    for (size_t i = 0; i < rows; ++i)
        text += kline(300, static_cast<int>(i + 1), task_row(2000 + static_cast<int>(i), "p", 10)) +
                "\n";
    text += kline(301, 0, "oom-kill:constraint=CONSTRAINT_NONE,task=helix-screen,pid=4086") + "\n";
    text += kline(301, 1,
                  "Out of memory: Kill process 4086 (helix-screen) score 800 or "
                  "sacrifice child") +
            "\n";
    text += kline(301, 2, "Out of memory: Killed process 4086 (helix-screen)") + "\n";

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    REQUIRE(section["oom_reports"].size() == 1);
    const auto report = section["oom_reports"][0].get<std::vector<std::string>>();
    REQUIRE(report.size() == cap + 1 + reserve);
    CHECK(report.front().find("invoked oom-killer") != std::string::npos);
    CHECK(report[report.size() - 3].find("oom-kill:") != std::string::npos);
    CHECK(report[report.size() - 2].find("or sacrifice child") != std::string::npos);
    CHECK(report.back().find("Killed process 4086") != std::string::npos);
    // One note where the rows stop, saying how many are gone.
    const auto is_note = [](const std::string& l) { return l.rfind("[helix] ", 0) == 0; };
    const auto is_row = [](const std::string& l) {
        return l.find("]  1000 ") != std::string::npos;
    };
    const auto note = std::find_if(report.begin(), report.end(), is_note);
    REQUIRE(note != report.end());
    CHECK(std::count_if(report.begin(), report.end(), is_note) == 1);
    const size_t kept = static_cast<size_t>(std::count_if(report.begin(), note, is_row));
    CHECK(std::count_if(std::next(note), report.end(), is_row) == 0);
    CHECK(kept + leading_number(*note, std::string("[helix] ").size()) == rows);

    // Closing lines past the body cap cannot exceed the reserve.
    std::string flood = kline(400, 0, "kworker invoked oom-killer: order=3") + "\n";
    for (size_t i = 0; i < cap + 20; ++i)
        flood += kline(400, static_cast<int>(i + 1), "filler " + std::to_string(i)) + "\n";
    for (int i = 0; i < 10; ++i)
        flood +=
            kline(401, i, "oom-kill:constraint=CONSTRAINT_NONE,pid=" + std::to_string(i)) + "\n";
    const json flood_sec = DebugBundleCollector::filter_kernel_log(flood, "dmesg");
    REQUIRE(flood_sec["oom_reports"].size() == 1);
    const auto flood_rep = flood_sec["oom_reports"][0].get<std::vector<std::string>>();
    CHECK(std::count_if(flood_rep.begin(), flood_rep.end(), [](const std::string& l) {
              return l.find("oom-kill:") != std::string::npos;
          }) == static_cast<std::ptrdiff_t>(reserve));
    CHECK(flood_rep.size() <= cap + 2 + reserve);
}

TEST_CASE("DebugBundleCollector: kernel_log keeps our OOM kill and the newest others up to the cap",
          "[debug-bundle][2248][oom_kill]") {
    using helix::DebugBundleCollector;
    const size_t cap = DebugBundleCollector::kKernelOomReportMaxReports;
    struct Row {
        const char* name;
        const char* later_victim; // every report after the first
        bool cut_off;             // the log ends inside one more report
        const char* first;        // stamps of the first two reports kept
        const char* second;
    };
    const Row rows[] = {
        {"every kill ours: the newest", "helix-screen", true, "[ 1003.", "[ 1004."},
        {"ours first in a burst: kept", "python3", false, "[ 1000.", "[ 1003."},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        std::string text;
        for (size_t i = 0; i < cap + 2; ++i) {
            text +=
                oom_report(1000 + static_cast<int>(i), "kworker/0:1", "rx_submit+0x44/0x30c", {},
                           4000 + static_cast<int>(i), i == 0 ? "helix-screen" : r.later_victim);
        }
        if (r.cut_off) {
            text += kline(9000, 0, "kworker/0:1 invoked oom-killer: order=3") + "\n" +
                    kline(9000, 7, "Hardware name: Snapmaker U1 (DT)") + "\n";
        }

        const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
        const json& reports = section["oom_reports"];
        REQUIRE(reports.size() == cap);
        CHECK(section.value("reports_matched", 0) == cap + (r.cut_off ? 3 : 2));
        CHECK(section.value("reports_truncated", false) == true);
        CHECK(reports[0][0].get<std::string>().rfind(r.first, 0) == 0);
        CHECK(reports[1][0].get<std::string>().rfind(r.second, 0) == 0);
        const std::string last = join(reports[cap - 1].get<std::vector<std::string>>());
        CHECK(last.find(r.cut_off ? "Hardware name: Snapmaker U1 (DT)" : "Killed process") !=
              std::string::npos);
    }
}

TEST_CASE("DebugBundleCollector: kernel_log lines and OOM reports pass through the scrubber",
          "[debug-bundle][2248]") {
    const std::pair<std::string, const char*> rows[] = {
        {"Killed process 4 (python3) by admin@example.com via 8.8.8.8 on aa:bb:cc:dd:ee:ff\n",
         "Killed process 4"},
        {kline(10, 0, "python3 invoked oom-killer: gfp_mask=0xd0, order=0, oom_score_adj=0") +
             "\n" +
             kline(10, 1, "Hardware name: box-aa:bb:cc:dd:ee:ff for admin@example.com 8.8.8.8") +
             "\n" + kline(10, 2, "Out of memory: Killed process 812 (python3)") + "\n",
         "Hardware name: box-"},
    };
    for (const auto& [text, kept] : rows) {
        CAPTURE(text);
        const std::string out =
            helix::DebugBundleCollector::filter_kernel_log(text, "/dev/kmsg").dump();
        CHECK(out.find("admin@example.com") == std::string::npos);
        CHECK(out.find("8.8.8.8") == std::string::npos);
        CHECK(out.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
        CHECK(out.find(kept) != std::string::npos);
    }
}

TEST_CASE("DebugBundleCollector: kernel_log closes an OOM report that has no kill line",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    constexpr size_t cap = DebugBundleCollector::kKernelOomReportMaxLines;
    const std::string start = "kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca, order=3";
    const std::string segfault = "foo[101]: segfault at 0 ip 0000 sp 0000 error 4 in foo";
    const auto no_kill = [&](const char* closer) {
        return kline(50, 0, start) + "\n" + kline(50, 1000, closer) + "\n" +
               kline(50, 2000, "usb 1-1: SECRET") + "\n";
    };
    struct Row {
        const char* name;
        std::string log;
        std::vector<size_t> sizes; // lines in each report, 0: not checked
        const char* last;          // text in the last report
    };
    const Row rows[] = {
        // A line past kKernelOomReportMaxGapS closes the report.
        {"a time gap",
         kline(100, 0, start) + "\n" + kline(100, 200000, "Mem-Info:") + "\n" +
             kline(120, 0, "usb 1-1: SECRET") + "\n" + kline(120, 2000, segfault) + "\n",
         {2},
         "Mem-Info:"},
        {"a later report's start",
         kline(200, 0, start) + "\n" + kline(200, 50000, "Mem-Info:") + "\n" +
             kline(225, 0, "usb 1-2: SECRET") + "\n" +
             oom_report(230, "python3", "alloc_pages+0x10/0x40", {}, 901, "python3"),
         {2, 0},
         "Killed process 901"},
        {"a start inside the gap",
         kline(250, 0, start) + "\n" + kline(250, 1000, "Mem-Info:") + "\n" +
             oom_report(251, "python3", "alloc_pages+0x10/0x40", {}, 902, "python3"),
         {2, 0},
         "Killed process 902"},
        {"nothing killable",
         no_kill("Out of memory and no killable processes"),
         {2},
         "no killable processes"},
        {"task already exiting",
         no_kill("Out of memory: Task 99 (foo) is already exiting. Skip killing the task"),
         {2},
         "already exiting"},
        {"process already exiting",
         no_kill("Out of memory: process 99 (foo) is already exiting"),
         {2},
         "already exiting"},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const json sec = DebugBundleCollector::filter_kernel_log(r.log, "dmesg");
        const json& reports = sec["oom_reports"];
        REQUIRE(reports.size() == r.sizes.size());
        for (size_t i = 0; i < r.sizes.size(); ++i) {
            if (r.sizes[i] != 0) {
                CHECK(reports[i].size() == r.sizes[i]);
            }
        }
        const std::string all = reports.dump();
        CHECK(all.find("SECRET") == std::string::npos);
        CHECK(all.find("segfault") == std::string::npos);
        CHECK(join(reports.back().get<std::vector<std::string>>()).find(r.last) !=
              std::string::npos);
    }

    // With no stamps there is no gap to close on: the report stops at the body cap, and
    // segfault lines, which are not closing lines, cannot pass it.
    std::string unstamped = start + "\n";
    for (size_t i = 0; i < cap + 50; ++i)
        unstamped += "unrelated kernel noise line " + std::to_string(i) + "\n";
    for (int i = 0; i < 20; ++i)
        unstamped += segfault + "\n";
    const json sec = DebugBundleCollector::filter_kernel_log(unstamped, "dmesg");
    REQUIRE(sec["oom_reports"].size() == 1);
    const auto report = sec["oom_reports"][0].get<std::vector<std::string>>();
    CHECK(report.size() <= cap + 1);
    CHECK(report.back().rfind("[helix] ", 0) == 0);
    CHECK(join(report).find("segfault") == std::string::npos);
    CHECK(sec["lines"].size() == 21);
}

// collect() forks systemctl/dmesg and walks /proc, so it can exceed 100 ms under load.
TEST_CASE("DebugBundleCollector: collect() skips /proc/pagetypeinfo while print_active is set",
          "[debug-bundle][2248][slow]") {
    helix::BundleOptions opts;
    opts.printer.print_active = true;
    opts.ui_perf_json = "{not json";
    const json bundle = helix::DebugBundleCollector::collect(opts);
    CHECK_FALSE(bundle.contains("ui_perf"));
    REQUIRE(bundle.contains("system"));
    REQUIRE(bundle["system"].contains("pagetypeinfo"));
    CHECK(bundle["system"]["pagetypeinfo"] == json("skipped: printing"));
}

TEST_CASE("DebugBundleCollector: a /dev/kmsg record reads as a dmesg line", "[debug-bundle]") {
    using helix::DebugBundleCollector;
    CHECK(helix::kernel_log::kmsg_record_to_line(
              "3,812,5000200000,-;Out of memory: Killed process 812 (python3)\n") ==
          "[ 5000.200000] Out of memory: Killed process 812 (python3)");
    CHECK(helix::kernel_log::kmsg_record_to_line(" SUBSYSTEM=usb").empty());
    CHECK(helix::kernel_log::kmsg_record_to_line("garbage without separator").empty());
}

TEST_CASE("DebugBundleCollector: the running klippy.py's -l names its live log", "[debug-bundle]") {
    using helix::DebugBundleCollector;
    using helix::diag::ProcMatch;
    const std::vector<ProcMatch> procs = {
        {10, "/usr/bin/python3 /opt/moonraker/moonraker/moonraker.py -d /data/pd -l "
             "/data/pd/logs/moonraker.log"},
        {11, "/usr/bin/python3 /opt/klipper/klippy/klippy.py /cfg/printer.cfg -l "
             "/live/pd/logs/klippy.log -a /tmp/klippy_uds"},
    };
    CHECK(DebugBundleCollector::live_klippy_log_path(procs) == "/live/pd/logs/klippy.log");

    CHECK(DebugBundleCollector::live_klippy_log_path(
              {{12, "python3 /k/klippy/klippy.py /cfg/printer.cfg --logfile=/eq/klippy.log"}}) ==
          "/eq/klippy.log");
    CHECK(DebugBundleCollector::live_klippy_log_path(
              {{13, "python3 /k/klippy/klippy.py /cfg/printer.cfg -l logs/klippy.log"}})
              .empty());
    CHECK(DebugBundleCollector::live_klippy_log_path({{14, "python3 /k/klippy/klippy.py /c.cfg"}})
              .empty());
    CHECK(DebugBundleCollector::live_klippy_log_path({procs[0]}).empty());
}

TEST_CASE("DebugBundleCollector: the live Klippy log wins only when it is newer",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::time_t served = 1'700'000'000;
    const int slack = DebugBundleCollector::kLogStaleSlackS;
    CHECK(DebugBundleCollector::prefer_live_klippy_log(served, 0));
    CHECK(DebugBundleCollector::prefer_live_klippy_log(served + slack + 1, served));
    CHECK_FALSE(DebugBundleCollector::prefer_live_klippy_log(served + slack, served));
    CHECK_FALSE(DebugBundleCollector::prefer_live_klippy_log(served, served));
    CHECK_FALSE(DebugBundleCollector::prefer_live_klippy_log(served - 86400, served));
}

TEST_CASE("DebugBundleCollector: a klippy.log tail's newest wall-clock stamp is found",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::string log = "Start printer at Mon Aug 17 17:46:01 2026 (1.0 2.0)\n"
                            "Stats 10.0: gcodein=0\n"
                            "=============== Log rollover at Tue Aug  4 01:02:03 2026 "
                            "===============\n"
                            "18:12:04.073:Stats 1828.9: gcodein=0\n";
    CHECK(DebugBundleCollector::last_klippy_log_stamp(log) == "2026-08-04 01:02:03");
    CHECK(DebugBundleCollector::last_klippy_log_stamp("2026-09-01T10:11:12 boot\nStats 1.0\n") ==
          "2026-09-01 10:11:12");
    CHECK(DebugBundleCollector::last_klippy_log_stamp("Stats 1.0: x\n18:00:00.000:Stats 2\n")
              .empty());
}

TEST_CASE("DebugBundleCollector: Klippy's latest connection comes from moonraker.log or the "
          "journal",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::string mr_log =
        "2026-11-14 14:00:00,100 [klippy_connection.py:_do_connect()] - Klippy Connection "
        "Established\n"
        "2026-11-14 14:06:52,759 [klippy_connection.py:_on_connection_closed()] - Klippy "
        "Connection Removed\n"
        "2026-11-14 14:07:00,193 [klippy_connection.py:_do_connect()] - Klippy Connection "
        "Established\n"
        "2026-11-14 14:08:00,000 [server.py:x()] - unrelated\n";
    constexpr std::time_t kConnectedUtc = 1794665220; // 2026-11-14 14:07:00 UTC
    std::string from;
    CHECK(DebugBundleCollector::last_klippy_connection(mr_log, {}, "UTC0", &from) == kConnectedUtc);
    CHECK(from == "moonraker.log");

    // A remote printer's stamps are in a zone we do not know.
    CHECK(DebugBundleCollector::last_klippy_connection(mr_log, {}, nullptr, &from) == 0);
    CHECK(from.empty());

    helix::JournalEntry ready;
    ready.kind = helix::journal_kind::kReady;
    ready.time = static_cast<double>(kConnectedUtc + 3600);
    helix::JournalEntry shutdown;
    shutdown.kind = helix::journal_kind::kShutdown;
    shutdown.time = static_cast<double>(kConnectedUtc + 7200);
    CHECK(DebugBundleCollector::last_klippy_connection(mr_log, {ready, shutdown}, "UTC0", &from) ==
          kConnectedUtc + 3600);
    CHECK(from == "event_journal");
}

namespace {
std::string tzif_fixture_path(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/tzif/"
                                   : "tests/fixtures/tzif/";
    return dir + name;
}
} // namespace

TEST_CASE("DebugBundleCollector: moonraker.log is read in the host's zone while the screen "
          "shows the user's",
          "[debug-bundle][log-zone]") {
    // 4DVFM577: a UTC host (Moonraker, Klippy and the launcher all log UTC)
    // whose screen shows New York time. Read in the screen's zone, Klippy's
    // connection lands five hours late, after the bundle, and calls the
    // running klippy.log stale.
    using helix::DebugBundleCollector;
    struct Restore {
        ~Restore() {
            ::tzset();
            helix::timezone_env::reset_probe_state();
        }
    } restore;
    helix::ScopedEnv tz("TZ", nullptr);
    helix::timezone_env::reset_probe_state();
    helix::timezone_env::apply("America/New_York"); // the zone the user picked

    const std::string mr_log =
        "2026-12-12 21:46:15,100 [klippy_connection.py:_do_connect()] - Klippy Connection "
        "Established\n";
    constexpr std::time_t kConnectedUtc = 1797111975; // 2026-12-12 21:46:15 UTC
    constexpr std::time_t kBundleAt = kConnectedUtc + 263;
    const std::string utc_host = tzif_fixture_path("utc.tzif");
    const std::string ny_host = tzif_fixture_path("new_york.tzif");
    std::string from;

    const std::time_t connected = DebugBundleCollector::klippy_connected_for_bundle(
        mr_log, {}, /*moonraker_same_host=*/true, kBundleAt, &from, utc_host.c_str());
    CHECK(connected == kConnectedUtc);
    CHECK(from == "moonraker.log");
    const DebugBundleCollector::LogOrigin live{"moonraker", "", kConnectedUtc + 268};
    CHECK(DebugBundleCollector::assess_klipper_log(live, "2026-12-12 21:46:15", connected,
                                                   from)["stale"] == false);

    // A host that really is in New York stamps the same wall time five hours on.
    CHECK(DebugBundleCollector::klippy_connected_for_bundle(
              mr_log, {}, true, kConnectedUtc + 6 * 3600, &from, ny_host.c_str()) ==
          kConnectedUtc + 5 * 3600);

    // A connection after the bundle's own time cannot have happened: it is
    // discarded, never shown as a stale log.
    CHECK(DebugBundleCollector::klippy_connected_for_bundle(mr_log, {}, true, kBundleAt, &from,
                                                            ny_host.c_str()) == 0);
    CHECK(from.empty());

    // A remote Moonraker's zone is unknown.
    CHECK(DebugBundleCollector::klippy_connected_for_bundle(mr_log, {}, false, kBundleAt, &from,
                                                            utc_host.c_str()) == 0);
}

TEST_CASE("DebugBundleCollector: a klippy.log written before Klippy's connection is stale",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::time_t connected = 1'763'000'000;
    const DebugBundleCollector::LogOrigin old_copy{"moonraker", "", connected - 90 * 86400};
    const json stale = DebugBundleCollector::assess_klipper_log(old_copy, "2026-08-17 17:46:01",
                                                                connected, "moonraker.log");
    CHECK(stale["stale"] == true);
    CHECK(stale["source"] == "moonraker");
    CHECK(stale["last_stamp"] == "2026-08-17 17:46:01");
    CHECK(stale["klippy_connected_from"] == "moonraker.log");
    const std::string banner = DebugBundleCollector::stale_klipper_log_banner(stale);
    CHECK(banner.find("STALE") != std::string::npos);
    CHECK(banner.find(stale["klippy_connected_at"].get<std::string>()) != std::string::npos);

    const DebugBundleCollector::LogOrigin live{"local", "/live/logs/klippy.log", connected + 5};
    const json fresh = DebugBundleCollector::assess_klipper_log(live, "", connected, "x");
    CHECK(fresh["stale"] == false);
    CHECK(fresh["path"] == "/live/logs/klippy.log");
    CHECK(fresh["last_stamp"].is_null());
    CHECK(DebugBundleCollector::stale_klipper_log_banner(fresh).empty());

    const json within_slack = DebugBundleCollector::assess_klipper_log(
        {"moonraker", "", connected - DebugBundleCollector::kLogStaleSlackS}, "", connected, "x");
    CHECK(within_slack["stale"] == false);

    const json unknown =
        DebugBundleCollector::assess_klipper_log({"moonraker", "", 0}, "", connected, "x");
    CHECK(unknown["stale"].is_null());
    CHECK(DebugBundleCollector::stale_klipper_log_banner(unknown).empty());
    const json no_connection = DebugBundleCollector::assess_klipper_log(old_copy, "", 0, "");
    CHECK(no_connection["stale"].is_null());
    CHECK(no_connection["klippy_connected_at"].is_null());

    const json meta = DebugBundleCollector::assess_klipper_log(
        {"local", "/home/someone@example.com/logs/klippy.log", 100}, "", 0, "");
    CHECK(meta["path"].get<std::string>().find("someone@example.com") == std::string::npos);
}

TEST_CASE("DebugBundleCollector: launcher_log tails the freshest launcher log, capped and "
          "scrubbed",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    DebugBundleTestFixture fx;
    std::string live;
    for (int i = 0; i < 400; ++i)
        live += "[2026-11-14 14:0" + std::to_string(i % 10) + ":00] [helix-launcher] run " +
                std::to_string(i) + "\n";
    live += "[2026-11-14 14:09:59] [helix-launcher] helix-screen exited with code 139 for "
            "admin@example.com on 8.8.4.4\n";
    fx.write_file("launcher.log", live);
    fx.write_file("old_launcher.log", "[2026-08-01 00:00:00] [helix-launcher] ancient\n");
    const std::string fresh = (fx.temp_dir_ / "launcher.log").string();
    const std::string stale = (fx.temp_dir_ / "old_launcher.log").string();
    const auto old_time = fs::file_time_type::clock::now() - std::chrono::hours(24 * 90);
    fs::last_write_time(stale, old_time);

    const std::string out = DebugBundleCollector::collect_launcher_log(
        {stale, fresh, (fx.temp_dir_ / "missing.log").string()});
    REQUIRE_FALSE(out.empty());
    CHECK(out.rfind("[read from local disk: " + fresh, 0) == 0);
    CHECK(out.find("ancient") == std::string::npos);
    CHECK(out.find("exited with code 139") != std::string::npos);
    CHECK(out.find("admin@example.com") == std::string::npos);
    CHECK(out.find("8.8.4.4") == std::string::npos);
    // Header line plus the capped tail.
    CHECK(std::count(out.begin(), out.end(), '\n') == DebugBundleCollector::kLauncherLogMaxLines);
    CHECK(out.find("run 100\n") == std::string::npos);
    CHECK(out.find("run 399\n") != std::string::npos);

    std::string wide;
    for (int i = 0; i < 200; ++i)
        wide += std::string(1000, 'w') + " line " + std::to_string(i) + "\n";
    fx.write_file("wide.log", wide);
    const std::string wide_out =
        DebugBundleCollector::collect_launcher_log({(fx.temp_dir_ / "wide.log").string()});
    CHECK(wide_out.size() <= DebugBundleCollector::kLauncherLogMaxBytes + 512);

    CHECK(
        DebugBundleCollector::collect_launcher_log({(fx.temp_dir_ / "none.log").string()}).empty());
}

TEST_CASE("DebugBundleCollector: launcher log paths put the running install first",
          "[debug-bundle]") {
    const auto paths = helix::logs::launcher_log_paths("/custom/helixscreen");
    REQUIRE(paths.size() >= 3);
    CHECK(paths[0] == "/var/log/helixscreen/launcher.log");
    CHECK(paths[1] == "/custom/helixscreen/logs/launcher.log");
    CHECK(paths[2] == "/custom/.helixscreen/logs/launcher.log");
    CHECK(std::find(paths.begin(), paths.end(), "/userdata/helixscreen/logs/launcher.log") !=
          paths.end());
    CHECK(std::count(paths.begin(), paths.end(), "/opt/helixscreen/logs/launcher.log") == 1);
    const auto defaults = helix::logs::launcher_log_paths("");
    CHECK(std::find(defaults.begin(), defaults.end(), "/logs/launcher.log") == defaults.end());
}
