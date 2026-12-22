// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_local_include_plan.cpp
 * @brief The local-write fallback decision, against a real Creality K2
 *
 * On stock K2 firmware Moonraker is launched as
 *   moonraker.py -c /usr/share/moonraker/moonraker.conf
 * while the file manager's only writable config root is
 *   /mnt/UDISK/printer_data/config
 * so GET /server/files/config/moonraker.conf is a 404 and no HTTP call exists
 * that can reach the file. HelixScreen runs on that printer as root, and the
 * config it needs to edit is a local file, so the fallback is to write it
 * directly — but only once we know exactly which file and which line.
 */

#include "system/moonraker_local_probe.h"

#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::diag::LocalIncludePlan;
using helix::diag::plan_local_include;
using helix::diag::ProcMatch;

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

// Symlinked trees — the AD5M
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
