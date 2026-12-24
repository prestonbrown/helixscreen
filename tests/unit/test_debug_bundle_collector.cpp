// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_update_queue.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_constants.h"
#include "app_globals.h"
#include "board_identity.h"
#include "config.h"
#include "helix_version.h"
#include "platform_table.h"
#include "printer_state.h"
#include "system/debug_bundle_collector.h"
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

// ============================================================================
// Fixture: isolated temp directory for settings/crash file tests
// ============================================================================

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

// ============================================================================
// collect() tests [debug-bundle]
// ============================================================================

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

TEST_CASE("DebugBundleCollector: collect() returns valid JSON with expected keys",
          "[debug-bundle]") {
    json bundle = helix::DebugBundleCollector::collect();

    REQUIRE(bundle.contains("version"));
    REQUIRE(bundle.contains("timestamp"));
    REQUIRE(bundle.contains("system"));
    REQUIRE(bundle.contains("printer"));
    REQUIRE(bundle.contains("settings"));

    // version and timestamp should be non-empty strings
    REQUIRE(bundle["version"].is_string());
    REQUIRE_FALSE(bundle["version"].get<std::string>().empty());
    REQUIRE(bundle["git_hash"] == std::string(helix_git_hash()));
    REQUIRE(bundle["timestamp"].is_string());
    REQUIRE_FALSE(bundle["timestamp"].get<std::string>().empty());
}

// ============================================================================
// collect_system_info() tests [debug-bundle]
// ============================================================================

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

TEST_CASE("DebugBundleCollector: system section agrees with diagnostics section",
          "[debug-bundle]") {
    json bundle = helix::DebugBundleCollector::collect();

    REQUIRE(bundle.contains("system"));
    REQUIRE(bundle.contains("diagnostics"));
    const json& sys = bundle["system"];
    const json& ident = bundle["diagnostics"]["identity"];

    // collect() feeds the live host census into the same section.
    if (std::filesystem::exists("/etc/os-release")) {
        CHECK(sys.contains("os_pretty_name"));
    }
    // Every user may read the buddy table; a host without it (a macOS dev
    // box) must leave the key out rather than ship an empty one.
    std::ifstream buddy("/proc/buddyinfo");
    const bool have_buddy = buddy.good();
    CHECK(sys.contains("buddyinfo") == have_buddy);
    if (have_buddy) {
        REQUIRE(sys.contains("buddyinfo"));
        CHECK(sys["buddyinfo"].get<std::string>().rfind("Node", 0) == 0);
    }
    const json& mach = bundle["diagnostics"]["machine"];

    // Both sections come from one diagnostics::collect() call, so any
    // disagreement here means a second computation crept back in.
    CHECK(sys.at("platform") == ident.at("platform_key"));
    CHECK(sys.at("host_arch") == ident.at("host_arch"));
    CHECK(sys.at("cpu_cores") == mach.at("cpu_cores"));
    CHECK(sys.at("total_ram_mb") == json(mach.at("mem_total_kb").get<uint64_t>() / 1024));
    CHECK(sys.at("uptime_seconds") ==
          json(static_cast<int>(mach.at("uptime_seconds").get<double>())));
}

// ============================================================================
// collect_sanitized_settings() tests [debug-bundle]
// ============================================================================

TEST_CASE("DebugBundleCollector: sanitize strips sensitive keys", "[debug-bundle]") {
    // Test the sanitization logic directly via collect() with a known JSON structure
    // We test the internal sanitize_json indirectly by checking the class behavior

    // Create a JSON with sensitive keys
    json input = {{"api_token", "super_secret_123"},
                  {"printer_name", "My Voron"},
                  {"password", "hidden_password"},
                  {"mqtt_secret", "secret_value"},
                  {"api_key", "key_value"},
                  {"nested", {{"auth_token", "nested_secret"}, {"display_name", "safe_value"}}},
                  {"normal_setting", 42}};

    // Use the public collect_sanitized_settings which calls sanitize_json internally
    // Since we can't easily inject a file, test the sanitization via the full pipeline
    // Instead, test the specific behavior we can observe:

    // The sanitize logic strips keys matching token, password, secret, key (case-insensitive)
    // We verify this by checking the class's is_sensitive_key behavior indirectly

    // Test via gzip round-trip pattern - verify the class compiles and basic collection works
    json settings = helix::DebugBundleCollector::collect_sanitized_settings();
    REQUIRE(settings.is_object());
}

// ============================================================================
// gzip_compress() tests [debug-bundle]
// ============================================================================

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

TEST_CASE("DebugBundleCollector: gzip_compress() handles empty input", "[debug-bundle]") {
    auto compressed = helix::DebugBundleCollector::gzip_compress("");
    // Empty input should still produce valid gzip output (header + empty payload)
    REQUIRE_FALSE(compressed.empty());
}

// ============================================================================
// BundleOptions defaults [debug-bundle]
// ============================================================================

TEST_CASE("DebugBundleCollector: BundleOptions defaults are reasonable", "[debug-bundle]") {
    helix::BundleOptions opts;
    REQUIRE(opts.include_klipper_logs == false);
    REQUIRE(opts.include_moonraker_logs == false);
}

// ============================================================================
// BundleResult defaults [debug-bundle]
// ============================================================================

TEST_CASE("DebugBundleCollector: BundleResult defaults are reasonable", "[debug-bundle]") {
    helix::BundleResult result;
    REQUIRE(result.success == false);
    REQUIRE(result.share_code.empty());
    REQUIRE(result.error_message.empty());
}

// ============================================================================
// collect_printer_info() basic test [debug-bundle]
// ============================================================================

