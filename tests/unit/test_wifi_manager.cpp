// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/async_lifetime_guard.h"
#include "../../include/config.h"
#include "../../include/core/http_executor.h"
#include "../../include/core/update_queue.h"
#include "../../include/runtime_config.h"
#include "../../include/system_settings_manager.h"
#include "../../include/wifi_backend_mock.h"
#include "../../include/wifi_interface.h"
#include "../../include/wifi_manager.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// Throwaway "<root>/sys/class/net/..." tree for the reassert-gate tests.
// Deliberately minimal (unlike test_wifi_interface.cpp's FakeRoot) — these
// tests only ever need a single interface's operstate.
struct SysFixture {
    std::filesystem::path root;

    SysFixture() {
        char tmpl[] = "/tmp/helix-wifi-mgr-sys-XXXXXX";
        root = ::mkdtemp(tmpl);
        std::filesystem::create_directories(root / "sys" / "class" / "net");
    }
    ~SysFixture() {
        std::error_code ec;
        std::filesystem::remove_all(root, ec);
    }

    std::string sys_root() const {
        return (root / "sys").string();
    }

    /// Create <root>/sys/class/net/<name>/operstate = "up".
    void write_up(const std::string& netdev) const {
        auto dir = root / "sys" / "class" / "net" / netdev;
        std::filesystem::create_directories(dir);
        std::ofstream f(dir / "operstate");
        f << "up\n";
    }
};

// Forces WifiBackend::create() down its mock branch (test_mode && !use_real_wifi)
// and restores the previous runtime config on destruction.
struct MockWifiGuard {
    // Declared first, so it is destroyed last, after the drain below.
    ScopedRuntimeConfig scoped_config;

    MockWifiGuard() {
        auto* cfg = get_runtime_config();
        cfg->test_mode = true;
        cfg->use_real_wifi = false;
    }
    ~MockWifiGuard() {
        // Starting a backend fires READY, whose handler defers a radio reassert. Run it while
        // the mock config is still in force, before it can land on the next test.
        helix::ui::UpdateQueue::instance().drain();
    }
};

} // namespace

namespace {

/// Accepts a scan and never completes it, so the test raises SCAN_COMPLETE itself.
class ManualScanBackend : public WifiBackendMock {
  public:
    WiFiError trigger_scan() override {
        return WiFiError(WiFiResult::SUCCESS);
    }
};

} // namespace

// stop_scan() drops the callback: the overlay that registered it may be gone by the time a
// pending result is dispatched.
TEST_CASE("a scan result reaches only the callback of the scan still running",
          "[wifi][manager][scan][callback]") {
    auto manager = std::make_shared<WiFiManager>(std::make_unique<ManualScanBackend>());
    manager->init_self_reference(manager);
    REQUIRE(WiFiManagerTestAccess::settle(*manager));

    int stopped = 0;
    int running = 0;
    manager->start_scan([&](const std::vector<WiFiNetwork>&) { stopped++; });
    manager->stop_scan();
    manager->start_scan([&](const std::vector<WiFiNetwork>&) { running++; });
    REQUIRE(WiFiManagerTestAccess::settle(*manager));
    WiFiManagerTestAccess::fire_scan_complete(*manager);
    REQUIRE(WiFiManagerTestAccess::settle(*manager));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(running == 1);
    CHECK(stopped == 0);

    manager->stop_scan();
    REQUIRE(WiFiManagerTestAccess::settle(*manager));
}

