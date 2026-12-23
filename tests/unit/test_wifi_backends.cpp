// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/wifi_backend.h"
#if !defined(__APPLE__) && !defined(__ANDROID__)
#include "../../include/wifi_backend_wpa_supplicant.h"
#endif

#include <chrono>

#if !defined(__APPLE__) && !defined(__ANDROID__)
#include <cstring>
#include <fstream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include "../catch_amalgamated.hpp"

TEST_CASE("WifiBackend::create() does not block the caller",
          "[network][backend][lifecycle][slow]") {
    // Even if the platform backend would block in start(), create() must
    // return immediately — the subprocess probing belongs on a worker.
    auto t0 = std::chrono::steady_clock::now();
    auto backend = WifiBackend::create(/*silent=*/true);
    auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();

    REQUIRE(backend != nullptr);
    // Generous bound; a cold nmcli probe chain is typically 10-100ms+ and
    // unbounded when NetworkManager is wedged. Anything under 50 ms here
    // indicates the probe is not happening synchronously on this thread.
    REQUIRE(elapsed_ms < 50);
}

#if !defined(__APPLE__) && !defined(__ANDROID__)

TEST_CASE("WpaBackend never offers static IPv4, so the row hides", "[network][wifi][ipv4]") {
    WifiBackendWpaSupplicant backend;
    CHECK_FALSE(backend.supports_ipv4_config());
    helix::net::Ipv4Config out;
    CHECK(backend.get_ipv4_config(out).status == helix::net::Ipv4Result::Status::NotSupported);
}

// Vendor firmwares often set a non-standard ctrl_interface inside the config file, so the /proc
// cmdline scan reads that file to find the socket directory (#1036).
TEST_CASE("read_ctrl_interface_from_conf parses ctrl_interface forms", "[network][backend][wpa]") {
    using helix::wifi::detail::read_ctrl_interface_from_conf;

    struct Row {
        const char* name;
        const char* body;
        const char* expected;
    };
    const Row rows[] = {
        {"keyed DIR= GROUP= form",
         "ctrl_interface=DIR=/var/run/wpa_supplicant GROUP=netdev\nupdate_config=1\n",
         "/var/run/wpa_supplicant"},
        {"bare absolute path", "ctrl_interface=/etc/wifi/wpa_supplicant/sockets\n",
         "/etc/wifi/wpa_supplicant/sockets"},
        {"comments and leading whitespace",
         "# ctrl_interface=/wrong/commented/out\n\n    ctrl_interface=DIR=/run/wpa_supplicant\n",
         "/run/wpa_supplicant"},
        {"CRLF line endings", "ctrl_interface=DIR=/run/wpa_supplicant GROUP=netdev\r\n",
         "/run/wpa_supplicant"},
        {"no ctrl_interface", "update_config=1\nnetwork={\n ssid=\"x\"\n}\n", ""},
        {"relative value", "ctrl_interface=wlan0\n", ""},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        char path[] = "/tmp/helix_wpa_conf_XXXXXX";
        const int fd = ::mkstemp(path);
        REQUIRE(fd >= 0);
        ::close(fd);
        std::ofstream(path) << row.body;
        CHECK(read_ctrl_interface_from_conf(path) == row.expected);
        ::unlink(path);
    }

    CHECK(read_ctrl_interface_from_conf("/nonexistent/helix/wpa.conf").empty());
}
#endif // !__APPLE__ && !__ANDROID__