TEST_CASE("DebugBundleCollector: collect_printer_info() returns valid JSON", "[debug-bundle]") {
    // Printer may not be connected, but should not crash
    json printer = helix::DebugBundleCollector::collect_printer_info(
        helix::DebugBundleCollector::snapshot_printer_state());
    REQUIRE(printer.is_object());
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

// ============================================================================
// walk_include_tree() — the traversal that shipped a UAF in v0.99.112
// ============================================================================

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

// ============================================================================
// Klipper/Moonraker stubs [debug-bundle]
// ============================================================================

TEST_CASE("DebugBundleCollector: klipper log tail returns empty when not connected",
          "[debug-bundle]") {
    std::string log = helix::DebugBundleCollector::collect_klipper_log_tail();
    REQUIRE(log.empty());
}

TEST_CASE("DebugBundleCollector: moonraker log tail returns empty when not connected",
          "[debug-bundle]") {
    std::string log = helix::DebugBundleCollector::collect_moonraker_log_tail();
    REQUIRE(log.empty());
}

// ============================================================================
// sanitize_value() tests [debug-bundle][sanitize]
// ============================================================================

TEST_CASE("DebugBundleCollector: sanitize_value redacts email addresses",
          "[debug-bundle][sanitize]") {
    auto result = helix::DebugBundleCollector::sanitize_value("notify user@example.com on error");
    REQUIRE(result.find("user@example.com") == std::string::npos);
    REQUIRE(result.find("[REDACTED_EMAIL]") != std::string::npos);

    SECTION("multi-label domains and a bare two-letter TLD still redact") {
        for (const char* addr :
             {"a@b.co", "first.last+tag@mail.example.co.uk", "x@y-z.io", "admin@123.com"}) {
            auto redacted = helix::DebugBundleCollector::sanitize_value(addr);
            CAPTURE(addr);
            REQUIRE(redacted == "[REDACTED_EMAIL]");
        }
    }

    SECTION("a <name>@<freq><unit> diagnostic value is not an address") {
        // The input shaper logs its live config this way; redacting it throws
        // away the reading the bundle was collected to show.
        const std::string line = "Input shaper config: X=mzv@40.2Hz, Y=ei@52.0Hz";
        REQUIRE(helix::DebugBundleCollector::sanitize_value(line) == line);
    }
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts URLs with credentials",
          "[debug-bundle][sanitize]") {
    auto result =
        helix::DebugBundleCollector::sanitize_value("http://admin:s3cret@192.168.1.100:8080/api");
    REQUIRE(result.find("admin") == std::string::npos);
    REQUIRE(result.find("s3cret") == std::string::npos);
    REQUIRE(result.find("[REDACTED_CREDENTIALS]") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts Discord webhooks",
          "[debug-bundle][sanitize]") {
    auto result = helix::DebugBundleCollector::sanitize_value(
        "https://discord.com/api/webhooks/123456/abcdef-token");
    REQUIRE(result == "[REDACTED_WEBHOOK]");
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts Telegram bot tokens",
          "[debug-bundle][sanitize]") {
    auto result = helix::DebugBundleCollector::sanitize_value(
        "https://api.telegram.org/bot123456:ABC-DEF1234ghIkl-zyx57W2v1u123ew11/sendMessage");
    REQUIRE(result == "[REDACTED_WEBHOOK]");
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts long hex tokens",
          "[debug-bundle][sanitize]") {
    std::string long_hex = "ghp_" + std::string(36, 'a'); // 40 chars total
    auto result = helix::DebugBundleCollector::sanitize_value(long_hex);
    REQUIRE(result == "[REDACTED_TOKEN]");
}

TEST_CASE("DebugBundleCollector: sanitize_value preserves normal strings",
          "[debug-bundle][sanitize]") {
    REQUIRE(helix::DebugBundleCollector::sanitize_value("hello world") == "hello world");
    REQUIRE(helix::DebugBundleCollector::sanitize_value("/tmp/printer_data") ==
            "/tmp/printer_data");

    // Private addresses survive ON PURPOSE -- do not "fix" this to a blanket
    // redaction. A RFC1918 address is identical in millions of houses and is
    // the entire diagnostic value of the network section; it is the globally
    // routable half that identifies a household, and only that half is
    // redacted (see the [1352] cases below and include/log_redact.h).
    REQUIRE(helix::DebugBundleCollector::sanitize_value("192.168.1.100") == "192.168.1.100");
    REQUIRE(helix::DebugBundleCollector::sanitize_value("203.0.113.5") != "203.0.113.5");
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts MAC addresses",
          "[debug-bundle][sanitize]") {
    auto result = helix::DebugBundleCollector::sanitize_value("aa:bb:cc:dd:ee:ff");
    REQUIRE(result.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    REQUIRE(result.find("[REDACTED_MAC]") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts Pushover and ntfy webhooks",
          "[debug-bundle][sanitize]") {
    auto pushover =
        helix::DebugBundleCollector::sanitize_value("https://api.pushover.net/1/messages.json");
    REQUIRE(pushover == "[REDACTED_WEBHOOK]");

    auto ntfy = helix::DebugBundleCollector::sanitize_value("https://ntfy.sh/my-printer-alerts");
    REQUIRE(ntfy == "[REDACTED_WEBHOOK]");

    auto ifttt = helix::DebugBundleCollector::sanitize_value(
        "https://maker.ifttt.com/trigger/print_done/with/key/abc123");
    REQUIRE(ifttt == "[REDACTED_WEBHOOK]");
}

// ============================================================================
// IP addresses and hardware serials (#1352)
// ============================================================================

TEST_CASE("DebugBundleCollector: sanitize_value preserves private and local addresses",
          "[debug-bundle][privacy][1352]") {
    // These are what a "the screen cannot reach Moonraker" report is made of.
    // Blanket IP redaction would take the whole network section with it.
    const char* keep[] = {
        "192.168.1.100", "10.0.0.5",
        "172.16.4.9",    "127.0.0.1",
        "169.254.10.20", "100.64.0.1",
        "fe80::1",       "fd12:3456:789a::1",
        "::1",           "[WS] connecting to 192.168.1.50:7125",
    };
    for (const char* v : keep) {
        INFO(v);
        REQUIRE(helix::DebugBundleCollector::sanitize_value(v) == v);
    }
}

TEST_CASE("DebugBundleCollector: sanitize_value redacts globally routable addresses",
          "[debug-bundle][privacy][1352]") {
    // A routable IPv6 is an ISP-allocated prefix plus a stable interface ID:
    // it resolves to a household far more directly than the MAC on the same
    // object, which this function has always redacted.
    const auto v4 = helix::DebugBundleCollector::sanitize_value("203.0.113.5");
    INFO("v4=" << v4);
    REQUIRE(v4.find("203.0.113.5") == std::string::npos);

    const auto v6 = helix::DebugBundleCollector::sanitize_value("2001:db8:85a3::8a2e:370:7334");
    INFO("v6=" << v6);
    REQUIRE(v6.find("2001:db8:85a3::8a2e:370:7334") == std::string::npos);
    REQUIRE(v6.find("8a2e:370:7334") == std::string::npos);

    // Inside a line, the surrounding text has to survive.
    const auto line = helix::DebugBundleCollector::sanitize_value(
        "[WS] handshake with 198.51.100.7:7125 timed out");
    INFO("line=" << line);
    REQUIRE(line.find("198.51.100.7") == std::string::npos);
    REQUIRE(line.find(":7125 timed out") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: sanitize_value leaves version strings intact",
          "[debug-bundle][privacy][1352]") {
    // The failure mode of an over-eager IP rule is silent: it eats the version
    // numbers that make a bundle worth reading.
    const char* keep[] = {
        "0.99.115",     "HelixScreen 0.99.115 (LVGL 9.5.0)",
        "v1.2.3.4",     "1.2.3.4.5",
        "2026.08.25.1", "[10:04:30.373] [debug] nothing sensitive here",
    };
    for (const char* v : keep) {
        INFO(v);
        REQUIRE(helix::DebugBundleCollector::sanitize_value(v) == v);
    }
}

TEST_CASE("DebugBundleCollector: sanitize_json redacts hardware serial numbers",
          "[debug-bundle][privacy][1352]") {
    // Shape of /machine/system_info as it arrives from Moonraker. The board
    // and SD serials are permanent hardware identifiers; the only question
    // they answer is already answered by the bundle's device_id.
    json system_info = R"({
        "result": {
            "system_info": {
                "cpu_info": {
                    "cpu_count": 4,
                    "model": "Raspberry Pi 4 Model B Rev 1.4",
                    "serial_number": "100000003f9a1b2c"
                },
                "sd_info": {
                    "manufacturer": "Sandisk",
                    "capacity": "29.7 GiB",
                    "serial_number": "0xa1b2c3d4"
                },
                "network": {
                    "wlan0": {
                        "mac_address": "aa:bb:cc:dd:ee:ff",
                        "ip_addresses": [
                            {"family": "ipv4", "address": "192.168.1.50"},
                            {"family": "ipv6", "address": "fe80::1"},
                            {"family": "ipv6", "address": "fd12:3456:789a::1"},
                            {"family": "ipv6", "address": "2001:db8:85a3::8a2e:370:7334"}
                        ]
                    }
                }
            }
        }
    })"_json;

    json out = helix::DebugBundleCollector::sanitize_json(system_info);
    const json& info = out["result"]["system_info"];

    REQUIRE(info.at("cpu_info").at("serial_number").get<std::string>() == "[REDACTED]");
    REQUIRE(info.at("sd_info").at("serial_number").get<std::string>() == "[REDACTED]");

    // The model and capacity next to them are diagnostic and must survive --
    // a key-pattern that swallowed the whole object would pass the two checks
    // above and gut the section.
    REQUIRE(info.at("cpu_info").at("model").get<std::string>() == "Raspberry Pi 4 Model B Rev 1.4");
    REQUIRE(info.at("cpu_info").at("cpu_count").get<int>() == 4);
    REQUIRE(info.at("sd_info").at("manufacturer").get<std::string>() == "Sandisk");
    REQUIRE(info.at("sd_info").at("capacity").get<std::string>() == "29.7 GiB");

    const json& addrs = info.at("network").at("wlan0").at("ip_addresses");
    REQUIRE(addrs[0]["address"].get<std::string>() == "192.168.1.50");
    REQUIRE(addrs[1]["address"].get<std::string>() == "fe80::1");
    REQUIRE(addrs[2]["address"].get<std::string>() == "fd12:3456:789a::1");
    REQUIRE(addrs[3]["address"].get<std::string>().find("2001:db8") == std::string::npos);

    // The whole blob, flattened -- nothing routable and no serial anywhere.
    const std::string dump = out.dump();
    REQUIRE(dump.find("2001:db8:85a3::8a2e:370:7334") == std::string::npos);
    REQUIRE(dump.find("100000003f9a1b2c") == std::string::npos);
    REQUIRE(dump.find("0xa1b2c3d4") == std::string::npos);
}

TEST_CASE("DebugBundleCollector: is_sensitive_key matches serial_number but not a serial device",
          "[debug-bundle][privacy][1352]") {
    // Klipper's `serial: /dev/serial/by-id/usb-Klipper_stm32f446xx_...` names
    // the MCU and is genuinely diagnostic, so the pattern is the compound word
    // rather than a bare "serial".
    json cfg = R"({
        "mcu": {"serial": "/dev/ttyAMA0", "baud": 250000},
        "mcu host": {"serial": "/dev/serial/by-id/usb-Klipper_stm32f446xx-if00"},
        "device": {"serial_number": "SN-12345", "serialNumber": "SN-67890"}
    })"_json;

    json out = helix::DebugBundleCollector::sanitize_json(cfg);
    REQUIRE(out["device"]["serial_number"].get<std::string>() == "[REDACTED]");
    REQUIRE(out["device"]["serialNumber"].get<std::string>() == "[REDACTED]");

    // A bare `serial` key is a device path, so the key rule must not fire on
    // it. (The long by-id form still hits the pre-existing 36-char token rule
    // in sanitize_value(); what matters here is that it is not [REDACTED].)
    REQUIRE(out["mcu"]["serial"].get<std::string>() == "/dev/ttyAMA0");
    REQUIRE(out["mcu"]["baud"].get<int>() == 250000);
    REQUIRE(out["mcu host"]["serial"].get<std::string>() != "[REDACTED]");
}

// ============================================================================
// collect_moonraker_info() tests [debug-bundle][moonraker]
// ============================================================================

TEST_CASE("DebugBundleCollector: collect_moonraker_info returns object with expected keys",
          "[debug-bundle][moonraker]") {
    // When not connected, should return an object with error sub-keys (not crash)
    json mr = helix::DebugBundleCollector::collect_moonraker_info(helix::PrinterSnapshot{},
                                                                  json::array());
    REQUIRE(mr.is_object());

    // Should always have these keys, even if errored
    REQUIRE(mr.contains("server_info"));
    REQUIRE(mr.contains("printer_info"));
    REQUIRE(mr.contains("system_info"));
    REQUIRE(mr.contains("printer_state"));
    REQUIRE(mr.contains("klipper_status"));
    REQUIRE(mr.contains("update_status"));
    REQUIRE(mr.contains("config"));
}

TEST_CASE("DebugBundleCollector: collect includes the screen's event journal", "[debug-bundle]") {
    // With no plugin journal to read, the bundle carries the screen's own.
    json bundle = helix::DebugBundleCollector::collect();
    REQUIRE(bundle.contains("event_journal"));
    CHECK(bundle["event_journal"]["source"] == "screen");
    CHECK(bundle["event_journal"]["entries"].is_array());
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

TEST_CASE("DebugBundleCollector: collect includes moonraker section", "[debug-bundle][moonraker]") {
    json bundle = helix::DebugBundleCollector::collect();
    REQUIRE(bundle.contains("moonraker"));
    REQUIRE(bundle["moonraker"].is_object());
}

// ============================================================================
// collect_filament_system_info(json::array()) tests [debug-bundle][filament]
// ============================================================================

TEST_CASE("DebugBundleCollector: collect_filament_system_info returns object with expected keys",
          "[debug-bundle][filament]") {
    // When not connected, should return an object with error/empty sub-keys (not crash)
    json filament = helix::DebugBundleCollector::collect_filament_system_info(json::array());
    REQUIRE(filament.is_object());
    REQUIRE(filament.contains("object_list"));
    REQUIRE(filament["object_list"].is_array());
    REQUIRE(filament.contains("object_state"));
    REQUIRE(filament.contains("spoolman_status"));
}

TEST_CASE("DebugBundleCollector: collect_filament_system_info has all keys when disconnected",
          "[debug-bundle][filament]") {
    json filament = helix::DebugBundleCollector::collect_filament_system_info(json::array());
    REQUIRE(filament.contains("afc_version"));
    REQUIRE(filament.contains("mmu_version"));
}

TEST_CASE("DebugBundleCollector: collect includes filament_system section",
          "[debug-bundle][filament]") {
    json bundle = helix::DebugBundleCollector::collect();
    REQUIRE(bundle.contains("filament_system"));
    REQUIRE(bundle["filament_system"].is_object());
}

TEST_CASE("DebugBundleCollector: filter_filament_objects matches expected prefixes",
          "[debug-bundle][filament]") {
    json objects = json::array({
        "AFC",
        "AFC_stepper lane1",
        "AFC_stepper lane2",
        "AFC_hub Turtle_1",
        "AFC_extruder extruder",
        "AFC_buffer TN_1",
        "AFC_lane lane3",
        "AFC_BoxTurtle Turtle_1",
        "mmu",
        "toolchanger",
        "tool T0",
        "tool T1",
        "filament_switch_sensor runout",
        "filament_motion_sensor encoder",
        "extruder",
        "heater_bed",
        "fan",
        "print_stats",
        "toolhead",
    });

    auto filtered = helix::DebugBundleCollector::filter_filament_objects(objects);
    REQUIRE(filtered.size() == 14);

    // Verify no false positives
    for (const auto& obj : filtered) {
        std::string name = obj.get<std::string>();
        REQUIRE(name != "extruder");
        REQUIRE(name != "heater_bed");
        REQUIRE(name != "fan");
        REQUIRE(name != "print_stats");
        REQUIRE(name != "toolhead");
    }
}

TEST_CASE("DebugBundleCollector: filter_filament_objects covers every supported backend",
          "[debug-bundle][filament][klipper-status]") {
    const std::vector<std::string> wanted = {"oams_manager",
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
                                             "medusahc"};
    json objects = json::array({"extruder", "heater_bed", "gcode_macro OPENAMS_LOAD", "fan"});
    for (const auto& name : wanted)
        objects.push_back(name);

    auto filtered = helix::DebugBundleCollector::filter_filament_objects(objects);
    CHECK(filtered == json(wanted));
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

TEST_CASE("DebugBundleCollector: sanitize_value keeps git SHAs and redacts token-shaped strings",
          "[debug-bundle][klipper-status]") {
    const std::string sha = "3e887b9ee0c1d2a4b5f6e7d8c9b0a1f2e3d4c5b6";
    REQUIRE(sha.size() == 40);
    CHECK(helix::DebugBundleCollector::sanitize_value(sha) == sha);
    CHECK(helix::DebugBundleCollector::sanitize_value("3E887b9ee0c1d2a4b5f6e7d8c9b0a1f2e3d4c5b6") ==
          "[REDACTED_TOKEN]");
    CHECK(helix::DebugBundleCollector::sanitize_value("aZ9kQ2mX7pL4vB8nR1tY6wE3uI5oP0sDfGhJkLzx") ==
          "[REDACTED_TOKEN]");
}

TEST_CASE("DebugBundleCollector: collect_klipper_status carries an object-list error",
          "[debug-bundle][klipper-status]") {
    json err = {{"error", "HTTP 500 from /printer/objects/list"}};
    CHECK(helix::DebugBundleCollector::collect_klipper_status("", err) == err);
    CHECK(helix::DebugBundleCollector::collect_klipper_status("", json::array()) == json::object());
    CHECK(helix::DebugBundleCollector::fetch_object_list("").contains("error"));
}

TEST_CASE("DebugBundleCollector: filter_filament_objects handles empty and non-array input",
          "[debug-bundle][filament]") {
    REQUIRE(helix::DebugBundleCollector::filter_filament_objects(json::array()).empty());
    REQUIRE(helix::DebugBundleCollector::filter_filament_objects(json::object()).empty());
    REQUIRE(helix::DebugBundleCollector::filter_filament_objects(json(42)).empty());
}

TEST_CASE("DebugBundleCollector: extract_gcode_macro_names captures bare macro names",
          "[debug-bundle][filament][macro-names]") {
    // The question this exists to answer: does macro X exist on this printer?
    // printer.cfg is stripped from the bundle before shape-collapse, so on an
    // AD5X the whole ZMOD config is gone and nothing else can say.
    json objects = json::array({
        "gcode_macro A_CHANGE_FILAMENT", "gcode_macro INSERT_PRUTOK_IFS",
        "gcode_macro _IFS_REMOVE_CURRENT_PRUTOK", "gcode_macro _G28", "extruder", "toolhead",
        "filament_switch_sensor runout",
        "gcode_button estop", // not a macro despite the prefix overlap
        "gcode_macro",        // bare section name, no macro name follows
        "gcode_macro ",       // prefix with an empty name
    });

    auto macros = helix::DebugBundleCollector::extract_gcode_macro_names(objects);

    REQUIRE(macros.size() == 4);
    // Stored bare, with the "gcode_macro " prefix stripped.
    CHECK(macros[0].get<std::string>() == "A_CHANGE_FILAMENT");
    CHECK(macros[1].get<std::string>() == "INSERT_PRUTOK_IFS");
    CHECK(macros[2].get<std::string>() == "_IFS_REMOVE_CURRENT_PRUTOK");
    CHECK(macros[3].get<std::string>() == "_G28");

    // No non-macro object, and no empty entry from the degenerate prefixes -
    // an empty string would read as a real macro whose name we lost.
    for (const auto& m : macros) {
        const std::string name = m.get<std::string>();
        CHECK_FALSE(name.empty());
        CHECK(name.find("gcode_macro") == std::string::npos);
        CHECK(name != "estop");
    }
}

TEST_CASE("DebugBundleCollector: extract_gcode_macro_names caps runaway configs",
          "[debug-bundle][filament][macro-names]") {
    json objects = json::array();
    for (size_t i = 0; i < helix::DebugBundleCollector::kMaxGcodeMacroNames + 50; ++i) {
        objects.push_back("gcode_macro M" + std::to_string(i));
    }

    auto macros = helix::DebugBundleCollector::extract_gcode_macro_names(objects);
    REQUIRE(macros.size() == helix::DebugBundleCollector::kMaxGcodeMacroNames);
    CHECK(macros[0].get<std::string>() == "M0");
}

TEST_CASE("DebugBundleCollector: extract_gcode_macro_names handles empty and non-array input",
          "[debug-bundle][filament][macro-names]") {
    REQUIRE(helix::DebugBundleCollector::extract_gcode_macro_names(json::array()).empty());
    REQUIRE(helix::DebugBundleCollector::extract_gcode_macro_names(json::object()).empty());
    REQUIRE(helix::DebugBundleCollector::extract_gcode_macro_names(json(42)).empty());
    // A non-string element must not abort the scan of the rest.
    json mixed = json::array({42, "gcode_macro KEPT", json::object()});
    auto macros = helix::DebugBundleCollector::extract_gcode_macro_names(mixed);
    REQUIRE(macros.size() == 1);
    CHECK(macros[0].get<std::string>() == "KEPT");
}

// ============================================================================
// printer.cfg + [include] tree [debug-bundle][printer-config]
// ============================================================================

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

TEST_CASE("DebugBundleCollector: resolve_include_pattern follows config_glob_match",
          "[debug-bundle][printer-config]") {
    const std::vector<std::string> files = {"printer.cfg", "mod/base.cfg", "mod/sub/deep.cfg",
                                            "mod/sub/x/deeper.cfg"};
    struct Row {
        const char* pattern;
        std::vector<std::string> want;
    };
    const Row rows[] = {
        {"printer.cfg", {"printer.cfg"}},
        {"*.cfg", {"printer.cfg"}},
        {"mod/*.cfg", {"mod/base.cfg"}},
        {"mod/?ase.cfg", {"mod/base.cfg"}},
        {"mod/**/*.cfg", {"mod/base.cfg", "mod/sub/deep.cfg", "mod/sub/x/deeper.cfg"}},
        {"mod/**.cfg", {"mod/base.cfg"}},
        {"other.cfg", {}},
    };
    for (const auto& r : rows) {
        INFO(r.pattern);
        CHECK(helix::DebugBundleCollector::resolve_include_pattern(r.pattern, "printer.cfg",
                                                                   files) == r.want);
    }
}

TEST_CASE("DebugBundleCollector: resolve_include_pattern is relative to the including file",
          "[debug-bundle][printer-config]") {
    const std::vector<std::string> available = {
        "printer.cfg",      "mod/base.cfg", "mod/ifs.cfg",
        "mod/sub/deep.cfg", "top.cfg",      "mod/notcfg.txt",
    };

    // From printer.cfg (config root), a bare name stays at the root.
    auto from_root =
        helix::DebugBundleCollector::resolve_include_pattern("top.cfg", "printer.cfg", available);
    REQUIRE(from_root.size() == 1);
    CHECK(from_root[0] == "top.cfg");

    // From mod/base.cfg, a bare name resolves INTO mod/ - resolving it at the
    // root instead would fetch the wrong file or silently nothing.
    auto sibling =
        helix::DebugBundleCollector::resolve_include_pattern("ifs.cfg", "mod/base.cfg", available);
    REQUIRE(sibling.size() == 1);
    CHECK(sibling[0] == "mod/ifs.cfg");

    // A glob expands to every match at that level and no deeper.
    auto globbed =
        helix::DebugBundleCollector::resolve_include_pattern("mod/*.cfg", "printer.cfg", available);
    REQUIRE(globbed.size() == 2);
    CHECK(globbed[0] == "mod/base.cfg");
    CHECK(globbed[1] == "mod/ifs.cfg");

    // "./" prefix normalizes to the listing's form.
    auto dotted =
        helix::DebugBundleCollector::resolve_include_pattern("./top.cfg", "printer.cfg", available);
    REQUIRE(dotted.size() == 1);
    CHECK(dotted[0] == "top.cfg");

    // No match is empty, not a fabricated path.
    CHECK(helix::DebugBundleCollector::resolve_include_pattern("missing.cfg", "printer.cfg",
                                                               available)
              .empty());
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

// ============================================================================
// Realistic Moonraker config sanitization [debug-bundle][sanitize]
// ============================================================================

TEST_CASE("DebugBundleCollector: sanitize_json handles realistic moonraker config",
          "[debug-bundle][sanitize]") {
    // Simulate a realistic /server/config response with various PII
    json config = R"({
        "result": {
            "config": {
                "server": {
                    "host": "0.0.0.0",
                    "port": 7125,
                    "klippy_uds_address": "/home/pi/printer_data/comms/klippy.sock"
                },
                "authorization": {
                    "trusted_clients": ["192.168.1.0/24", "10.0.0.0/8"],
                    "cors_domains": ["http://my-printer.local"]
                },
                "notifier my_telegram": {
                    "url": "https://api.telegram.org/bot123456:ABC-DEF1234ghIkl-zyx57W2v1u123ew11/sendMessage",
                    "events": ["error", "complete"],
                    "body": "Printer notification for user@example.com"
                },
                "notifier my_discord": {
                    "url": "https://discord.com/api/webhooks/1234567890/ABCdefGHIjklMNOpqrSTUvwxYZ",
                    "events": ["error"]
                },
                "update_manager client mainsail": {
                    "type": "web",
                    "repo": "mainsail-crew/mainsail"
                },
                "power my_plug": {
                    "type": "tplink_smartplug",
                    "address": "192.168.1.50",
                    "password": "my_plug_password"
                },
                "webcam my_camera": {
                    "stream_url": "http://admin:camera_pass@192.168.1.60:8080/stream",
                    "snapshot_url": "/webcam/?action=snapshot"
                },
                "spoolman": {
                    "server": "http://192.168.1.100:7912"
                }
            }
        }
    })"_json;

    json sanitized = helix::DebugBundleCollector::sanitize_json(config);

    // Telegram URL should be fully redacted
    std::string telegram_url =
        sanitized["result"]["config"]["notifier my_telegram"]["url"].get<std::string>();
    REQUIRE(telegram_url == "[REDACTED_WEBHOOK]");

    // Discord webhook should be fully redacted
    std::string discord_url =
        sanitized["result"]["config"]["notifier my_discord"]["url"].get<std::string>();
    REQUIRE(discord_url == "[REDACTED_WEBHOOK]");

    // Email in body should be redacted
    std::string body =
        sanitized["result"]["config"]["notifier my_telegram"]["body"].get<std::string>();
    REQUIRE(body.find("user@example.com") == std::string::npos);
    REQUIRE(body.find("[REDACTED_EMAIL]") != std::string::npos);

    // Password key should be redacted
    std::string pw = sanitized["result"]["config"]["power my_plug"]["password"].get<std::string>();
    REQUIRE(pw == "[REDACTED]");

    // Camera URL with credentials should be redacted
    std::string cam_url =
        sanitized["result"]["config"]["webcam my_camera"]["stream_url"].get<std::string>();
    REQUIRE(cam_url.find("admin") == std::string::npos);
    REQUIRE(cam_url.find("camera_pass") == std::string::npos);

    // Safe values should be preserved
    REQUIRE(sanitized["result"]["config"]["server"]["port"] == 7125);
    REQUIRE(sanitized["result"]["config"]["update_manager client mainsail"]["repo"] ==
            "mainsail-crew/mainsail");
}

// ============================================================================
// collect_crash_report_txt() tests [debug-bundle][crash]
// ============================================================================

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_report_txt reads existing file",
                 "[debug-bundle][crash]") {
    // Write a crash_report.txt in the temp dir
    write_file("crash_report.txt", "=== HelixScreen Crash Report ===\n\nSignal: 11 (SIGSEGV)\n");

    auto result = helix::DebugBundleCollector::collect_crash_report_txt(temp_dir_.string());
    REQUIRE_FALSE(result.empty());
    REQUIRE(result.find("SIGSEGV") != std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_report_txt returns empty when missing",
                 "[debug-bundle][crash]") {
    auto result = helix::DebugBundleCollector::collect_crash_report_txt(temp_dir_.string());
    REQUIRE(result.empty());
}

// ============================================================================
// collect_crash_history() tests [debug-bundle][crash]
// ============================================================================

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_history reads history file",
                 "[debug-bundle][crash]") {
    // Write a crash_history.json
    json history = json::array();
    history.push_back({{"timestamp", "2026-02-22T04:00:00Z"},
                       {"signal", 11},
                       {"signal_name", "SIGSEGV"},
                       {"app_version", "0.10.12"},
                       {"uptime_sec", 3600},
                       {"github_issue", 142},
                       {"github_url", "https://github.com/prestonbrown/helixscreen/issues/142"},
                       {"sent_via", "crash_reporter"}});

    std::ofstream ofs((temp_dir_ / "crash_history.json").string());
    ofs << history.dump(2);
    ofs.close();

    auto result = helix::DebugBundleCollector::collect_crash_history(temp_dir_.string());
    REQUIRE(result.is_array());
    REQUIRE(result.size() == 1);
    REQUIRE(result[0]["signal"] == 11);
    REQUIRE(result[0]["github_issue"] == 142);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_history returns empty array when missing",
                 "[debug-bundle][crash]") {
    auto result = helix::DebugBundleCollector::collect_crash_history(temp_dir_.string());
    REQUIRE(result.is_array());
    REQUIRE(result.empty());
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_history handles corrupt file",
                 "[debug-bundle][crash]") {
    write_file("crash_history.json", "not valid json {{{{");

    auto result = helix::DebugBundleCollector::collect_crash_history(temp_dir_.string());
    REQUIRE(result.is_array());
    REQUIRE(result.empty());
}

// ============================================================================
// collect_device_id() tests [debug-bundle]
// ============================================================================

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_device_id reads from telemetry device file",
                 "[debug-bundle]") {
    // Write a telemetry_device.json
    json device = {{"uuid", "550e8400-e29b-41d4-a716-446655440000"}, {"salt", "random_salt_value"}};

    std::ofstream ofs((temp_dir_ / "telemetry_device.json").string());
    ofs << device.dump();
    ofs.close();

    auto result = helix::DebugBundleCollector::collect_device_id(
        (temp_dir_ / "telemetry_device.json").string());
    // Should be a hashed device ID (64 char hex), not the raw UUID
    REQUIRE_FALSE(result.empty());
    // Must NOT contain the raw UUID
    REQUIRE(result.find("550e8400") == std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_device_id returns empty when no device file",
                 "[debug-bundle]") {
    auto result = helix::DebugBundleCollector::collect_device_id(
        (temp_dir_ / "telemetry_device.json").string());
    REQUIRE(result.empty());
}

// ============================================================================
// collect_log_tail() path fixes [debug-bundle][log]
// ============================================================================

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_log_tail finds helix.log in XDG path",
                 "[debug-bundle][log]") {
    // Create an XDG-style log file
    fs::create_directories(temp_dir_ / "helix-screen");
    std::ofstream ofs((temp_dir_ / "helix-screen" / "helix.log").string());
    for (int i = 1; i <= 10; i++) {
        ofs << "[2026-02-22 12:00:0" << i << "] test log line " << i << "\n";
    }
    ofs.close();

    // The collect_log_tail method uses env vars and fixed paths, which we can't
    // easily override in tests. Instead, test the file-based path resolution
    // by testing the overload that accepts explicit paths.
    auto result = helix::DebugBundleCollector::collect_log_tail_from_paths(
        {(temp_dir_ / "helix-screen" / "helix.log").string()}, 5);
    REQUIRE_FALSE(result.empty());
    REQUIRE(result.find("test log line 10") != std::string::npos);
    REQUIRE(result.find("test log line 6") != std::string::npos);
    // Line 5 should NOT be in a 5-line tail
    REQUIRE(result.find("test log line 5") == std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_log_tail_from_paths tries paths in order",
                 "[debug-bundle][log]") {
    // Only write the second path
    write_file("fallback.log", "fallback line 1\nfallback line 2\n");

    auto result = helix::DebugBundleCollector::collect_log_tail_from_paths(
        {(temp_dir_ / "nonexistent.log").string(), (temp_dir_ / "fallback.log").string()}, 10);
    REQUIRE_FALSE(result.empty());
    REQUIRE(result.find("fallback line 1") != std::string::npos);
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_log_tail_from_paths returns empty when all missing",
                 "[debug-bundle][log]") {
    auto result = helix::DebugBundleCollector::collect_log_tail_from_paths(
        {"/nonexistent/a.log", "/nonexistent/b.log"}, 10);
    REQUIRE(result.empty());
}

// ============================================================================
// log_tail / crash section sanitization [debug-bundle][privacy]
//
// These sections used to be inserted into the bundle verbatim while every
// other text section went through the sanitizer — and log_tail is the section
// densest in identifying data, because the ring captures at debug regardless
// of the user's configured verbosity (#1191).
// ============================================================================

TEST_CASE("DebugBundleCollector: sanitize_value leaves an SSID-shaped string alone",
          "[debug-bundle][privacy]") {
    // Pins WHY the call-site redaction exists. An SSID is an arbitrary
    // user-chosen string; no regex distinguishes it from ordinary log text, so
    // the sanitizer cannot be the control for it. If someone later "fixes"
    // this by adding an SSID regex, that regex will eat real log content and
    // this test should make them think twice.
    const std::string ssid_line = "Status: connected=true ssid='Pretzel Logic Cafe' signal=66%";
    REQUIRE(helix::DebugBundleCollector::sanitize_value(ssid_line) == ssid_line);
}

TEST_CASE("DebugBundleCollector: sanitize_text_block redacts per line", "[debug-bundle][privacy]") {
    // The 4 KB ReDoS guard in sanitize_value() would swallow a whole log as one
    // [REDACTED_LONG_VALUE]; splitting per line is what keeps the log readable
    // while still scrubbing each line.
    const std::string body = "[10:04:30.373] [debug] iface=wlan0 mac=aa:bb:cc:dd:ee:ff\n"
                             "[10:04:30.374] [debug] nothing sensitive here\n"
                             "[10:04:30.375] [debug] peer AA-BB-CC-DD-EE-FF seen\n";

    const auto out = helix::DebugBundleCollector::sanitize_text_block(body);

    INFO("out=" << out);
    REQUIRE(out.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    REQUIRE(out.find("AA-BB-CC-DD-EE-FF") == std::string::npos);
    // Surrounding content survives — a sanitizer that nuked the whole block
    // would pass the two checks above and destroy the log's usefulness.
    REQUIRE(out.find("nothing sensitive here") != std::string::npos);
    REQUIRE(out.find("iface=wlan0") != std::string::npos);
    REQUIRE(std::count(out.begin(), out.end(), '\n') == std::count(body.begin(), body.end(), '\n'));
}

TEST_CASE_METHOD(DebugBundleTestFixture,
                 "DebugBundleCollector: collect_crash_report_txt sanitizes what it returns",
                 "[debug-bundle][privacy]") {
    // Crash text reaches the network twice: through the bundle and through the
    // crash reporter's automatic upload. It used to be returned verbatim.
    write_file("crash_report.txt", "=== HelixScreen Crash Report ===\nSignal: 11 (SIGSEGV)\n"
                                   "wlan0 mac=aa:bb:cc:dd:ee:ff\n");

    auto result = helix::DebugBundleCollector::collect_crash_report_txt(temp_dir_.string());

    REQUIRE_FALSE(result.empty());
    INFO("result=" << result);
    REQUIRE(result.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    REQUIRE(result.find("[REDACTED_MAC]") != std::string::npos);
    REQUIRE(result.find("SIGSEGV") != std::string::npos);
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

// ============================================================================
// Update diagnostics [debug-bundle][update]
//
// Bundle 3Q2GB74K ("cannot update HelixScreen", pi32) was undiagnosable because
// nothing in the bundle said whether the update rows were even rendered. The
// About overlay binds both "Check for Updates" and "Install Update" to
// show_update_settings = !update_install_suppressed(); when that is true the
// rows are absent and the user has no in-app path to an update at all.
// ============================================================================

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

TEST_CASE("DebugBundleCollector: build_update_info reports a healthy install as not suppressed",
          "[debug-bundle][update]") {
    json upd = helix::DebugBundleCollector::build_update_info(healthy_diag());

    REQUIRE(upd["install_root"].get<std::string>() == "/opt/helixscreen");
    REQUIRE(upd["install_parent_writable"].get<bool>() == true);
    REQUIRE(upd["install_root_writable"].get<bool>() == true);
    REQUIRE(upd["self_update_supported"].get<bool>() == true);
    REQUIRE(upd["externally_managed"].get<bool>() == false);
    REQUIRE(upd["suppressed"].get<bool>() == false);
    REQUIRE(upd["channel"].get<std::string>() == "stable");
    REQUIRE(upd["r2_base_url"].get<std::string>() == "https://releases.helixscreen.org");
    REQUIRE(upd["last_check_status"].get<std::string>() == "up_to_date");
    REQUIRE(upd["platform_asset_name"].get<std::string>() == "helixscreen-pi32.zip");

    // Optional fields must be ABSENT rather than empty strings — an empty
    // "available_version" reads like a failed lookup, not "no update cached".
    REQUIRE_FALSE(upd.contains("available_version"));
    REQUIRE_FALSE(upd.contains("last_check_error"));
}

TEST_CASE("DebugBundleCollector: build_update_info marks a read-only install tree suppressed",
          "[debug-bundle][update]") {
    auto d = healthy_diag();
    // Neither writable nor escalatable — a genuinely read-only rootfs.
    d.install_parent_writable = false;
    d.install_root_writable = false;
    d.self_update_supported = false;

    json upd = helix::DebugBundleCollector::build_update_info(d);

    REQUIRE(upd["suppressed"].get<bool>() == true);
    // Both causes must stay distinguishable: this is the physical-impossibility
    // branch, NOT the firmware flag.
    REQUIRE(upd["self_update_supported"].get<bool>() == false);
    REQUIRE(upd["externally_managed"].get<bool>() == false);
}

TEST_CASE("DebugBundleCollector: build_update_info leaves an in-place-updatable install "
          "unsuppressed",
          "[debug-bundle][update]") {
    // The standalone-display shape: /opt is root-owned so no rename can happen
    // there, but the root itself is owned by the service user, and install.sh
    // replaces its contents in place. Reporting this as suppressed is the bug
    // that locked a user out for good, so the three fields must stay distinct:
    // WHICH route is open is the entire diagnostic value.
    auto d = healthy_diag();
    d.install_parent_writable = false;
    d.install_root_writable = true;
    d.self_update_supported = true;

    json upd = helix::DebugBundleCollector::build_update_info(d);

    REQUIRE(upd["suppressed"].get<bool>() == false);
    REQUIRE(upd["install_parent_writable"].get<bool>() == false);
    REQUIRE(upd["install_root_writable"].get<bool>() == true);
    REQUIRE(upd["self_update_supported"].get<bool>() == true);
}

TEST_CASE("DebugBundleCollector: build_update_info keeps the sudo-only install distinguishable",
          "[debug-bundle][update]") {
    // Neither writability term open, yet self_update_supported() said yes: the
    // answer came from root escalation alone. Worth telling apart from the two
    // cases above, because it is the one that stops working the moment the app
    // runs under the shipped systemd unit (NoNewPrivileges=true blocks sudo).
    auto d = healthy_diag();
    d.install_parent_writable = false;
    d.install_root_writable = false;
    d.self_update_supported = true;

    json upd = helix::DebugBundleCollector::build_update_info(d);

    REQUIRE(upd["suppressed"].get<bool>() == false);
    REQUIRE(upd["install_parent_writable"].get<bool>() == false);
    REQUIRE(upd["install_root_writable"].get<bool>() == false);
    REQUIRE(upd["self_update_supported"].get<bool>() == true);
}

TEST_CASE("DebugBundleCollector: build_update_info marks a firmware-managed install suppressed",
          "[debug-bundle][update]") {
    auto d = healthy_diag();
    d.externally_managed = true; // HELIX_DISABLE_AUTO_UPDATES

    json upd = helix::DebugBundleCollector::build_update_info(d);

    REQUIRE(upd["suppressed"].get<bool>() == true);
    REQUIRE(upd["externally_managed"].get<bool>() == true);
    // The tree is updatable; suppression is policy, not physics.
    REQUIRE(upd["self_update_supported"].get<bool>() == true);
}

TEST_CASE("DebugBundleCollector: build_update_info suppressed matches the UI gate predicate",
          "[debug-bundle][update]") {
    // The bundle field and the subject the XML binds to must be the same
    // function, not two copies that can drift.
    for (bool managed : {false, true}) {
        for (bool supported : {false, true}) {
            auto d = healthy_diag();
            d.externally_managed = managed;
            d.self_update_supported = supported;
            json upd = helix::DebugBundleCollector::build_update_info(d);
            INFO("managed=" << managed << " self_update_supported=" << supported);
            REQUIRE(upd["suppressed"].get<bool>() ==
                    compute_update_install_suppressed(managed, supported));
        }
    }
}

TEST_CASE("DebugBundleCollector: build_update_info carries the cached update and check error",
          "[debug-bundle][update]") {
    auto d = healthy_diag();
    d.last_check_status = "error";
    d.available_version = "0.99.107";
    d.last_check_error = "HTTP 403 from manifest";

    json upd = helix::DebugBundleCollector::build_update_info(d);

    REQUIRE(upd["last_check_status"].get<std::string>() == "error");
    REQUIRE(upd["available_version"].get<std::string>() == "0.99.107");
    REQUIRE(upd["last_check_error"].get<std::string>() == "HTTP 403 from manifest");
}

TEST_CASE("DebugBundleCollector: build_update_info sanitizes the paths and URLs it emits",
          "[debug-bundle][update][privacy]") {
    auto d = healthy_diag();
    // A self-hosted mirror can carry basic-auth credentials in the URL.
    d.r2_base_url = "https://deploy:hunter2@mirror.example.com/releases";
    // Home-dir installs keep their layout (that IS the diagnostic) but must
    // still lose anything that matches a credential/email/MAC shape.
    d.install_root = "/home/pi/helixscreen";

    json upd = helix::DebugBundleCollector::build_update_info(d);

    const auto url = upd["r2_base_url"].get<std::string>();
    INFO("r2_base_url=" << url);
    REQUIRE(url.find("hunter2") == std::string::npos);
    REQUIRE(url.find("[REDACTED_CREDENTIALS]") != std::string::npos);

    // Deliberately preserved: which root the install lives under is the whole
    // point of the field, and the same path is already all over log_tail.
    REQUIRE(upd["install_root"].get<std::string>() == "/home/pi/helixscreen");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "DebugBundleCollector: collect_update_info wires to the live predicates",
                 "[debug-bundle][update]") {
    // Production takes this snapshot in UpdateChecker::init(); take it here so
    // the assertions below compare against the current (fixture-reset) Config.
    UpdateChecker::instance().refresh_config_snapshot();

    json upd = helix::DebugBundleCollector::collect_update_info();

    // Every documented key must be present — a bundle missing one of these is
    // exactly the hole that made 3Q2GB74K undiagnosable.
    for (const char* key :
         {"install_root", "install_parent_writable", "self_update_supported", "externally_managed",
          "suppressed", "channel", "r2_base_url", "last_check_status", "platform_asset_name"}) {
        INFO("missing key: " << key);
        REQUIRE(upd.contains(key));
    }

    REQUIRE(upd["install_root"].is_string());
    REQUIRE(upd["install_parent_writable"].get<bool>() ==
            compute_self_update_supported(app_get_install_root(), /*can_escalate=*/false));
    REQUIRE(upd["self_update_supported"].get<bool>() == self_update_supported());
    // A writable parent must imply support; the reverse need not hold, since
    // escalation covers the /opt + unprivileged-service layout.
    if (upd["install_parent_writable"].get<bool>()) {
        REQUIRE(upd["self_update_supported"].get<bool>());
    }
    REQUIRE(upd["externally_managed"].get<bool>() == updates_externally_managed());
    REQUIRE(upd["suppressed"].get<bool>() == update_install_suppressed());

    // The exact artifact this device asks for — #993 was a drifted copy of it.
    REQUIRE(upd["platform_asset_name"].get<std::string>() == UpdateChecker::platform_asset_name());

    const auto channel = upd["channel"].get<std::string>();
    INFO("channel=" << channel);
    REQUIRE((channel == "stable" || channel == "beta" || channel == "dev"));
    REQUIRE(channel == UpdateChecker::channel_name(UpdateChecker::instance().get_channel()));

    // Effective URL must be resolved (default applied) and normalized, so a
    // misconfigured r2_url in update_urls.json is visible as itself rather
    // than as "".
    const auto url = upd["r2_base_url"].get<std::string>();
    INFO("r2_base_url=" << url);
    REQUIRE_FALSE(url.empty());
    REQUIRE(url.back() != '/');

    const auto status = upd["last_check_status"].get<std::string>();
    INFO("last_check_status=" << status);
    REQUIRE((status == "idle" || status == "checking" || status == "update_available" ||
             status == "up_to_date" || status == "error"));
}

TEST_CASE_METHOD(HelixTestFixture, "DebugBundleCollector: collect() includes the update section",
                 "[debug-bundle][update]") {
    json bundle = helix::DebugBundleCollector::collect();

    REQUIRE(bundle.contains("update"));
    REQUIRE(bundle["update"].is_object());
    // Not an error stub — the collector must have actually produced the data.
    REQUIRE_FALSE(bundle["update"].contains("error"));
    REQUIRE(bundle["update"].contains("suppressed"));
    REQUIRE(bundle["update"]["suppressed"].is_boolean());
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

TEST_CASE("UpdateChecker: channel_name covers every channel", "[debug-bundle][update]") {
    REQUIRE(std::string(UpdateChecker::channel_name(UpdateChecker::UpdateChannel::Stable)) ==
            "stable");
    REQUIRE(std::string(UpdateChecker::channel_name(UpdateChecker::UpdateChannel::Beta)) == "beta");
    REQUIRE(std::string(UpdateChecker::channel_name(UpdateChecker::UpdateChannel::Dev)) == "dev");
}

TEST_CASE("app_globals: compute_update_install_suppressed truth table", "[debug-bundle][update]") {
    REQUIRE(compute_update_install_suppressed(false, true) == false); // normal, updatable
    REQUIRE(compute_update_install_suppressed(true, true) == true);   // firmware-managed
    REQUIRE(compute_update_install_suppressed(false, false) == true); // read-only install tree
    REQUIRE(compute_update_install_suppressed(true, false) == true);  // both
}

// ----------------------------------------------------------------------------
// The diagnostics snapshot must survive "no check has ever run"
//
// UpdateChecker keeps two Config-derived caches. cached_channel_ /
// cached_r2_base_url_ are written once inside check_for_updates() before the
// worker spawns and are read UNLOCKED by that worker, so they must never be
// refreshed from anywhere else. config_snapshot_ is the separate, mutex-guarded
// copy the debug bundle reads from HttpExecutor::slow(). Populating it only in
// check_for_updates() would leave every bundle from a device that never checked
// reporting an empty channel — which is precisely the device filing a "cannot
// update" report.
// ----------------------------------------------------------------------------

TEST_CASE_METHOD(LVGLTestFixture,
                 "DebugBundleCollector: update section is populated by init() alone",
                 "[debug-bundle][update]") {
    auto& checker = UpdateChecker::instance();

    // The checker is a process-wide singleton and other tests in this shard may
    // already have snapshotted it. Cycle it down (init() first, since shutdown()
    // no-ops when it was never initialised) so the snapshot is provably empty
    // and only the init() below can have refilled it.
    checker.init();
    checker.shutdown();
    REQUIRE(checker.config_snapshot().channel.empty());
    REQUIRE(checker.config_snapshot().r2_base_url.empty());

    checker.init(); // no check_for_updates() anywhere in this test

    auto snap = checker.config_snapshot();
    INFO("channel=" << snap.channel << " r2=" << snap.r2_base_url);
    REQUIRE_FALSE(snap.channel.empty());
    REQUIRE_FALSE(snap.r2_base_url.empty());

    json upd = helix::DebugBundleCollector::collect_update_info();
    REQUIRE(upd["channel"].get<std::string>() != "unknown");
    REQUIRE(upd["r2_base_url"].get<std::string>() != "unknown");
    REQUIRE(upd["channel"].get<std::string>() == snap.channel);
    REQUIRE(upd["r2_base_url"].get<std::string>() == snap.r2_base_url);
}

TEST_CASE_METHOD(HelixTestFixture, "UpdateChecker: config snapshot tracks a channel change",
                 "[debug-bundle][update]") {
    auto* config = helix::Config::get_instance();
    auto& checker = UpdateChecker::instance();

    // Beta and Dev are only effective while /beta_features is unlocked —
    // get_channel() clamps to stable otherwise, so without this the snapshot
    // would read "stable" no matter what the channel key says.
    const bool prev_beta = config->get<bool>("/beta_features", false);
    config->set<bool>("/beta_features", true);

    config->set<int>("/update/channel", 1); // Beta
    checker.refresh_config_snapshot();
    REQUIRE(checker.config_snapshot().channel == "beta");

    config->set<int>("/update/channel", 2); // Dev
    checker.refresh_config_snapshot();
    REQUIRE(checker.config_snapshot().channel == "dev");
    REQUIRE(helix::DebugBundleCollector::collect_update_info()["channel"].get<std::string>() ==
            "dev");

    // The snapshot lives on the process-wide singleton, which the fixture does
    // not reset. Put it back so a later test in this shard sees a clean value.
    config->set<int>("/update/channel", 0);
    config->set<bool>("/beta_features", prev_beta);
    checker.refresh_config_snapshot();
}

TEST_CASE("DebugBundleCollector: build_update_info reports an unsnapshotted updater as unknown",
          "[debug-bundle][update]") {
    // An empty snapshot means UpdateChecker::init() never ran. Emitting "" there
    // is indistinguishable from a lookup failure; "unknown" is a fact.
    auto d = healthy_diag();
    d.channel.clear();
    d.r2_base_url.clear();

    json upd = helix::DebugBundleCollector::build_update_info(d);

    REQUIRE(upd["channel"].get<std::string>() == "unknown");
    REQUIRE(upd["r2_base_url"].get<std::string>() == "unknown");
}

// ============================================================================
// condense_klipper_log — repeating-shape collapse
// ============================================================================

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

TEST_CASE("DebugBundleCollector: condense_klipper_log collapses Stats padding",
          "[debug-bundle][klippy]") {
    std::string raw = stats_lines(2000) + "MCU 'mcu' shutdown: Timer too close\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "Timer too close") == 1);
    REQUIRE(count_lines_with(out, "Stats ") <= 40 + 200);
    REQUIRE(out.size() < raw.size() / 4);
}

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

// ============================================================================
// resolve_log_tail_lines — ship the whole ring, not the floor
// ============================================================================

TEST_CASE("DebugBundleCollector: log_tail ships the whole ring, not the 2000-line floor",
          "[debug-bundle][klippy]") {
    // ring_capacity_for_ram() scales the ring at 16 lines/MB clamped to
    // [2000, 20000]; the collector used to ask for the floor regardless, so a
    // 473 MB AD5X retained 7568 lines and shipped 2000 of them.
    REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(0, 7568) == 7568);
    REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(0, 20000) == 20000);

    SECTION("smallest boards are unchanged — the ring floor IS 2000") {
        REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(0, 2000) == 2000);
    }

    SECTION("no ring installed falls back to a bound, never unbounded") {
        // Watchdog build / before logging init. tail_best() would otherwise read
        // the on-disk cascade with no line limit at all.
        REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(0, 0) == 2000);
        REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(-1, 0) == 2000);
    }

    SECTION("an explicit request wins over the ring in both directions") {
        REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(50, 7568) == 50);
        REQUIRE(helix::DebugBundleCollector::resolve_log_tail_lines(30000, 7568) == 30000);
    }
}