// The hidden-network flag must survive the manager layer: WiFiManager::connect
// is the only path the UI has to the backend, so dropping is_hidden there
// would silently turn every hidden join back into a scan-cache match (which a
// hidden SSID can never satisfy). The mock's NETWORK_NOT_FOUND refusal is the
// proof the request reached the backend: "NotInScanList" is by construction
// absent from the seeded scan list.
TEST_CASE("WiFiManager::connect threads the hidden-network flag to the backend",
          "[wifi][manager][hidden]") {
    auto backend = std::make_unique<WifiBackendMock>();
    WifiBackendMock* raw = backend.get();
    WiFiManager manager(std::move(backend));
    helix::ui::UpdateQueue::instance().drain(); // settle the construction reassert

    bool refused = false;
    bool reported_success = true;
    manager.connect(
        "NotInScanList", "pw",
        [&](bool success, const std::string&, WiFiResult) {
            refused = true;
            reported_success = success;
        },
        /*is_hidden=*/true);
    REQUIRE(WiFiManagerTestAccess::settle(manager));
    REQUIRE(refused);
    REQUIRE_FALSE(reported_success);
    CHECK(raw->last_connect_hidden());

    // The default stays "visible": a scan-list connect must not ask for a
    // hidden association.
    manager.connect("NotInScanList", "pw", [](bool, const std::string&, WiFiResult) {});
    REQUIRE(WiFiManagerTestAccess::settle(manager));
    CHECK_FALSE(raw->last_connect_hidden());

    helix::ui::UpdateQueue::instance().drain();
}

// init_self_reference() exists so async callbacks can check whether the
// manager is still alive - ScanCallbackData and ConnectCallbackData both hold
// a std::weak_ptr for exactly that. Storing the self-reference in an OWNING
// shared_ptr instead makes the manager immortal: the only strong reference
// that could ever drop is the one it holds to itself, so ~WiFiManager never
// runs and the backend threads it stops there stay live for the life of the
// process. In the test binary that is visible as the thread count climbing
// across the [network] cases; on a device it is a permanent leak of a
// wpa_supplicant/NM backend per manager built.
// The process-wide instance from get_wifi_manager() is the one exception to the
// rule above: callers dropping their shared_ptr must not take it down, because
// the next get_wifi_manager() has to hand back the same live backend.
//
// It is also never released at exit -- ~WiFiManager stops the backend, which
// logs through spdlog, and from __run_exit_handlers that runs after spdlog's
// static sinks are gone and segfaults inside sink::should_log(). That half is
// NOT what this case proves: a plain `static shared_ptr` holder passes here and
// only detonates at process exit. `make test-hidden` is the guard for it (the
// binary exits 139 instead of 0), which quality-checks.sh runs whenever the
// test binary is current.
TEST_CASE("the global WiFiManager outlives every shared_ptr its callers hold",
          "[wifi][manager][lifetime]") {
    MockWifiGuard mock_guard;
    std::weak_ptr<WiFiManager> observer;
    {
        auto manager = helix::get_wifi_manager();
        REQUIRE(manager != nullptr);
        observer = manager;
        // A second caller gets the same instance, not a fresh one.
        CHECK(helix::get_wifi_manager() == manager);
    }
    // Every caller-held reference is gone; the global holder still owns it.
    CHECK_FALSE(observer.expired());
}

TEST_CASE("a self-referencing WiFiManager is still destroyed when its owner drops",
          "[wifi][manager][lifetime]") {
    std::weak_ptr<WiFiManager> observer;
    {
        auto manager = std::make_shared<WiFiManager>(std::make_unique<WifiBackendMock>());
        manager->init_self_reference(manager);
        observer = manager;
        REQUIRE_FALSE(observer.expired());
    }
    // The owning scope is gone. Anything still holding the manager alive here
    // is a reference cycle, not a legitimate observer.
    helix::ui::UpdateQueue::instance().drain();
    CHECK(observer.expired());
}

// Absent capabilities: "this platform cannot do that" is not "your request
// failed", and it is not silence either.
//
// The netd backends (Forge-X 1.4.2+ AD5M/AD5X) reach the manager with a radio
// and a credential store the printer's own network daemon owns. Reported as
// plain errors, both landed wrong: forget raised a red "Failed to forget WiFi
// network 'X'", and the radio toggle raised nothing at all, because
// report_radio_result() suppresses errors whenever a network path is up —
// which is precisely the state a user toggling a working radio off is in.

