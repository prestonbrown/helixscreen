// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// helix::diagnostics, the producer behind the startup log block, the About panel
// and the debug bundle's `diagnostics` section.

#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_env.h"
#include "system/debug_bundle_collector.h"
#include "system/diagnostics.h"
#include "test_helpers/flashforge_layout_fixture.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        path = helix::test::unique_temp_dir("helix-diag-test");
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_file(const fs::path& p, const std::string& body) {
    std::ofstream(p) << body;
}

} // namespace

// Paths: an override must win over the platform default

TEST_CASE("the reported cache path and tier name the same rung", "[diagnostics]") {
    TempDir tmp;
    // A regular file where the cache directory would go. The parent is
    // writable so the candidate is viable, and mkdir over a file cannot
    // succeed — the split that lets a resolved path and a peeked tier drift.
    const fs::path blocked = tmp.path / "blocked";
    write_file(blocked, "not a directory");
    helix::ScopedEnv cache_override("HELIX_CACHE_DIR", blocked.c_str());

    const auto d = helix::diagnostics::collect();

    INFO("cache_dir was: " << d.paths.cache_dir);
    REQUIRE(d.paths.cache_tier == "HELIX_CACHE_DIR");
    REQUIRE(d.paths.cache_dir.rfind(blocked.string(), 0) == 0);
}

TEST_CASE("the updater staging dir is a sibling of the install root", "[diagnostics]") {
    // install.sh rm -rf's TMP_DIR and moves INSTALL_DIR, so a staging dir
    // under the install root would be destroyed mid-update.
    REQUIRE(helix::diagnostics::staging_dir_for("/home/pi/helixscreen") ==
            "/home/pi/.helix-update-staging");
    REQUIRE(helix::diagnostics::staging_dir_for("/opt/helixscreen/") ==
            "/opt/.helix-update-staging");
    REQUIRE(helix::diagnostics::staging_dir_for("").empty());
}

// Machine: a partial /proc degrades, it does not crash

TEST_CASE("machine facts degrade to what /proc carries", "[diagnostics]") {
    struct Row {
        const char* name;
        std::vector<std::pair<const char*, const char*>> files;
        const char* cpu_model;
        int cores;
        uint64_t mem_total_kb, mem_available_kb;
        double uptime;
    };
    const Row rows[] = {
        {"no /proc", {}, "unknown", 0, 0, 0, 0},
        {"meminfo and uptime only",
         {{"meminfo", "MemTotal:       473384 kB\nMemAvailable:   102400 kB\n"},
          {"uptime", "12345.67 98765.43\n"}},
         "unknown",
         0,
         473384,
         102400,
         12345.67},
        {"ARM cpuinfo with no model name line",
         {{"cpuinfo", "processor\t: 0\nBogoMIPS\t: 48.00\nprocessor\t: 1\nBogoMIPS\t: 48.00\n"
                      "Hardware\t: Allwinner sun8i Family\nRevision\t: 0000\n"}},
         "Allwinner sun8i Family",
         2,
         0,
         0,
         0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        TempDir tmp;
        for (const auto& [file, body] : row.files) {
            write_file(tmp.path / file, body);
        }
        const auto root = row.files.empty() ? tmp.path / "absent" : tmp.path;
        const auto m = helix::diagnostics::read_machine(root.string());

        CHECK(m.cpu_model == row.cpu_model);
        CHECK(m.cpu_cores == row.cores);
        CHECK(m.mem_total_kb == row.mem_total_kb);
        CHECK(m.mem_available_kb == row.mem_available_kb);
        if (row.uptime > 0) {
            CHECK(m.uptime_seconds == Catch::Approx(row.uptime));
        }
        CHECK(m.loadavg == "unknown");
        // uname answers regardless of /proc.
        CHECK_FALSE(m.kernel_release.empty());
        CHECK_FALSE(m.kernel_arch.empty());
    }
}

// Bundle form: the address leaves the struct intact and the bundle sanitized

TEST_CASE("the bundle form sanitizes the moonraker url, the struct keeps it", "[diagnostics]") {
    // TEST-NET-3 (RFC 5737): routable-shaped, nobody's real printer.
    const std::string url = "http://203.0.113.9:7125";

    helix::diagnostics::Diagnostics d;
    d.moonraker_url = url;
    d.paths.install_root = "/home/pi/helixscreen";

    const auto section = helix::DebugBundleCollector::build_diagnostics_info(d);

    const std::string emitted = section["moonraker_url"].get<std::string>();
    REQUIRE(emitted.find("203.0.113.9") == std::string::npos);
    REQUIRE(emitted != url);
    // The raw struct is what the local consumers render, and it is untouched.
    REQUIRE(d.moonraker_url == url);
}
