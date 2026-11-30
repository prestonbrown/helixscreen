// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_wifi_manager_scan_unlatch.cpp
 * @brief The gate that decides whether a failed backend is swapped for
 *        wpa_supplicant, and the scan latch that swap must resolve.
 *
 * WiFiManager replaces a backend that reports INIT_FAILED with wpa_supplicant
 * when — and only when — that backend answers
 * supports_wpa_supplicant_fallback(). A backend whose radio, supplicant and
 * DHCP are owned by something still alive answers false and must be left in
 * place: two clients on one radio is worse than no WiFi.
 *
 * The swap carries a second obligation. A scan outstanding on the old backend
 * can never receive its SCAN_COMPLETE afterwards, and ScanScheduler latches on
 * "a scan is outstanding", so should_trigger() would stay false for the rest of
 * the scan session and periodic scanning silently dies on the network settings
 * page (prestonbrown/helixscreen#1405).
 *
 * The manager owns the latch, so the manager resolves it when it stops or
 * swaps the backend; a backend that merely re-establishes its own connection
 * mid-scan resolves the obligation itself (the contract stated on
 * WifiBackend::trigger_scan, include/wifi_backend.h).
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_fallback_recorder.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "runtime_config.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The wpa_supplicant fallback only exists on the Linux desktop path; other
// platforms compile the swap out entirely (wifi_manager.cpp guards it the same
// way).
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(ESP_PLATFORM)

namespace {

// Test mode + headless LVGL + UpdateQueue for the duration of the test — same
// shape as test_wifi_manager_auth_debounce.cpp's WifiDebounceFixture.
struct ScanUnlatchFixture : LVGLTestFixture {
    ScopedRuntimeConfig scoped_config;

    ScanUnlatchFixture() {
        auto* rc = get_runtime_config();
        rc->test_mode = true;      // should_mock_wifi() -> true
        rc->use_real_wifi = false; // pick the idle mock backend
    }

    ~ScanUnlatchFixture() {
        helix::ui::UpdateQueue::instance().drain();
    }
};

// A backend that ACCEPTS a scan whose SCAN_COMPLETE never arrives — exactly
// the state a mid-scan backend swap strands. trigger_scan() is overridden
// rather than reusing the mock's simulated 2s scan, which would complete on
// its own and unlatch before the swap lands. The fallback flag is the answer
// the manager's swap gate reads.
class StalledScanBackend : public WifiBackendMock {
  public:
    explicit StalledScanBackend(bool fallback) : fallback_(fallback) {}

    bool supports_wpa_supplicant_fallback() const override {
        return fallback_;
    }

    WiFiError trigger_scan() override {
        return WiFiErrorHelper::success(); // accepted; completion never comes
    }

  private:
    bool fallback_;
};

} // namespace

TEST_CASE("wpa_supplicant fallback swap replaces the backend and unlatches a scan",
          "[wifi][1405]") {
    ScanUnlatchFixture fx;
    // The manager was given its first backend, so the factory is asked for the
    // fallback alone; the recorder counts those asks and what they handed.
    helix::test::FallbackRecorder recorder;
    auto wm = std::make_shared<WiFiManager>(std::make_unique<StalledScanBackend>(/*fallback=*/true),
                                            /*silent=*/true);
    wm->init_self_reference(wm);

    // Scan session live with one scan outstanding on the failing backend.
    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE_FALSE(WiFiManagerTestAccess::scan_should_trigger(*wm)); // the latch is set
    // The scan request has returned and only its completion is owed. While a
    // call is still on the lane the swap does not wait for it: it retries on a
    // timer, and the single timer pass below would see the old backend.
    REQUIRE(WiFiManagerTestAccess::settle(*wm));
    REQUIRE_FALSE(WiFiManagerTestAccess::scan_should_trigger(*wm));

    // The underlying network service turns out to be dead: INIT_FAILED
    // schedules the deferred backend swap.
    WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/true,
                                            "service present but not running");
    lv_timer_handler_safe(); // drain queue -> swap runs (stop old, wpa, start)

    // wpa_supplicant is now driving: the manager asked the factory for the
    // fallback once and started what it was handed.
    REQUIRE(recorder.asks() == 1);
    REQUIRE(recorder.starts() == 1);

    // The swapped-out backend can never deliver the SCAN_COMPLETE it owed, so
    // the manager must have resolved the latch — otherwise periodic scanning
    // is dead for the rest of this session (prestonbrown/helixscreen#1405).
    REQUIRE(WiFiManagerTestAccess::scan_should_trigger(*wm));

    wm->stop_scan();
}