namespace {

/// A backend with no forget at all. Overrides the mock's working
/// forget_network() back to WifiBackend's own base default, which is the code
/// path under test: a backend that simply never implemented it.
class NoForgetBackend : public WifiBackendMock {
  public:
    WiFiError forget_network(const std::string& ssid) override {
        return WifiBackend::forget_network(ssid);
    }
};

/// A backend whose forget really was attempted and really failed — the case
/// that must still reach the user as an error.
class FailingForgetBackend : public WifiBackendMock {
  public:
    WiFiError forget_network(const std::string&) override {
        return WiFiError(WiFiResult::BACKEND_ERROR, "removal failed",
                         "Could not remove the saved network");
    }
};

/// A backend whose radio belongs to something else entirely — the
/// WifiBackendNetd shape. The toggle cannot move and the daemon's protocol has
/// no verb for it, so is_radio_enabled() honestly stays true.
class DaemonOwnedRadioBackend : public WifiBackendMock {
  public:
    WiFiError set_radio_enabled(bool on) override {
        (void)on;
        radio_calls_.fetch_add(1);
        return WiFiError(WiFiResult::NOT_SUPPORTED, "the network daemon owns the radio",
                         "WiFi radio is managed by the printer's network daemon");
    }
    bool is_radio_enabled() const override {
        return true;
    }
    bool supports_radio_toggle() const override {
        return false;
    }
    int radio_calls() const {
        return radio_calls_.load();
    }

  private:
    std::atomic<int> radio_calls_{0};
};

/// Counts the user-facing toasts raised while it is alive, and uninstalls its
/// hooks on the way out so a failed assertion cannot leak them into the next
/// case.
struct ToastCounter {
    int errors = 0;
    int infos = 0;

    ToastCounter() {
        helix::ui::set_test_notification_error_hook([this](const std::string&) { ++errors; });
        helix::ui::set_test_notification_info_hook([this](const std::string&) { ++infos; });
    }
    ~ToastCounter() {
        helix::ui::set_test_notification_error_hook(nullptr);
        helix::ui::set_test_notification_info_hook(nullptr);
    }
    ToastCounter(const ToastCounter&) = delete;
    ToastCounter& operator=(const ToastCounter&) = delete;
};

} // namespace

TEST_CASE("forget on a backend that cannot forget informs, and never blames the user",
          "[wifi][manager][forget]") {
    {
        auto backend = std::make_unique<NoForgetBackend>();
        WiFiManager manager(std::move(backend));
        helix::ui::UpdateQueue::instance().drain(); // settle the construction reassert

        ToastCounter toasts;
        bool called = false;
        bool reported_success = true;
        manager.forget("Anything", [&](bool ok, const std::string&) {
            called = true;
            reported_success = ok;
        });
        REQUIRE(WiFiManagerTestAccess::settle(manager));

        CHECK(called);
        // Still not a success — nothing was forgotten, and saying otherwise is
        // the lie the base default exists to prevent.
        CHECK_FALSE(reported_success);
        CHECK(toasts.errors == 0);
        // And not silence either: the user tapped a button and is owed an answer.
        CHECK(toasts.infos == 1);
    }

    // A forget that was genuinely attempted and genuinely failed still gets the
    // error toast. Without this the case would also pass if the suppression
    // became unconditional.
    {
        auto backend = std::make_unique<FailingForgetBackend>();
        WiFiManager manager(std::move(backend));
        helix::ui::UpdateQueue::instance().drain();

        ToastCounter toasts;
        manager.forget("Anything", nullptr);
        REQUIRE(WiFiManagerTestAccess::settle(manager));
        CHECK(toasts.errors == 1);
        CHECK(toasts.infos == 0);
    }

    helix::ui::UpdateQueue::instance().drain();
}

/// A backend whose first start() fails, the way a wpa_supplicant that is
/// wedged at boot leaves the real one: down, and refusing radio calls with
/// "WiFi system not ready" until something starts it again.
class FirstStartFailsBackend : public WifiBackendMock {
  public:
    WiFiError start() override {
        if (start_calls_.fetch_add(1) == 0) {
            return WiFiError(WiFiResult::CONNECTION_FAILED, "wpa_supplicant did not answer");
        }
        return WifiBackendMock::start();
    }
    WiFiError set_radio_enabled(bool on) override {
        if (!is_running()) {
            return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                             "WiFi system not ready");
        }
        return WifiBackendMock::set_radio_enabled(on);
    }
    int start_calls() const {
        return start_calls_.load();
    }

  private:
    std::atomic<int> start_calls_{0};
};