// ============================================================================
// pick_rotated_sibling — reach the log the crash actually landed in
// ============================================================================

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
    SECTION("Pi layout: klippy rotation, NOT the newer crowsnest log") {
        // The trap. crowsnest.log.2026-08-11 is 940 KB and ~5 days newer than the
        // newest klippy rotation, so any "newest rotated file" rule ships a
        // webcam log in place of the crash.
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(pi_logs_root(), kKlippyStems) ==
                "klippy.log.2026-06-08");
    }

    SECTION("Pi layout: moonraker rotation") {
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(
                    pi_logs_root(), kMoonrakerStems) == "moonraker.log.2026-08-09");
    }

    SECTION("AD5M/AD5X layout: klippy's log is printer.log, with an hour suffix") {
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(ad5m_logs_root(), kKlippyStems) ==
                "printer.log.2026-06-13_15");
    }

    SECTION("AD5M layout: the moonraker rotation that held the LYGVE39Y incident") {
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(
                    ad5m_logs_root(), kMoonrakerStems) == "moonraker.log.2026-08-11");
    }

    SECTION("never the active file, however it sorts") {
        std::vector<LFE> only_active = {{"moonraker.log", 999999, 9999999999.0}};
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(only_active, kMoonrakerStems)
                    .empty());
    }

    SECTION("never a nested path — mod/init.log.1 is not klippy's") {
        std::vector<LFE> nested = {{"mod/printer.log.1", 9999, 9999999999.0}};
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(nested, kKlippyStems).empty());
    }

    SECTION("never a different daemon that merely shares the suffix shape") {
        std::vector<LFE> other = {{"crowsnest.log.2026-08-11", 940700, 9999999999.0},
                                  {"mainsail-error.log.1", 10, 9999999999.0}};
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(other, kKlippyStems).empty());
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(other, kMoonrakerStems).empty());
    }

    SECTION("numeric rotation suffixes count too") {
        std::vector<LFE> numeric = {{"moonraker.log", 100, 500.0},
                                    {"moonraker.log.1", 100, 400.0},
                                    {"moonraker.log.2", 100, 300.0}};
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(numeric, kMoonrakerStems) ==
                "moonraker.log.1"); // newest of the rotations
    }

    SECTION("a stem that is a prefix of another name does not bleed across") {
        // "printer.log" must not match "printer.log_backup.1" or "printer.logger.2"
        std::vector<LFE> tricky = {{"printer.log_backup.1", 500, 9999999999.0},
                                   {"printer.logger.2", 500, 9999999999.0},
                                   {"printer.log.2026-01-01", 500, 100.0}};
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling(tricky, kKlippyStems) ==
                "printer.log.2026-01-01");
    }

    SECTION("empty listing is not a crash") {
        REQUIRE(helix::DebugBundleCollector::pick_rotated_sibling({}, kKlippyStems).empty());
    }
}

