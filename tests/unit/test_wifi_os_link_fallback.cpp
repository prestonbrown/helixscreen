// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_os_link_fallback.cpp
 * @brief Tests for the OS-level wireless link probe and its use as a fallback
 *        when the managed backend can't reach its control socket
 *        (helixscreen#1059, Qidi Q2 boots already connected).
 *
 * Covers probe_os_wifi_link() against a fixture sysfs/proc tree, and WiFiManager keeping quiet
 * about a failed scan while the OS link is up.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "runtime_config.h"
#include "wifi_manager.h"
#include "wifi_ui_utils.h"

#include <spdlog/spdlog.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
namespace fs = std::filesystem;

namespace {

// TEST_MIRROR_OK: this fixture builds test INPUT — a throwaway /sys and /proc
// tree — and the tests then call the real probe_os_wifi_link(sys(), proc())
// (see probe() below). The parsing is production's; only the filesystem the
// kernel would have provided is faked.
//
// Builds a throwaway sysfs/proc fixture tree under a unique temp dir and cleans
// it up on destruction. Lays out the paths probe_os_wifi_link() reads.
struct SysfsFixture {
    fs::path root;

    SysfsFixture() {
        root = fs::temp_directory_path() /
               fs::path("helix_wifi_probe_" + std::to_string(::getpid()) + "_" +
                        std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::create_directories(sys() / "class" / "net");
        fs::create_directories(proc() / "net");
    }
    ~SysfsFixture() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    fs::path sys() const {
        return root / "sys";
    }
    fs::path proc() const {
        return root / "proc";
    }

    void write_file(const fs::path& p, const std::string& contents) {
        fs::create_directories(p.parent_path());
        std::ofstream f(p);
        f << contents;
    }

    helix::ui::wifi::OsWifiLink probe() {
        return helix::ui::wifi::probe_os_wifi_link(sys().string(), proc().string());
    }
};

} // namespace

// Probe parser tests

TEST_CASE("probe_os_wifi_link reports a link only for a wireless interface that is up",
          "[wifi][unit][1059]") {
    struct File {
        const char* path; // under the fixture root
        const char* contents;
    };
    struct Row {
        const char* name;
        std::vector<const char*> dirs;
        std::vector<File> files;
        bool has_link;
        const char* iface;
    };
    const Row rows[] = {
        {"operstate up",
         {"sys/class/net/wlan0/wireless"},
         {{"sys/class/net/wlan0/operstate", "up"}, {"sys/class/net/wlan0/carrier", "1"}},
         true,
         "wlan0"},
        {"carrier alone, operstate unknown",
         {"sys/class/net/wlan0/wireless"},
         {{"sys/class/net/wlan0/operstate", "unknown"}, {"sys/class/net/wlan0/carrier", "1"}},
         true,
         "wlan0"},
        {"wireless iface down",
         {"sys/class/net/wlan0/wireless"},
         {{"sys/class/net/wlan0/operstate", "down"}, {"sys/class/net/wlan0/carrier", "0"}},
         false,
         "wlan0"},
        {"no wireless iface", {}, {{"sys/class/net/lo/operstate", "unknown"}}, false, ""},
        {"eth0 only, even when up",
         {},
         {{"sys/class/net/eth0/operstate", "up"}, {"sys/class/net/eth0/carrier", "1"}},
         false,
         ""},
        {"phy80211 subdir marks it wireless",
         {"sys/class/net/wlp2s0/phy80211"},
         {{"sys/class/net/wlp2s0/operstate", "up"}, {"sys/class/net/wlp2s0/carrier", "1"}},
         true,
         "wlp2s0"},
        {"/proc/net/wireless name marks it wireless",
         {},
         {{"sys/class/net/wlan0/operstate", "up"},
          {"sys/class/net/wlan0/carrier", "1"},
          {"proc/net/wireless", "Inter-| sta-|   Quality        |   Discarded packets\n"
                                " face | tus | link level noise |  nwid  crypt   frag\n"
                                " wlan0: 0000   54.  -60.  -256        0      0      0\n"}},
         true,
         "wlan0"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        SysfsFixture fx;
        for (const char* dir : row.dirs) {
            fs::create_directories(fx.root / dir);
        }
        for (const auto& file : row.files) {
            fx.write_file(fx.root / file.path, file.contents);
        }
        const auto link = fx.probe();
        CHECK(link.has_link == row.has_link);
        CHECK(link.iface == row.iface);
    }
}

// Behavior test: suppression of false warnings when the OS link is up

namespace {

// Test-mode mock WiFi backend + headless display, mirroring the auth-debounce
// fixture so start_scan() exercises the real WiFiManager code path.
struct OsLinkBehaviorFixture : LVGLTestFixture {
    ScopedRuntimeConfig scoped_config;

    OsLinkBehaviorFixture() {
        auto* rc = get_runtime_config();
        rc->test_mode = true;
        rc->use_real_wifi = false;
    }

    ~OsLinkBehaviorFixture() {
        // A WiFiManager built by make_manager() fires READY synchronously
        // (mock backend), which now always queues a
        // WiFiManager::reassert_stored_radio_state closure via
        // async_lifetime_.defer(). Drain here — before UpdateQueue's state
        // outlives this fixture — so it can't leak into the next test.
        // See scripts/check_update_queue_leaks.py. The drain must stay ahead of
        // scoped_config's restore, which runs after this body as the member is
        // destroyed - the closure was queued in the mocked world and has to run
        // in it.
        helix::ui::UpdateQueue::instance().drain();
        helix::WiFiManagerTestAccess::reset_os_link_probe();
    }

    std::shared_ptr<WiFiManager> make_manager() {
        auto wm = std::make_shared<WiFiManager>(/*silent=*/true);
        wm->init_self_reference(wm);
        return wm;
    }
};

} // namespace

TEST_CASE("start_scan with OS link up suppresses the scan-failed user warning",
          "[wifi][unit][1059]") {
    OsLinkBehaviorFixture fx;
    auto wm = fx.make_manager();

    // Stop the backend so trigger_scan() fails synchronously with
    // NOT_INITIALIZED — exactly the boot-race path that emits "WiFi scan
    // failed. Try again." (the constructor's start_async() leaves the mock
    // running, which would otherwise let the scan succeed). set_enabled(false)
    // only toggles the radio and leaves the backend/control-connection running,
    // so reach past it directly for this specific failure path.
    helix::WiFiManagerTestAccess::stop_backend(*wm);
    REQUIRE_FALSE(wm->is_enabled());

    // With the OS link reported up, the scan-failed warning MUST be suppressed.
    int warnings = 0;
    helix::ui::set_test_notification_warning_hook([&](const std::string&) { warnings++; });

    helix::WiFiManagerTestAccess::set_os_link_probe([]() { return true; });
    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    REQUIRE(warnings == 0);

    // Sanity: with the OS link DOWN, the same failing path DOES warn. This is
    // what makes the test fail if the suppression feature is removed.
    warnings = 0;
    helix::WiFiManagerTestAccess::set_os_link_probe([]() { return false; });
    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    REQUIRE(warnings >= 1);

    helix::ui::set_test_notification_warning_hook(nullptr);
    wm->stop_scan();
}

TEST_CASE("A scan that fails right after our own forget does not warn the user",
          "[wifi][unit][ad5x]") {
    // On an AD5X, the user taps Forget on the CONNECTED network, that
    // disassociates, the overlay restarts scanning immediately, the trigger
    // fails while the link is mid-teardown — and because the link genuinely is
    // down at that instant, the os_link_up() suppression above does not apply.
    // The user got "WiFi scan failed. Try again." 48 ms after their own tap, for
    // something the app did.
    OsLinkBehaviorFixture fx;
    auto wm = fx.make_manager();
    helix::WiFiManagerTestAccess::stop_backend(*wm);
    helix::WiFiManagerTestAccess::set_os_link_probe([]() { return false; });

    int warnings = 0;
    helix::ui::set_test_notification_warning_hook([&](const std::string&) { warnings++; });

    // Go through the real entry point, so the test covers the stamp being taken
    // and not just the predicate.
    wm->forget("SomeNetwork", nullptr);
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    REQUIRE(helix::WiFiManagerTestAccess::in_association_grace(*wm));

    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    REQUIRE(warnings == 0);

    // Sanity / mutation guard: once the grace has passed, the same failing scan
    // with the same down link DOES warn. Without this the test would also pass
    // if suppression became unconditional.
    warnings = 0;
    helix::WiFiManagerTestAccess::expire_association_grace(*wm);
    REQUIRE_FALSE(helix::WiFiManagerTestAccess::in_association_grace(*wm));
    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE(helix::WiFiManagerTestAccess::settle(*wm));
    REQUIRE(warnings >= 1);

    helix::ui::set_test_notification_warning_hook(nullptr);
    wm->stop_scan();
    // forget()/start_scan() on a stopped backend queue notification work through
    // UpdateQueue; drain before the manager goes out of scope so nothing leaks
    // into the next test (scripts/check_update_queue_leaks.py).
    helix::ui::UpdateQueue::instance().drain();
}