TEST_CASE("INIT_FAILED without a backend swap leaves the outstanding scan alone", "[wifi][1405]") {
    ScanUnlatchFixture fx;
    helix::test::FallbackRecorder recorder;
    // A backend that declines the fallback: INIT_FAILED is terminal (a log line
    // in silent mode), not a swap. The backend object stays alive and still
    // owes the completion.
    auto wm =
        std::make_shared<WiFiManager>(std::make_unique<StalledScanBackend>(/*fallback=*/false),
                                      /*silent=*/true);
    wm->init_self_reference(wm);

    wm->start_scan([](const std::vector<WiFiNetwork>&) {});
    REQUIRE_FALSE(WiFiManagerTestAccess::scan_should_trigger(*wm)); // the latch is set

    WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/true, "init failed");
    lv_timer_handler_safe();

    // Nothing was swapped: replacing a backend whose hardware is still spoken
    // for would put wpa_supplicant on a radio someone else owns. The manager
    // never asked for a fallback.
    REQUIRE(recorder.asks() == 0);

    // No backend was stopped, so the manager must NOT resolve the latch on
    // INIT_FAILED alone — the obligation still belongs to a live backend.
    REQUIRE_FALSE(WiFiManagerTestAccess::scan_should_trigger(*wm));

    wm->stop_scan();
}

TEST_CASE("INIT_FAILED logs and toasts the backend's error without the network name",
          "[wifi][redact][privacy]") {
    ScanUnlatchFixture fx;
    helix::test::FallbackRecorder recorder;
    // Backend error text quotes the network it was joining, in wpa_supplicant's
    // ssid="..." and nmcli's SSID '...' shapes.
    const std::string error =
        "CTRL-EVENT-SSID-TEMP-DISABLED ssid=\"Home Net\"; No network with SSID 'Home Net' found";

    SECTION("the toast of a backend that keeps the radio") {
        auto wm = std::make_shared<WiFiManager>(
            std::make_unique<StalledScanBackend>(/*fallback=*/false), /*silent=*/true);
        wm->init_self_reference(wm);
        helix::LogCapture log;
        WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/false, error);
        lv_timer_handler_safe();
        CHECK(log.count_containing("[USER] WiFi initialization failed") == 1);
        CHECK(log.count_containing("Home Net") == 0);
    }
    SECTION("the warning before a swap to wpa_supplicant") {
        auto wm = std::make_shared<WiFiManager>(
            std::make_unique<StalledScanBackend>(/*fallback=*/true), /*silent=*/true);
        wm->init_self_reference(wm);
        helix::LogCapture log;
        WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/true, error);
        lv_timer_handler_safe();
        CHECK(log.count_containing("falling back to wpa_supplicant") == 1);
        CHECK(log.count_containing("Home Net") == 0);
    }
}

TEST_CASE("A failed connect's toast and log carry no network name", "[wifi][redact][privacy]") {
    ScanUnlatchFixture fx;
    auto wm = std::make_shared<WiFiManager>(
        std::make_unique<StalledScanBackend>(/*fallback=*/false), /*silent=*/true);
    wm->init_self_reference(wm);
    helix::LogCapture log;

    // The backend's error names the network it was joining in its own words.
    for (const WiFiError& result : {WiFiErrorHelper::network_not_found("Home Net"),
                                    WiFiErrorHelper::authentication_failed("Home Net")}) {
        CAPTURE(result.technical_msg);
        WiFiManagerTestAccess::finish_connect(*wm, "Home Net", result);
        lv_timer_handler_safe();
    }
    CHECK(log.count_containing("[USER] Failed to connect to WiFi network") == 2);
    CHECK(log.count_containing("Home Net") == 0);
}

#endif // !__APPLE__ && !__ANDROID__ && !ESP_PLATFORM