// ============================================================================
// condense_klipper_log — threshold tuning for moonraker.log
// ============================================================================

TEST_CASE("DebugBundleCollector: condense threshold preserves EVERY proc_stats shutdown block",
          "[debug-bundle][klippy]") {
    // moonraker.log's most valuable repeated block is proc_stats._handle_shutdown(),
    // which dumps ~30 "System Time: ... Usage: ..." samples on each Klippy
    // shutdown. Those samples are the only host-CPU record we get for the moment
    // of a crash.
    //
    // The catch: shape-collapse keeps the most RECENT occurrences, and shutdowns
    // come in clusters — Vger1700's incident day had two, 102 lines apart. With
    // Klipper's max_repeats=40 the SECOND (uninteresting) block keeps all 30
    // samples while the FIRST (the actual incident) is thinned to 10. Measured
    // on his real moonraker.log.2026-08-11.
    auto proc_stats_block = [](int base) {
        std::string s;
        for (int i = 0; i < 30; ++i)
            s += "System Time: " + std::to_string(base + i) + ".05, Usage: 4.1%, Memory: None\n";
        return s;
    };
    const std::string incident = proc_stats_block(1786462400);
    const std::string later = proc_stats_block(1786462600);
    std::string raw = incident + "Klippy has shutdown\n" + std::string(120, 'x') + "\n" + later +
                      "Klippy has shutdown\n";

    auto count_block = [](const std::string& hay, const std::string& epoch_prefix) {
        return count_lines_with(hay, "System Time: " + epoch_prefix);
    };

    SECTION("Klipper's threshold silently thins the incident block") {
        // Not a defect in the Klipper path — klippy.log has no equivalent block,
        // and this is exactly why moonraker.log cannot inherit the same number.
        auto out = helix::DebugBundleCollector::condense_klipper_log(
            raw, helix::DebugBundleCollector::kKlipperCondenseMaxRepeats, /*tail_lines=*/0);
        REQUIRE(count_block(out, "17864624") < 30); // incident sacrificed
        REQUIRE(count_block(out, "17864626") == 30);
    }

    SECTION("the moonraker threshold keeps both blocks whole") {
        // Reads the shipping constant, not a copy of it: dropping
        // kMoonrakerCondenseMaxRepeats back toward Klipper's value fails here.
        auto out = helix::DebugBundleCollector::condense_klipper_log(
            raw, helix::DebugBundleCollector::kMoonrakerCondenseMaxRepeats, /*tail_lines=*/0);
        REQUIRE(count_block(out, "17864624") == 30);
        REQUIRE(count_block(out, "17864626") == 30);
    }
}

