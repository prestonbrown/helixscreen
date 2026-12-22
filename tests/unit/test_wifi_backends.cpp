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
// wpa_supplicant backend must NOT report "running" after a FAILED init
// (helixscreen#1036).
//
// On a fresh boot the control socket can be present (so discovery + preflight
// pass) while wpa_supplicant isn't actually answering yet, so the control
// connection / ATTACH fails. is_running() keys off init_succeeded_ (set only on
// a fully-connected init), not init_complete_, which signal_init_complete() sets
// on *every* init path — success OR failure. Otherwise a dead backend reports
// "running", the wizard believes WiFi is up, every scan returns "Backend not
// started", and nothing ever retries. A failed init must report honestly so the
// retry paths re-attempt.
//
// We fake the failure with a bound-but-unanswered AF_UNIX DGRAM socket pointed at
// by HELIX_WPA_SOCKET_DIR: directory iteration + is_socket() + permission checks
// pass, but it speaks no wpa protocol, so init_wpa() fails at connect/ATTACH.
TEST_CASE("WpaBackend honest is_running after failed init (#1036)",
          "[network][backend][wpa][slow]") {
    char dir_template[] = "/tmp/helix_wpa_test_XXXXXX";
    char* dir = mkdtemp(dir_template);
    REQUIRE(dir != nullptr);

    std::string sock_path = std::string(dir) + "/wlan0";
    int fd = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1);
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);

    setenv("HELIX_WPA_SOCKET_DIR", dir, 1);

    {
        WifiBackendWpaSupplicant backend;
        // start() runs preflight (passes — socket exists + accessible) then
        // init_wpa() (fails — nobody answers on the dummy socket).
        WiFiError result = backend.start();

        // The init attempt must NOT be reported as a usable backend:
        // is_running() must not return init_complete_ (true after any finished
        // attempt).
        REQUIRE_FALSE(result.success());
        REQUIRE_FALSE(backend.is_running());

        backend.stop();
    }

    unsetenv("HELIX_WPA_SOCKET_DIR");
    ::close(fd);
    ::unlink(sock_path.c_str());
    ::rmdir(dir);
}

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
