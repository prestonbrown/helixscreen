// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_backend_factories.cpp
 * @brief WiFiManager's backend factory: what a manager that is given no
 *        backend asks of it, and the scope that installs it.
 *
 * A manager asks for the backend it starts with and for the wpa_supplicant
 * fallback it swaps to after INIT_FAILED. A factory is installed for a scope
 * alone (WiFiManager::ScopedBackendFactory), so each case here opens its own.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "runtime_config.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

using helix::WiFiManager;

// Test mode, so the backend the platform's own path builds is a mock too.
struct BackendFactoryFixture : LVGLTestFixture {
    ScopedRuntimeConfig scoped_config;

    BackendFactoryFixture() {
        auto* rc = get_runtime_config();
        rc->test_mode = true;
        rc->use_real_wifi = false;
    }
};

// One ask of the factory: who asked, with what.
struct WifiAsk {
    const WiFiManager* owner;
    bool silent;
    bool fallback;
};

// A factory that hands a fresh mock on every ask and remembers both.
struct HandingFactory {
    std::vector<WifiAsk> asks;
    std::vector<WifiBackendMock*> handed;

    WiFiManager::BackendFactory fn() {
        return [this](const WiFiManager& owner, bool silent, bool fallback) {
            asks.push_back({&owner, silent, fallback});
            auto mock = std::make_unique<WifiBackendMock>();
            handed.push_back(mock.get());
            return mock;
        };
    }
};

} // namespace

TEST_CASE_METHOD(BackendFactoryFixture,
                 "a scope installs its factory, and what it replaced is back when the scope ends",
                 "[wifi][backend_factory]") {
    HandingFactory a;
    HandingFactory b;
    {
        WiFiManager::ScopedBackendFactory scope_a(a.fn());
        {
            WiFiManager built(/*silent=*/true);
            REQUIRE(a.asks.size() == 1);
            a.handed.back()->set_connected_state(true, "A", "192.168.1.10", 70);
            CHECK(built.is_connected());
        }
        {
            WiFiManager::ScopedBackendFactory scope_b(b.fn());
            {
                WiFiManager built(/*silent=*/true);
                REQUIRE(b.asks.size() == 1);
                b.handed.back()->set_connected_state(true, "B", "192.168.1.10", 70);
                CHECK(built.is_connected());
            }
            CHECK(a.asks.size() == 1);
        }
        {
            // The inner scope is gone: a manager built now is answered by the
            // outer one's factory.
            WiFiManager built(/*silent=*/true);
            REQUIRE(a.asks.size() == 2);
            a.handed.back()->set_connected_state(true, "A", "192.168.1.10", 70);
            CHECK(built.is_connected());
            CHECK(b.asks.size() == 1);
        }
    }
    {
        // Outside every scope no factory is installed: the manager asks
        // neither and builds the platform's backend itself.
        WiFiManager built(/*silent=*/true);
        CHECK(a.asks.size() == 2);
        CHECK(b.asks.size() == 1);
        CHECK(built.has_hardware());
    }
}

TEST_CASE_METHOD(
    BackendFactoryFixture,
    "WiFiManager asks the installed factory for the backend it starts with, passing itself",
    "[wifi][backend_factory]") {
    HandingFactory factory;
    WiFiManager::ScopedBackendFactory scope(factory.fn());

    auto wm = std::make_shared<WiFiManager>(/*silent=*/true);
    wm->init_self_reference(wm);

    REQUIRE(factory.asks.size() == 1);
    CHECK(factory.asks[0].owner == wm.get());
    CHECK(factory.asks[0].silent);
    CHECK_FALSE(factory.asks[0].fallback);
    // The manager drives the backend it was handed: the mock's state shows through.
    factory.handed.back()->set_connected_state(true, "Home", "192.168.1.10", 70);
    CHECK(wm->is_connected());

    wm.reset();
}