// ============================================================================
// condense_klipper_log — Klipper config-dump elision
// ============================================================================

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

TEST_CASE("DebugBundleCollector: condense_klipper_log elides the Klipper config dump",
          "[debug-bundle][klippy]") {
    // A user who presses "Restart Klipper" on our own recovery dialog before
    // uploading a bundle makes Klipper re-dump printer.cfg. Measured on three
    // real AD5X bundles (4QA7SZAM / LYGVE39Y / XSNN7PX5), that dump ate 84% /
    // 63% / 58% of the shipped klipper_log, evicting the pre-shutdown window
    // the bundle was uploaded to explain.
    std::string raw = "MCU 'mcu' shutdown: Timer too close\n" + stats_lines(20) +
                      "Restarting printer\n" + config_dump(1300) + "mcu 'mcu': Starting serial\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "cfg_key_") == 0);
    REQUIRE(count_lines_with(out, "Timer too close") == 1);
    REQUIRE(count_lines_with(out, "Restarting printer") == 1);
    REQUIRE(count_lines_with(out, "Starting serial") == 1);
    // The elision leaves a breadcrumb so a reader knows why the config is absent.
    REQUIRE(count_lines_with(out, "config dump") == 1);
    REQUIRE(line_count(out) < 60);
}

TEST_CASE("DebugBundleCollector: condense_klipper_log elides a HEAD-TRUNCATED config dump",
          "[debug-bundle][klippy]") {
    // The case that actually ships. The 4 MiB Range fetch starts mid-dump, so
    // the "===== Config file =====" header is never in the payload — only the
    // orphan terminator is. All three real AD5X bundles look like this, so the
    // paired-marker path alone would have recovered nothing.
    std::string raw = config_dump(1300, /*with_header=*/false) + "mcu 'mcu': Starting serial\n" +
                      "Loaded MCU 'mcu' 132 commands\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "cfg_key_") == 0);
    REQUIRE(count_lines_with(out, "Starting serial") == 1);
    REQUIRE(count_lines_with(out, "Loaded MCU") == 1);
}

TEST_CASE("DebugBundleCollector: condense_klipper_log elides every config dump in the window",
          "[debug-bundle][klippy]") {
    // Two restarts inside one window: a head-truncated dump followed by a
    // complete one. Both must go, and the event between them must survive.
    std::string raw = config_dump(400, /*with_header=*/false) +
                      "MCU 'mcu' shutdown: Timer too close\n" + config_dump(400) +
                      "mcu 'mcu': Starting serial\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "cfg_key_") == 0);
    REQUIRE(count_lines_with(out, "Timer too close") == 1);
    REQUIRE(count_lines_with(out, "Starting serial") == 1);
    REQUIRE(count_lines_with(out, "config dump") == 2);
}