TEST_CASE("turning WiFi on starts a backend whose init failed (#2066)",
          "[wifi][manager][radio][2066]") {
    auto backend = std::make_unique<FirstStartFailsBackend>();
    FirstStartFailsBackend* raw = backend.get();
    WiFiManager manager(std::move(backend));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(raw->start_calls() == 1);
    REQUIRE_FALSE(raw->is_running());

    ToastCounter toasts;
    CHECK(manager.set_enabled(true));
    CHECK(raw->start_calls() == 2);
    CHECK(raw->is_running());
    CHECK(manager.is_enabled());
    CHECK(toasts.errors == 0);

    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE("a radio toggle the backend cannot perform tells the user instead of going quiet",
          "[wifi][manager][radio]") {
    auto backend = std::make_unique<DaemonOwnedRadioBackend>();
    DaemonOwnedRadioBackend* raw = backend.get();
    WiFiManager manager(std::move(backend));
    helix::ui::UpdateQueue::instance().drain();

    ToastCounter toasts;
    // set_enabled() runs report_radio_result() synchronously — the same
    // function set_enabled_async() defers to.
    CHECK_FALSE(manager.set_enabled(false));
    REQUIRE(raw->radio_calls() >= 1); // the request really did reach the backend

    // The switch will still snap back (the radio genuinely is still on, which
    // reconcile_radio_toggle() is right to reflect) — but the user is told why
    // instead of watching a control refuse to move for no stated reason.
    CHECK(toasts.errors == 0);
    CHECK(toasts.infos == 1);

    helix::ui::UpdateQueue::instance().drain();
}

// The READY handler reasserts the stored WiFi choice onto the radio. It must never strand a
// printer whose only network path is that radio, never clear a block an admin put there
// (#1697), and never rewrite the setting for a radio the backend does not own. The stored
// value is corrected to "on" whenever the radio is left on, so the UI never shows a lie.
TEST_CASE("READY reasserts the stored WiFi setting only when that is safe",
          "[wifi][manager][radio][persistence][1697]") {
    enum class Iface { Resolved, Unresolved, DaemonOwned };
    struct Row {
        const char* name;
        bool stored;
        bool wifi_expected; // HelixScreen configured WiFi here
        bool wired;
        Iface iface;
        bool radio_before;
        bool radio_after;
        bool stored_after;
    };
    const Row rows[] = {
        {"off, wired path up", false, false, true, Iface::Resolved, true, false, false},
        {"off, no wired path", false, false, false, Iface::Resolved, true, true, true},
        {"off, interface unresolved", false, false, true, Iface::Unresolved, true, true, true},
        {"on, stale soft block", true, true, false, Iface::Resolved, false, true, true},
        {"on, radio already on", true, false, false, Iface::Resolved, true, true, true},
        {"on, admin's block", true, false, false, Iface::Resolved, false, false, true},
        {"off, no wired path, stale block", false, true, false, Iface::Resolved, false, true, true},
        {"off, daemon owns the radio", false, false, false, Iface::DaemonOwned, true, true, false},
    };

    Config::get_instance();
    for (const auto& row : rows) {
        INFO(row.name);
        Config::get_instance()->set_wifi_expected(row.wifi_expected);
        SystemSettingsManager::instance().init_subjects();
        SystemSettingsManager::instance().set_wifi_enabled(row.stored);
        SysFixture sys;
        if (row.wired) {
            sys.write_up("eth0");
        }
        WiFiManagerTestAccess::set_sys_root(sys.sys_root());

        std::unique_ptr<WifiBackendMock> backend;
        DaemonOwnedRadioBackend* daemon = nullptr;
        if (row.iface == Iface::DaemonOwned) {
            auto owned = std::make_unique<DaemonOwnedRadioBackend>();
            daemon = owned.get();
            backend = std::move(owned);
        } else {
            backend = std::make_unique<WifiBackendMock>();
        }
        WifiBackendMock* raw = backend.get();
        if (row.iface == Iface::Resolved) {
            helix::wifi::WifiInterface iface;
            iface.netdev = "wlan0";
            raw->set_resolved_interface_for_test(iface);
        }
        if (!row.radio_before) {
            raw->set_radio_enabled(false);
        }
        REQUIRE(raw->is_radio_enabled() == row.radio_before);

        {
            // READY fires from the constructor; the reassert is queued and its radio change
            // runs on the control lane.
            WiFiManager manager(std::move(backend));
            REQUIRE(WiFiManagerTestAccess::settle(manager));

            CHECK(raw->is_radio_enabled() == row.radio_after);
            CHECK(SystemSettingsManager::instance().get_wifi_enabled() == row.stored_after);
            if (daemon) {
                CHECK(daemon->radio_calls() == 0);
            }
        }
        helix::ui::UpdateQueue::instance().drain();

        SystemSettingsManager::instance().set_wifi_enabled(true);
        SystemSettingsManager::instance().deinit_subjects();
        Config::get_instance()->set_wifi_expected(false);
        WiFiManagerTestAccess::reset_sys_root();
    }
}

namespace {

/// Records the thread every set_radio_enabled() ran on.
class RadioThreadBackend : public WifiBackendMock {
  public:
    WiFiError set_radio_enabled(bool on) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            callers_.push_back(std::this_thread::get_id());
        }
        return WifiBackendMock::set_radio_enabled(on);
    }
    std::vector<std::thread::id> callers() {
        std::lock_guard<std::mutex> lock(mutex_);
        return callers_;
    }
    void clear_callers() {
        std::lock_guard<std::mutex> lock(mutex_);
        callers_.clear();
    }

  private:
    std::mutex mutex_;
    std::vector<std::thread::id> callers_;
};

} // namespace

