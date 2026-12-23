// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_dir_guard.h"
#include "core/data_root_resolver.h"
#include "wifi_backend_mock.h"
#include "wifi_backend_wpa_supplicant.h"
#include "wifi_saved_config.h"

#include <chrono>
#include <future>
#include <thread>

#include "../catch_amalgamated.hpp"

using helix::ConfigDirGuard;

namespace {

/// Only the pure virtuals, with the protected event dispatch exposed.
class DispatchingStubBackend : public WifiBackend {
  public:
    using WifiBackend::dispatch_event;

    WiFiError start() override {
        return WiFiErrorHelper::success();
    }
    void stop() override {}
    bool is_running() const override {
        return true;
    }
    WiFiError trigger_scan() override {
        return WiFiErrorHelper::success();
    }
    WiFiError get_scan_results(std::vector<WiFiNetwork>&) override {
        return WiFiErrorHelper::success();
    }
    WiFiError connect_network(const std::string&, const std::string&, bool) override {
        return WiFiErrorHelper::success();
    }
    WiFiError disconnect_network() override {
        return WiFiErrorHelper::success();
    }
    ConnectionStatus get_status() override {
        return {};
    }
    bool supports_5ghz() const override {
        return false;
    }
};

} // namespace

TEST_CASE("WifiBackend event handlers run outside the registry lock", "[wifi][events]") {
    DispatchingStubBackend backend;
    int late_calls = 0;
    backend.register_event_callback("SCAN_COMPLETE", [&](const std::string&) {
        // Re-entering the registry from a handler deadlocks if dispatch holds its lock.
        backend.register_event_callback("CONNECTED", [&](const std::string&) { late_calls++; });
    });

    // Detached so a deadlock fails the test instead of hanging it.
    std::promise<void> finished;
    auto done = finished.get_future();
    std::thread([&backend, p = std::move(finished)]() mutable {
        backend.dispatch_event("SCAN_COMPLETE");
        p.set_value();
    }).detach();
    REQUIRE(done.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    backend.dispatch_event("CONNECTED");
    CHECK(late_calls == 1);

    // The first handler registered for an event keeps it.
    int second = 0;
    backend.register_event_callback("CONNECTED", [&](const std::string&) { second++; });
    backend.dispatch_event("CONNECTED");
    CHECK(late_calls == 2);
    CHECK(second == 0);
}

TEST_CASE("forget_network removes the SSID from HelixScreen's own credential store",
          "[wifi][forget][store]") {
    // reconcile_saved_networks() re-adds anything left in the store at every backend init,
    // so the store file itself must lose the entry.
    ConfigDirGuard guard("forget_store");

    REQUIRE(helix::wifi::store::save({"StoredOnlyNet", "somepassword"}));
    REQUIRE(helix::wifi::store::load().size() == 1);

    WifiBackendMock backend;
    REQUIRE(backend.start().success());

    // Never connected through this backend instance — the store is the ONLY
    // place this credential exists, exactly the Adventurer 5M scenario
    // wifi_saved_config.h documents (SAVE_CONFIG replied OK but never wrote
    // the vendor config).
    WiFiError result = backend.forget_network("StoredOnlyNet");
    CHECK(result.success());

    auto remaining = helix::wifi::store::load();
    CHECK(remaining.empty());
}