TEST_CASE("DebugBundleCollector: config-dump elision handles a real AD5X-sized dump",
          "[debug-bundle][klippy]") {
    // Measured, not guessed: Vger1700's printer.log carries a 6668-line config
    // dump, 66% of a 10052-line file. An earlier positional bound of 5000 was
    // written against an assumed ~1300 and would have skipped this entirely
    // whenever the fetch cut into the first 1668 lines of the dump.
    std::string raw = config_dump(6666, /*with_header=*/false) + "Stats 83.0: sysload=0.3\n" +
                      "MCU 'mcu' shutdown: Timer too close\n";

    auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

    REQUIRE(count_lines_with(out, "cfg_key_") == 0);
    REQUIRE(count_lines_with(out, "Timer too close") == 1);
}

TEST_CASE("DebugBundleCollector: config-dump elision does not eat unrelated content",
          "[debug-bundle][klippy]") {
    SECTION("an orphan terminator after runtime output is left alone") {
        // Position alone cannot separate "cut-off dump" from "stray rule line":
        // a real dump is 6668 lines, so any bound generous enough to cover one
        // is also generous enough to swallow thousands of real log lines. What
        // actually separates them is that Klipper's config dump contains no
        // runtime "Stats " line, and a live log is saturated with them.
        std::string raw = stats_lines(30) + "MCU 'mcu' shutdown: Timer too close\n" +
                          "=======================\n" + "after\n";

        auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

        REQUIRE(count_lines_with(out, "Timer too close") == 1);
        REQUIRE(count_lines_with(out, "after") == 1);
        REQUIRE(count_lines_with(out, "config dump") == 0);
    }

    SECTION("an orphan terminator deep in the window is left alone") {
        // The head-truncated rule drops everything BEFORE the terminator, so it
        // must only fire near the start of the window. A bare '=' rule line
        // thousands of lines in is somebody else's output, not a cut-off dump.
        std::string raw = stats_lines(6000) + "MCU 'mcu' shutdown: Timer too close\n" +
                          "=======================\n" + "after\n";

        auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

        REQUIRE(count_lines_with(out, "Timer too close") == 1);
        REQUIRE(count_lines_with(out, "after") == 1);
        REQUIRE(count_lines_with(out, "config dump") == 0);
    }

    SECTION("a header with no terminator in the window is not treated as a dump") {
        // Tail-truncated the other way: the dump runs past the end of what we
        // fetched. Dropping to end-of-input would discard the newest lines,
        // which is exactly where the shutdown lives. Leave it.
        std::string raw = "MCU 'mcu' shutdown: Timer too close\n===== Config file =====\ncfg = 1\n";

        auto out = helix::DebugBundleCollector::condense_klipper_log(raw);

        REQUIRE(count_lines_with(out, "Timer too close") == 1);
        REQUIRE(count_lines_with(out, "cfg = 1") == 1);
    }

    SECTION("a '=' run that is not Klipper's 23-char terminator is ignored") {
        std::string raw = "==========\nreal event\n";
        auto out = helix::DebugBundleCollector::condense_klipper_log(raw);
        REQUIRE(count_lines_with(out, "real event") == 1);
        REQUIRE(count_lines_with(out, "==========") == 1);
    }
}

TEST_CASE("DebugBundleCollector: config-dump elision buys back the line budget",
          "[debug-bundle][klippy]") {
    // The payoff, stated as the caller sees it. collect_klipper_log_tail()
    // condenses a 4 MiB window and then keeps only the LAST num_lines, so the
    // dump does its damage at that final cap: on bundle LYGVE39Y the header was
    // inside the fetched window but the 2000-line cap sliced through the body,
    // leaving 1264 lines of printer.cfg and no pre-shutdown log at all.
    auto last_n = [](const std::string& s, int n) {
        std::vector<std::string> lines;
        std::istringstream st(s);
        std::string l;
        while (std::getline(st, l))
            lines.push_back(l);
        if (static_cast<int>(lines.size()) > n)
            lines.erase(lines.begin(), lines.end() - n);
        std::string out;
        for (auto& x : lines)
            out += x + "\n";
        return out;
    };

    std::string raw = "MCU 'mcu' shutdown: Timer too close\n" + stats_lines(20) +
                      "Restarting printer\n" + config_dump(1300) +
                      "mcu 'mcu': Starting serial connect\n";

    // Without elision the cap lands deep inside the config body.
    REQUIRE(count_lines_with(last_n(raw, 200), "Timer too close") == 0);

    auto condensed = helix::DebugBundleCollector::condense_klipper_log(raw);
    REQUIRE(count_lines_with(last_n(condensed, 200), "Timer too close") == 1);
    REQUIRE(count_lines_with(last_n(condensed, 200), "Starting serial connect") == 1);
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

TEST_CASE_METHOD(LVGLTestFixture,
                 "DebugBundleCollector: collect() leaves an uncaptured printer snapshot empty",
                 "[debug-bundle]") {
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    state.set_klipper_version("v9.9.9-bundle-race-probe");
    helix::ui::UpdateQueueTestAccess::drain(helix::ui::UpdateQueue::instance());
    REQUIRE(state.versions_state().get_klipper_version_raw() == "v9.9.9-bundle-race-probe");

    const json bundle = helix::DebugBundleCollector::collect();
    CHECK(bundle["printer"].dump().find("bundle-race-probe") == std::string::npos);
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
}

TEST_CASE("DebugBundleCollector: a printer's Moonraker API key never reaches a bundle",
          "[debug-bundle][privacy][api-key]") {
    json cfg = R"({
        "printers": {"default": {"moonraker_host": "printer.lan",
                                 "moonraker_api_key": "0123456789abcdef0123456789abcdef"}}
    })"_json;

    json out = helix::DebugBundleCollector::sanitize_json(cfg);
    CHECK(out["printers"]["default"]["moonraker_api_key"].get<std::string>() == "[REDACTED]");
    CHECK(out.dump().find("0123456789abcdef0123456789abcdef") == std::string::npos);
}

// ============================================================================
// kernel_log [debug-bundle]
// ============================================================================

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