// Each branch of the READY reassert that moves the radio sends the change down
// the control lane: on a wedged driver a radio call blocks for seconds, and the
// LVGL thread must never be the one waiting.
TEST_CASE("READY's radio reassert runs on the control lane, never the LVGL thread",
          "[wifi][manager][radio][persistence][wifi_control_lane]") {
    http::HttpExecutor::fast().start();
    Config::get_instance();
    SystemSettingsManager::instance().init_subjects();
    SysFixture sys;
    WiFiManagerTestAccess::set_sys_root(sys.sys_root());

    auto backend = std::make_unique<RadioThreadBackend>();
    RadioThreadBackend* raw = backend.get();
    helix::wifi::WifiInterface iface;
    iface.netdev = "wlan0";
    raw->set_resolved_interface_for_test(iface);
    bool want_radio_on = false;

    SECTION("stored off, wired path up: the radio goes off") {
        SystemSettingsManager::instance().set_wifi_enabled(false);
        sys.write_up("eth0");
        want_radio_on = false;
    }
    SECTION("stored off, no wired path, radio blocked: the radio comes back on") {
        Config::get_instance()->set_wifi_expected(true);
        SystemSettingsManager::instance().set_wifi_enabled(false);
        raw->set_radio_enabled(false);
        want_radio_on = true;
    }
    SECTION("stored on, radio blocked: the stale block is cleared") {
        Config::get_instance()->set_wifi_expected(true);
        SystemSettingsManager::instance().set_wifi_enabled(true);
        raw->set_radio_enabled(false);
        want_radio_on = true;
    }
    raw->clear_callers();

    const auto main_thread = std::this_thread::get_id();
    {
        auto manager = std::make_shared<WiFiManager>(std::move(backend));
        manager->init_self_reference(manager);
        REQUIRE(WiFiManagerTestAccess::settle(*manager));

        CHECK(raw->is_radio_enabled() == want_radio_on);
        const auto callers = raw->callers();
        REQUIRE(callers.size() == 1);
        CHECK(callers.front() != main_thread);
    }
    helix::ui::UpdateQueue::instance().drain();

    SystemSettingsManager::instance().set_wifi_enabled(true);
    SystemSettingsManager::instance().deinit_subjects();
    Config::get_instance()->set_wifi_expected(false);
    WiFiManagerTestAccess::reset_sys_root();
}