TEST_CASE_METHOD(BackendFactoryFixture,
                 "WiFiManager builds the platform's backend when the factory answers null",
                 "[wifi][backend_factory]") {
    int asks = 0;
    WiFiManager::ScopedBackendFactory scope([&](const WiFiManager&, bool, bool) {
        ++asks;
        return nullptr;
    });

    auto wm = std::make_shared<WiFiManager>(/*silent=*/true);
    wm->init_self_reference(wm);

    CHECK(asks == 1);
    // The platform's backend in test mode is the mock: it is there to ask,
    // where a manager left without one reports no hardware, and it answers
    // for a dual-band radio.
    CHECK(wm->has_hardware());
    CHECK(wm->supports_5ghz());

    wm.reset();
}

// The wpa_supplicant fallback exists on the Linux desktop path alone; the
// manager compiles the swap out elsewhere, under the same guard.
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(ESP_PLATFORM)
namespace {

// A first backend whose INIT_FAILED the manager answers with the fallback.
class FallbackCapableMock : public WifiBackendMock {
  public:
    bool supports_wpa_supplicant_fallback() const override {
        return true;
    }
};

// What each backend was told to do.
struct StartsAndStops {
    int starts = 0;
    int stops = 0;
};

class CountingMock : public FallbackCapableMock {
  public:
    explicit CountingMock(StartsAndStops& count) : count_(count) {}

    void start_async() override {
        ++count_.starts;
        WifiBackendMock::start_async();
    }
    void stop() override {
        ++count_.stops;
        WifiBackendMock::stop();
    }

  private:
    StartsAndStops& count_;
};

} // namespace

TEST_CASE_METHOD(
    BackendFactoryFixture,
    "WiFiManager asks the factory again for the fallback at the swap, and drives what it is given",
    "[wifi][backend_factory]") {
    std::vector<WifiAsk> asks;
    StartsAndStops first_count;
    StartsAndStops fallback_count;
    WiFiManager::ScopedBackendFactory scope(
        [&](const WiFiManager& owner, bool silent, bool fallback) {
            asks.push_back({&owner, silent, fallback});
            return std::make_unique<CountingMock>(fallback ? fallback_count : first_count);
        });

    auto wm = std::make_shared<WiFiManager>(/*silent=*/true);
    wm->init_self_reference(wm);
    REQUIRE(asks.size() == 1);
    REQUIRE(first_count.starts == 1);

    helix::WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/true, "init failed");
    REQUIRE(wait_until([&] { return asks.size() == 2; }));

    CHECK(asks[1].owner == wm.get());
    CHECK(asks[1].silent);
    CHECK(asks[1].fallback);
    // The failed backend was stopped and the replacement started: the manager
    // installed what it was handed for the swap.
    CHECK(first_count.stops == 1);
    CHECK(fallback_count.starts == 1);

    wm.reset();
}

TEST_CASE_METHOD(BackendFactoryFixture,
                 "a factory that answers null leaves the fallback to the manager",
                 "[wifi][backend_factory]") {
    std::vector<WifiAsk> asks;
    WiFiManager::ScopedBackendFactory scope(
        [&](const WiFiManager& owner, bool silent, bool fallback) {
            asks.push_back({&owner, silent, fallback});
            return nullptr;
        });
    // The manager was given its first backend, so the only ask is the fallback's.
    auto wm = std::make_shared<WiFiManager>(std::make_unique<FallbackCapableMock>(),
                                            /*silent=*/true);
    wm->init_self_reference(wm);

    helix::WiFiManagerTestAccess::fire_init_failed(*wm, /*silent=*/true, "init failed");
    REQUIRE(wait_until([&] { return asks.size() == 1; }));

    CHECK(asks[0].owner == wm.get());
    CHECK(asks[0].fallback);
    // The manager built the fallback itself: the swap left it with a backend.
    CHECK(wm->has_hardware());

    wm.reset();
}
#endif