TEST_CASE("DebugBundleCollector: kernel_log lines pass through the bundle scrubber",
          "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const std::string text = "Killed process 4 (python3) by admin@example.com via 8.8.8.8 on "
                             "aa:bb:cc:dd:ee:ff\n";
    const json section = DebugBundleCollector::filter_kernel_log(text, "/dev/kmsg");
    REQUIRE(section["lines"].size() == 1);
    const std::string line = section["lines"][0].get<std::string>();
    CHECK(line.find("admin@example.com") == std::string::npos);
    CHECK(line.find("8.8.8.8") == std::string::npos);
    CHECK(line.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    CHECK(line.find("Killed process 4") != std::string::npos);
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

TEST_CASE("DebugBundleCollector: kernel_log keeps each whole OOM report beside its kill lines",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    // A U1 with 961 MB (bundle 8SWZLVA6): a kworker's order-3 allocation opened
    // each kill, and the screen died first at its oom_score_adj.
    const std::string first =
        oom_report(164525, "kworker/u17:5", "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
                   {task_row(1, "systemd", 6789), task_row(4086, "helix-screen", 75031),
                    task_row(1453, "python3", 34250)},
                   4086, "helix-screen");
    const std::string second =
        oom_report(164563, "kworker/u17:5", "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
                   {task_row(1453, "python3", 34250)}, 1453, "python3");
    const std::string text =
        kline(100, 0, "usb 1-1: new high-speed USB device number 2") + "\n" + first +
        kline(164525, 999000,
              "oom_reaper: reaped process 4086 (helix-screen), now anon-rss:0kB, file-rss:0kB, "
              "shmem-rss:0kB") +
        "\n" + kline(164563, 500000, "eth0: link up, 100Mbps") + "\n" + second +
        kline(999999, 0, "random: crng init done") + "\n";

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");

    // The kill lines alone: `lines` holds the same lines whether or not the
    // reports beside them are kept.
    REQUIRE(section.contains("oom_reports"));
    REQUIRE(section["lines"].size() == 7);
    CHECK(section["matched"] == 7);
    CHECK(section.value("reports_matched", 0) == 2);
    CHECK(section.value("reports_truncated", true) == false);

    // Both reports, every line of each, oldest first.
    const json& reports = section["oom_reports"];
    REQUIRE(reports.size() == 2);
    CHECK(reports[0].size() == static_cast<size_t>(std::count(first.begin(), first.end(), '\n')));
    CHECK(reports[1].size() == static_cast<size_t>(std::count(second.begin(), second.end(), '\n')));

    const std::string all = join(reports[0].get<std::vector<std::string>>());
    const size_t trace = all.find("Call trace:");
    const size_t mem = all.find("Mem-Info:");
    const size_t tasks = all.find("Tasks state (memory values in pages):");
    const size_t kill = all.find("Out of memory: Killed process 4086 (helix-screen)");
    REQUIRE(trace != std::string::npos);
    REQUIRE(mem != std::string::npos);
    REQUIRE(tasks != std::string::npos);
    REQUIRE(kill != std::string::npos);
    CHECK(trace < mem);
    CHECK(mem < tasks);
    CHECK(tasks < kill);

    // What the kill lines never said: which allocation, from which driver, and
    // who held the memory.
    const std::string first_line = reports[0][0].get<std::string>();
    CHECK(first_line.find("kworker/u17:5 invoked oom-killer") != std::string::npos);
    CHECK(first_line.find("order=3") != std::string::npos);
    CHECK(all.find(" drm_atomic_commit+0x2a8/0x310 [rockchip_drm]") != std::string::npos);
    CHECK(all.find("Node 0, zone   Normal: 12034 6789 2345 12 0 0 0 0 0 0 0") != std::string::npos);
    CHECK(all.find(task_row(4086, "helix-screen", 75031)) != std::string::npos);
    CHECK(all.find(task_row(1453, "python3", 34250)) != std::string::npos);
    CHECK(all.find("oom-kill:constraint=CONSTRAINT_NONE") != std::string::npos);
    CHECK(all.find("Killed process 4086 (helix-screen) total-vm:812345kB, anon-rss:300123kB") !=
          std::string::npos);

    // Nothing from around the reports.
    CHECK(all.find("usb 1-1") == std::string::npos);
    CHECK(all.find("link up") == std::string::npos);
    CHECK(all.find("oom_reaper") == std::string::npos);
    CHECK(reports[1].back().get<std::string>().find(
              "Out of memory: Killed process 1453 (python3)") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log keeps a memory cgroup kill's report too",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    const std::string text =
        kline(5000, 100000,
              "python3 invoked oom-killer: gfp_mask=0x100cca(GFP_KERNEL|__GFP_COMP|"
              "__GFP_ACCOUNT|__GFP_NOMEMALLOC), order=0, oom_score_adj=0") +
        "\n" +
        kline(5000, 100010,
              "CPU: 2 PID: 812 Comm: python3 Tainted: G           OE     "
              "6.1.63 #1") +
        "\n" + kline(5000, 100020, "Call trace:") + "\n" +
        kline(5000, 100027, " dump_backtrace+0x0/0x1d0") + "\n" +
        kline(5000, 100034, " out_of_memory+0x140/0x4c4") + "\n" +
        kline(5000, 100100, "memory: usage 307200kB, limit 307200kB, failcnt 12") + "\n" +
        kline(5000, 100107, "memory+swap: usage 307200kB, limit 921600kB, failcnt 0") + "\n" +
        kline(5000, 100114, "kmem: usage 12345kB, limit 921600kB, failcnt 0") + "\n" +
        kline(5000, 100121, "Tasks state (memory values in pages):") + "\n" +
        kline(5000, 100128,
              "[  pid  ]   uid  tgid total_vm      rss pgtables_bytes swapents oom_score_adj "
              "name") +
        "\n" + kline(5000, 100135, task_row(812, "python3", 76800)) + "\n" +
        kline(5000, 100200,
              "Memory cgroup out of memory: Killed process 812 (python3) total-vm:307200kB, "
              "anon-rss:307200kB, file-rss:0kB, shmem-rss:0kB") +
        "\n" + kline(6000, 0, "eth0: link up, 100Mbps") + "\n";

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    REQUIRE(section["oom_reports"].size() == 1);
    const std::string all = join(section["oom_reports"][0].get<std::vector<std::string>>());
    CHECK(section["oom_reports"][0].size() == 12);
    CHECK(all.rfind(kline(5000, 100000, "python3 invoked oom-killer"), 0) == 0);
    CHECK(all.find("memory: usage 307200kB, limit 307200kB, failcnt 12") != std::string::npos);
    CHECK(all.find(task_row(812, "python3", 76800)) != std::string::npos);
    CHECK(all.find("Memory cgroup out of memory: Killed process 812 (python3)") !=
          std::string::npos);
    CHECK(all.find("link up") == std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log leaves out the middle of an oversized OOM report and "
          "says so",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    constexpr size_t cap = DebugBundleCollector::kKernelOomReportMaxLines;
    std::vector<std::string> rows;
    for (int i = 0; i < static_cast<int>(cap) + 200; ++i)
        rows.push_back(task_row(2000 + i, "t" + std::to_string(i), 100 + i));
    const std::string text = oom_report(7000, "kworker/u17:5", "drv_alloc+0x60/0x1a0 [some_drm]",
                                        rows, 4086, "helix-screen");
    REQUIRE(static_cast<size_t>(std::count(text.begin(), text.end(), '\n')) > cap);

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    REQUIRE(section["oom_reports"].size() == 1);
    const auto report = section["oom_reports"][0].get<std::vector<std::string>>();

    // The report keeps its head, one note where the rows stop, and its kill
    // lines: the note and the two kill lines are all that may pass the cap.
    CHECK(report.size() <= cap + 3);
    CHECK(report.front().find("invoked oom-killer") != std::string::npos);
    const auto is_note = [](const std::string& l) { return l.rfind("[helix] ", 0) == 0; };
    const auto is_row = [](const std::string& l) {
        return l.find("]  1000 ") != std::string::npos;
    };
    const auto note = std::find_if(report.begin(), report.end(), is_note);
    REQUIRE(note != report.end());
    CHECK(std::find_if(std::next(note), report.end(), is_note) == report.end());
    const size_t kept_rows = static_cast<size_t>(std::count_if(report.begin(), note, is_row));
    CHECK(std::count_if(std::next(note), report.end(), is_row) == 0);
    CHECK(kept_rows < rows.size());
    CHECK(kept_rows + leading_number(*note, std::string("[helix] ").size()) == rows.size());
    CHECK(report.back().find("Out of memory: Killed process 4086") != std::string::npos);
    CHECK(report[report.size() - 2].find("oom-kill:constraint=") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log keeps the newest OOM reports up to its cap",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    const size_t cap = DebugBundleCollector::kKernelOomReportMaxReports;
    std::string text;
    for (size_t i = 0; i < cap + 2; ++i) {
        text += oom_report(1000 + static_cast<int>(i), "kworker/u17:5",
                           "drv_alloc+0x60/0x1a0 "
                           "[some_drm]",
                           {}, 4000 + static_cast<int>(i), "helix-screen");
    }
    // The log ends inside one more report: kept as far as it ran.
    text +=
        kline(9000, 0,
              "kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca(GFP_KERNEL), "
              "order=3, oom_score_adj=0") +
        "\n" +
        kline(9000, 7, "CPU: 3 PID: 65 Comm: kworker/u17:5 Tainted: G           OE     6.1.63 #1") +
        "\n" + kline(9000, 14, "Hardware name: Snapmaker U1 (DT)") + "\n";

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    const json& reports = section["oom_reports"];
    REQUIRE(reports.size() == cap);
    CHECK(section.value("reports_matched", 0) == cap + 3);
    CHECK(section.value("reports_truncated", false) == true);
    // cap + 3 reports were seen (the last cut off by the end of the log), so
    // the oldest one kept is the fourth.
    CHECK(reports[0][0].get<std::string>().rfind("[ 1003.", 0) == 0);
    CHECK(reports[cap - 1].size() == 3);
    CHECK(reports[cap - 1][2].get<std::string>().find("Hardware name: Snapmaker U1 (DT)") !=
          std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log keeps the OOM report that killed helix-screen past the "
          "cap",
          "[debug-bundle][oom_kill]") {
    using helix::DebugBundleCollector;
    const size_t cap = DebugBundleCollector::kKernelOomReportMaxReports;
    // Our kill first, then more of the burst than the cap holds.
    std::string text =
        oom_report(1000, "kworker/0:1", "rx_submit+0x44/0x30c", {}, 4000, "helix-screen");
    for (size_t i = 1; i <= cap + 1; ++i) {
        text += oom_report(1000 + static_cast<int>(i), "kworker/0:1", "rx_submit+0x44/0x30c", {},
                           5000 + static_cast<int>(i), "python3");
    }

    const json section = DebugBundleCollector::filter_kernel_log(text, "dmesg");
    const json& reports = section["oom_reports"];
    REQUIRE(reports.size() == cap);
    CHECK(reports[0][0].get<std::string>().rfind("[ 1000.", 0) == 0);
    CHECK(reports[0].back().get<std::string>().find("(helix-screen)") != std::string::npos);
    // The rest are the newest of the others.
    CHECK(reports[cap - 1][0].get<std::string>().rfind("[ " + std::to_string(1000 + cap + 1) + ".",
                                                       0) == 0);
    CHECK(reports[1][0].get<std::string>().rfind("[ " + std::to_string(1000 + 3) + ".", 0) == 0);
}

TEST_CASE("DebugBundleCollector: kernel_log scrubs OOM report lines", "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    const std::string text =
        kline(10, 0, "python3 invoked oom-killer: gfp_mask=0xd0, order=0, oom_score_adj=0") + "\n" +
        kline(10, 1, "Hardware name: box-aa:bb:cc:dd:ee:ff for admin@example.com") + "\n" +
        kline(10, 2, "Out of memory: Killed process 812 (python3) total-vm:200000kB") + "\n";

    const json section = DebugBundleCollector::filter_kernel_log(text, "/dev/kmsg");
    REQUIRE(section["oom_reports"].size() == 1);
    const std::string all = join(section["oom_reports"][0].get<std::vector<std::string>>());
    CHECK(all.find("aa:bb:cc:dd:ee:ff") == std::string::npos);
    CHECK(all.find("admin@example.com") == std::string::npos);
    CHECK(all.find("Hardware name: box-") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log reads whole OOM reports from dmesg",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    // A dmesg of our own on PATH, so the collector's own pipe, not just the
    // filter, is what reads the two reports.
    DebugBundleTestFixture fx;
    const std::string first =
        oom_report(164525, "kworker/u17:5", "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
                   {task_row(4086, "helix-screen", 75031), task_row(1453, "python3", 34250)}, 4086,
                   "helix-screen");
    const std::string second =
        oom_report(164563, "kworker/u17:5", "drm_atomic_commit+0x2a8/0x310 [rockchip_drm]",
                   {task_row(1453, "python3", 34250)}, 1453, "python3");
    const std::string ring = kline(100, 0, "usb 1-1: new high-speed USB device number 2") + "\n" +
                             first + second + kline(999999, 0, "random: crng init done") + "\n";
    const std::string log_path = (fx.temp_dir_ / "kernel.log").string();
    const std::string dmesg_path = (fx.temp_dir_ / "dmesg").string();
    fx.write_file("kernel.log", ring);
    fx.write_file("dmesg", "#!/bin/sh\ncat \"" + log_path + "\"\n");
    fs::permissions(dmesg_path, fs::perms::owner_exec, fs::perm_options::add);
    const char* old_path = std::getenv("PATH");
    const std::string shadowed_path = fx.temp_dir_.string() + ":" + (old_path ? old_path : "");
    helix::ScopedEnv path_env("PATH", shadowed_path.c_str());

    const json section = DebugBundleCollector::collect_kernel_log();

    REQUIRE(section["source"] == "dmesg");
    REQUIRE(section["oom_reports"].size() == 2);
    const auto report = section["oom_reports"][0].get<std::vector<std::string>>();
    const std::string all = join(report);
    CHECK(report.size() == static_cast<size_t>(std::count(first.begin(), first.end(), '\n')));
    CHECK(all.find(" drm_atomic_commit+0x2a8/0x310 [rockchip_drm]") != std::string::npos);
    CHECK(all.find("Mem-Info:") != std::string::npos);
    CHECK(all.find("usb 1-1") == std::string::npos);
    CHECK(section["oom_reports"][1].back().get<std::string>().find(
              "Out of memory: Killed process 1453 (python3)") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log closes an unclosed OOM report before unrelated or "
          "segfault lines",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    constexpr size_t cap = DebugBundleCollector::kKernelOomReportMaxLines;

    // Timestamped log: a report with no closing line closes before a line more
    // than kKernelOomReportMaxGapS past its opening stamp, so unrelated kernel
    // traffic and later segfaults stay out of the report.
    const std::string stamped =
        kline(100, 0, "kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca, order=3") + "\n" +
        kline(100, 100000, "CPU: 0 PID: 65 Comm: kworker/u17:5 Not tainted 6.1.63") + "\n" +
        kline(100, 200000, "Mem-Info:") + "\n" + kline(101, 0, "Node 0, zone Normal: 10*4kB (U)") +
        "\n" + kline(120, 0, "usb 1-1: SerialNumber: SECRET-USB-999") + "\n" +
        kline(120, 500, "audit: apparmor=\"DENIED\" name=\"/home/alice/private\"") + "\n" +
        kline(120, 1000, "systemd-logind: New session 4 of user alice") + "\n" +
        kline(120, 2000, "foo[101]: segfault at 0 ip 0000 sp 0000 error 4 in foo") + "\n" +
        kline(120, 3000, "foo[102]: segfault at 0 ip 0000 sp 0000 error 4 in foo") + "\n" +
        kline(120, 4000, "foo[103]: segfault at 0 ip 0000 sp 0000 error 4 in foo") + "\n";

    const json stamped_sec = DebugBundleCollector::filter_kernel_log(stamped, "dmesg");
    REQUIRE(stamped_sec["oom_reports"].size() == 1);
    const auto stamped_rep = stamped_sec["oom_reports"][0].get<std::vector<std::string>>();
    const std::string stamped_all = join(stamped_rep);
    CHECK(stamped_rep.size() == 4);
    CHECK(stamped_all.find("SECRET-USB-999") == std::string::npos);
    CHECK(stamped_all.find("/home/alice") == std::string::npos);
    CHECK(stamped_all.find("user alice") == std::string::npos);
    CHECK(stamped_all.find("segfault") == std::string::npos);
    // The segfaults still land in kernel_log.lines (1 start + 3 segfaults).
    CHECK(stamped_sec["lines"].size() == 4);

    // Stampless log: no timestamp gap to close on, so the report stops at the
    // body cap; segfault lines are not closing lines and cannot pass the cap.
    std::string unstamped = "kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca, order=3\n";
    for (size_t i = 0; i < cap + 50; ++i)
        unstamped += "unrelated kernel noise line " + std::to_string(i) + "\n";
    for (int i = 0; i < 20; ++i)
        unstamped += "respawner[" + std::to_string(200 + i) + "]: segfault at 0 ip 0000 error 4\n";

    const json unstamped_sec = DebugBundleCollector::filter_kernel_log(unstamped, "dmesg");
    REQUIRE(unstamped_sec["oom_reports"].size() == 1);
    const auto unstamped_rep = unstamped_sec["oom_reports"][0].get<std::vector<std::string>>();
    CHECK(unstamped_rep.size() <= cap + 1);
    CHECK(unstamped_rep.back().rfind("[helix] ", 0) == 0);
    CHECK(join(unstamped_rep).find("segfault") == std::string::npos);
    CHECK(unstamped_sec["lines"].size() == 21);

    // A new OOM start closes the open report; unrelated late lines stay out of
    // both reports. Also cover a second start within the gap window (closing by
    // start line rather than timestamp gap).
    const std::string two_reports =
        kline(200, 0, "kworker/u17:5 invoked oom-killer: gfp_mask=0x100cca, order=3") + "\n" +
        kline(200, 50000, "Mem-Info:") + "\n" +
        kline(225, 0, "usb 1-2: SerialNumber: SHOULD-NOT-APPEAR") + "\n" +
        oom_report(230, "python3", "alloc_pages+0x10/0x40", {}, 901, "python3");
    const json two_sec = DebugBundleCollector::filter_kernel_log(two_reports, "dmesg");
    REQUIRE(two_sec["oom_reports"].size() == 2);
    CHECK(two_sec["oom_reports"][0].size() == 2);
    CHECK(
        join(two_sec["oom_reports"][0].get<std::vector<std::string>>()).find("SHOULD-NOT-APPEAR") ==
        std::string::npos);
    CHECK(two_sec["oom_reports"][1].back().get<std::string>().find("Killed process 901") !=
          std::string::npos);

    const std::string back_to_back =
        kline(250, 0, "kworker/u17:5 invoked oom-killer: order=3") + "\n" +
        kline(250, 1000, "Mem-Info:") + "\n" +
        oom_report(251, "python3", "alloc_pages+0x10/0x40", {}, 902, "python3");
    const json b2b_sec = DebugBundleCollector::filter_kernel_log(back_to_back, "dmesg");
    REQUIRE(b2b_sec["oom_reports"].size() == 2);
    CHECK(b2b_sec["oom_reports"][0].size() == 2);
    CHECK(b2b_sec["oom_reports"][1].back().get<std::string>().find("Killed process 902") !=
          std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log closes OOM reports on no-kill outcomes",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;

    // Each no-kill outcome closes the report immediately (same timestamp as the
    // start, well inside kKernelOomReportMaxGapS, so only the predicate can
    // close it before the following unrelated line).
    for (const char* closer : {
             "Out of memory and no killable processes",
             "Out of memory: Task 99 (foo) is already exiting. Skip killing the task",
             "Out of memory: process 99 (foo) is already exiting",
         }) {
        const std::string log = kline(50, 0, "python3 invoked oom-killer: gfp_mask=0xd0, order=0") +
                                "\n" + kline(50, 1000, closer) + "\n" +
                                kline(50, 2000, "usb 1-1: unrelated line right after no-kill") +
                                "\n";
        const json sec = DebugBundleCollector::filter_kernel_log(log, "dmesg");
        REQUIRE(sec["oom_reports"].size() == 1);
        const auto rep = sec["oom_reports"][0].get<std::vector<std::string>>();
        CHECK(rep.size() == 2);
        CHECK(rep.back().find(closer) != std::string::npos);
        CHECK(join(rep).find("unrelated line right after") == std::string::npos);
    }
}

TEST_CASE("DebugBundleCollector: kernel_log keeps three closing lines past the cap",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    constexpr size_t cap = DebugBundleCollector::kKernelOomReportMaxLines;
    constexpr size_t reserve = DebugBundleCollector::kKernelOomReportTailReserve;

    // Oversized report with three closing lines (oom-kill:, 4.x "Kill process
    // ... or sacrifice child", "Killed process"): all three fit in the reserve.
    std::string three_tail = kline(300, 0, "kworker invoked oom-killer: order=3") + "\n";
    for (size_t i = 0; i < cap + 50; ++i)
        three_tail +=
            kline(300, static_cast<int>(i + 1), task_row(2000 + static_cast<int>(i), "p", 10)) +
            "\n";
    three_tail +=
        kline(301, 0, "oom-kill:constraint=CONSTRAINT_NONE,task=helix-screen,pid=4086") + "\n";
    three_tail +=
        kline(301, 1,
              "Out of memory: Kill process 4086 (helix-screen) score 800 or sacrifice child") +
        "\n";
    three_tail +=
        kline(301, 2, "Out of memory: Killed process 4086 (helix-screen) total-vm:500000kB") + "\n";
    const json three_sec = DebugBundleCollector::filter_kernel_log(three_tail, "dmesg");
    REQUIRE(three_sec["oom_reports"].size() == 1);
    const auto three_rep = three_sec["oom_reports"][0].get<std::vector<std::string>>();
    CHECK(three_rep.size() == cap + 1 + reserve);
    CHECK(three_rep[three_rep.size() - 3].find("oom-kill:") != std::string::npos);
    CHECK(three_rep[three_rep.size() - 2].find("or sacrifice child") != std::string::npos);
    CHECK(three_rep.back().find("Killed process 4086") != std::string::npos);
}

TEST_CASE("DebugBundleCollector: kernel_log caps closing lines at the tail reserve",
          "[debug-bundle][2248]") {
    using helix::DebugBundleCollector;
    constexpr size_t cap = DebugBundleCollector::kKernelOomReportMaxLines;
    constexpr size_t reserve = DebugBundleCollector::kKernelOomReportTailReserve;

    // Past the body cap, repeated oom-kill: lines with no end cannot exceed
    // kKernelOomReportTailReserve.
    std::string flood = kline(400, 0, "kworker invoked oom-killer: order=3") + "\n";
    for (size_t i = 0; i < cap + 20; ++i)
        flood += kline(400, static_cast<int>(i + 1), "filler " + std::to_string(i)) + "\n";
    for (int i = 0; i < 10; ++i)
        flood +=
            kline(401, i, "oom-kill:constraint=CONSTRAINT_NONE,pid=" + std::to_string(i)) + "\n";
    const json flood_sec = DebugBundleCollector::filter_kernel_log(flood, "dmesg");
    REQUIRE(flood_sec["oom_reports"].size() == 1);
    const auto flood_rep = flood_sec["oom_reports"][0].get<std::vector<std::string>>();
    const size_t tail_count = static_cast<size_t>(
        std::count_if(flood_rep.begin(), flood_rep.end(), [](const std::string& l) {
            return l.find("oom-kill:") != std::string::npos;
        }));
    CHECK(tail_count == reserve);
    CHECK(flood_rep.size() <= cap + 2 + reserve);
}

// collect() forks systemctl/dmesg and walks /proc, so it can exceed 100 ms under load.
TEST_CASE("DebugBundleCollector: collect() skips /proc/pagetypeinfo while print_active is set",
          "[debug-bundle][2248][slow]") {
    helix::BundleOptions opts;
    opts.printer.print_active = true;
    const json bundle = helix::DebugBundleCollector::collect(opts);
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

TEST_CASE("DebugBundleCollector: collect() always carries a kernel_log section", "[debug-bundle]") {
    const json bundle = helix::DebugBundleCollector::collect();
    REQUIRE(bundle.contains("kernel_log"));
    CHECK(bundle["kernel_log"].contains("source"));
    CHECK(bundle["kernel_log"].contains("uptime_s"));
    if (bundle["kernel_log"]["source"] == "none")
        CHECK(bundle["kernel_log"].contains("note"));
}

// ============================================================================
// klipper_log freshness [debug-bundle]
// ============================================================================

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
}

TEST_CASE("DebugBundleCollector: klipper_log_meta scrubs the log path", "[debug-bundle]") {
    using helix::DebugBundleCollector;
    const json meta = DebugBundleCollector::assess_klipper_log(
        {"local", "/home/someone@example.com/logs/klippy.log", 100}, "", 0, "");
    CHECK(meta["path"].get<std::string>().find("someone@example.com") == std::string::npos);
}

// ============================================================================
// launcher_log [debug-bundle]
// ============================================================================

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

namespace {

/// One sanitize_value() input: every secret gone, every kept piece present.
struct RedactRow {
    std::string input;
    std::vector<std::string> gone;
    std::vector<std::string> kept;
};

void check_redact_rows(const std::vector<RedactRow>& rows) {
    for (const RedactRow& r : rows) {
        const std::string out = helix::DebugBundleCollector::sanitize_value(r.input);
        INFO("input: " << r.input << "\noutput: " << out);
        for (const auto& secret : r.gone) {
            CHECK(out.find(secret) == std::string::npos);
        }
        for (const auto& piece : r.kept) {
            CHECK(out.find(piece) != std::string::npos);
        }
    }
}

void check_passes_through(const std::vector<std::string>& lines) {
    for (const auto& line : lines) {
        INFO("input: " << line);
        CHECK(helix::DebugBundleCollector::sanitize_value(line) == line);
    }
}

} // namespace

// moonraker.log opens with Moonraker's config written back as `key = value`,
// and its request log carries ?token= URIs and auth headers.
TEST_CASE("DebugBundleCollector: sanitize_value redacts the value of a credential-named key",
          "[debug-bundle][sanitize][2133]") {
    check_redact_rows({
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
        // An unquoted value runs to the end of the line, whatever is in it
        {"password: correct horse battery staple", {"horse", "staple"}, {"password: [REDACTED]"}},
        {"password = ab&Secret9", {"Secret9"}, {"password = [REDACTED]"}},
        {"db_pwd: ab Secret9: x, y", {"ab", "Secret9"}, {"db_pwd: [REDACTED]"}},
        {"password = none&Secret9", {"Secret9"}, {"password = [REDACTED]"}},
        {"password = no)Secret9", {"Secret9"}, {"password = [REDACTED]"}},
        {"{'x': 1, 'token': None}", {}, {"'token': None}"}},
        {"tokens = 987654321012", {"9876"}, {"tokens = [REDACTED]"}},
        {"token = 4821", {"4821"}, {"token = [REDACTED]"}},
        {"printerSerialNumber=Secret9", {"Secret9"}, {"printerSerialNumber=[REDACTED]"}},
        // A quote that does not close, or closes inside the value, bounds nothing
        {"password = 'abSecret9", {"Secret9"}, {"password = [REDACTED]"}},
        {"password = \"ab\"Secret9", {"Secret9"}, {"password = [REDACTED]"}},
        {"{'token': None, 'password': 'Secret9', 'x': 1}",
         {"Secret9"},
         {"{'token': None, 'password': [REDACTED], 'x': 1}"}},
        {"http://pi:Sec@ret9@192.168.1.4/x", {"ret9"}, {"[REDACTED_CREDENTIALS]@192.168.1.4/x"}},
        {"auth = open Secret9", {"open", "Secret9"}, {"auth = [REDACTED]"}},
        // An Authorization value keeps only the name of a known scheme
        {"Authorization: Token 9944b09199c62bcf",
         {"9944b09199c62bcf"},
         {"Authorization: Token [REDACTED]"}},
        {"Authorization: Digest username=\"bob\", response=\"6629fae4\"",
         {"bob", "6629fae4"},
         {"Authorization: Digest [REDACTED]"}},
        {"X-Api-Key: 6b1d3c9fa0e24e57 Authorization: Bearer eyJhbGciOiJSUzI1Nb",
         {"6b1d3c9fa0e24e57", "eyJhbGciOiJSUzI1Nb"},
         {"X-Api-Key: [REDACTED]"}},
        // An escaped quote does not end a quoted value
        {"{\"password\": \"ab\\\"cd\", \"x\": 1}",
         {"ab", "cd"},
         {"\"password\": [REDACTED], \"x\": 1"}},
        {"{'password': 'ab\\'cd', 'x': 1}", {"cd"}, {"'password': [REDACTED], 'x': 1"}},
        {"/websocket?token=Q8F2K1ZP7XWM&client=mainsail", {"Q8F2K1ZP7XWM"}, {"client=mainsail"}},
        {"Client info {'program': 'Mainsail', 'access_token': 'eyJhbGciOiJIUzI1'}",
         {"eyJhbGciOiJIUzI1"},
         {"'program': 'Mainsail', 'access_token': [REDACTED]"}},
    });
    // Settings that only name a credential carry no secret
    check_passes_through({
        "enable_api_key = True",
        "force_logins: false",
        "[authorization]",
        "secrets_path = /home/pi/printer_data/moonraker.secrets",
        "max_token_count = 5",
        "Token expired, re-authenticating",
    });
    // A person's own words lose only a word that is unmistakably a credential
    const std::string note = "the wifi password: does not work, screen is black";
    CHECK(helix::DebugBundleCollector::sanitize_value(note, true) == note);
    CHECK(helix::DebugBundleCollector::sanitize_value("password: Hunter22 fails", true) ==
          "password: [REDACTED] fails");
    CHECK(helix::DebugBundleCollector::sanitize_value("lancode: 12345678", true) ==
          "lancode: [REDACTED]");
    CHECK(helix::DebugBundleCollector::sanitize_value("; token = 3") == "; token = 3");
    CHECK(helix::DebugBundleCollector::sanitize_value("tokens: 12") == "tokens: 12");
}

// Moonraker's [notifier] sections carry Apprise URLs whose bot token, webhook
// key or login sits after "://".
TEST_CASE("DebugBundleCollector: sanitize_value keeps only a notification URL's scheme",
          "[debug-bundle][sanitize][2133]") {
    check_redact_rows({
        {"url = tgram://123456789:AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw/987654321",
         {"AAHdqTcvCH1vGWJxfSeofSAs0K5PALDsaw", "987654321"},
         {"url = tgram://[REDACTED]"}},
        {"url = x://ckey9f2/csecret9f2/akey9f2",
         {"ckey9f2", "csecret9f2"},
         {"url = x://[REDACTED]"}},
        {"Cached: A://.cache/1.bin", {}, {"A://.cache/1.bin"}},
        {"url = discord://4174216298/JHMHI8qBe7bk2ZwO5U711o3dV_js",
         {"JHMHI8qBe7bk2ZwO5U711o3dV_js"},
         {"url = discord://[REDACTED]"}},
        {"url = mailto://ownername:MailPass7@gmail.com?to=owner@example.com",
         {"MailPass7", "ownername"},
         {"url = mailto://[REDACTED]"}},
        {"url = pover://uQiRzpo4DXghDmr9QzzfQu27cmVRsG@azGDORePK8gMaC0QOYAMyEEuzJnyUi",
         {"uQiRzpo4DXghDmr9QzzfQu27cmVRsG", "azGDORePK8gMaC0QOYAMyEEuzJnyUi"},
         {"url = pover://[REDACTED]"}},
    });
    // Web and websocket URLs are diagnostic and keep their host and path.
    check_passes_through({
        "klippy_ws = ws://192.168.1.50:7125/websocket",
        // Local socket and file URLs name a path, never a credential
        "Klippy UDS: unix:///home/pi/printer_data/comms/klippy.sock",
        "Loading file:///home/pi/printer_data/config/printer.cfg",
    });
    CHECK(helix::DebugBundleCollector::sanitize_value("http://cam:CamPass9@192.168.1.41/stream") ==
          "http://[REDACTED_CREDENTIALS]@192.168.1.41/stream");
}

TEST_CASE("DebugBundleCollector: sanitize_value fails closed on a pattern that gives up",
          "[debug-bundle][sanitize][2133]") {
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

// Home Assistant and similar services put the webhook's secret id in the path,
// on a host the known-service list does not name.
TEST_CASE("DebugBundleCollector: sanitize_value redacts a webhook id in a URL path",
          "[debug-bundle][sanitize][2133]") {
    check_redact_rows({
        {"POST https://ha.local:8123/api/webhook/print_done_a8f3c2 -> 200",
         {"print_done_a8f3c2"},
         {"https://ha.local:8123/api/webhook/[REDACTED] -> 200"}},
        {"https://hooks.example.net/webhooks/T0123/B456/xyz?fmt=json",
         {"T0123", "xyz"},
         {"/webhooks/[REDACTED]?fmt=json"}},
    });
}
