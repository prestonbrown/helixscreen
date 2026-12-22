// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Seeding temperature history from Moonraker's temperature_store (#944, #1245).
// The seed re-runs on every discovery and reconnect, so it must not duplicate
// timestamps where the store and live samples overlap, nor drop local history
// older than the store window (a restarted Klipper holds only seconds).

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/temperature_history_manager.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/temperature_history_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

// A fixed wall-clock base (Unix ms) so timestamp math is deterministic.
constexpr int64_t kNow = 1700000000000LL;
} // namespace

class TempStoreSeedTestFixture : public LVGLTestFixture {
  public:
    TempStoreSeedTestFixture() {
        printer_state_.init_subjects(false);
        manager_ = std::make_unique<TemperatureHistoryManager>(printer_state_);
    }

    ~TempStoreSeedTestFixture() {
        manager_.reset();
        helix::ui::UpdateQueue::instance().drain();
    }

  protected:
    PrinterState printer_state_;
    std::unique_ptr<TemperatureHistoryManager> manager_;
};

TEST_CASE_METHOD(TempStoreSeedTestFixture, "seed_from_store fills empty history", "[temp][seed]") {
    TemperatureStore store;
    store["extruder"].temperatures = {200.0f, 201.0f, 202.5f, 203.0f, 205.4f};
    store["extruder"].targets = {210.0f, 210.0f, 210.0f, 210.0f, 210.0f};
    // Sensor-only key: temperatures but no targets/powers.
    store["temperature_sensor foo"].temperatures = {30.0f, 31.2f, 32.0f};

    manager_->seed_from_store(store, kNow);

    auto ex = manager_->get_samples_since("extruder", 0);
    REQUIRE(ex.size() == 5);

    // Timestamps: 1 Hz spacing, newest == kNow, oldest first.
    REQUIRE(ex.back().timestamp_ms == kNow);
    REQUIRE(ex.front().timestamp_ms == kNow - 4000);
    for (size_t i = 0; i < ex.size(); ++i) {
        int64_t expected = kNow - static_cast<int64_t>(4 - i) * 1000;
        REQUIRE(ex[i].timestamp_ms == expected);
    }

    // Decidegree conversion (×10) for temps and targets.
    REQUIRE(ex.front().temp_deci == 2000);
    REQUIRE(ex[2].temp_deci == 2025);
    REQUIRE(ex.back().temp_deci == 2054);
    REQUIRE(ex.front().target_deci == 2100);
    REQUIRE(ex.back().target_deci == 2100);

    auto foo = manager_->get_samples_since("temperature_sensor foo", 0);
    REQUIRE(foo.size() == 3);
    REQUIRE(foo.back().timestamp_ms == kNow);
    REQUIRE(foo.front().timestamp_ms == kNow - 2000);
    REQUIRE(foo[1].temp_deci == 312); // 31.2 -> 312
    // No targets provided -> target_deci defaults to 0.
    for (const auto& s : foo) {
        REQUIRE(s.target_deci == 0);
    }
}

TEST_CASE_METHOD(TempStoreSeedTestFixture,
                 "seed_from_store replaces its window and keeps older local history",
                 "[temp][seed][1245]") {
    // Ten minutes back, spaced past the write throttle.
    constexpr int kLocalCount = 20;
    const int64_t local_start = kNow - 600000;
    for (int i = 0; i < kLocalCount; ++i) {
        REQUIRE(TemperatureHistoryManagerTestAccess::add_sample(
            *manager_, "extruder", 1900 + i, 2100, local_start + static_cast<int64_t>(i) * 1000));
    }
    // Live samples that landed while the RPC was in flight: one inside the store
    // window, off its 1 Hz grid, and one newer than it.
    REQUIRE(TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder", 500, 0,
                                                            kNow - 1500));
    REQUIRE(TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder", 2100, 2100,
                                                            kNow + 5000));

    TemperatureStore store;
    store["extruder"].temperatures = {200.0f, 201.0f, 202.0f, 203.0f};
    manager_->seed_from_store(store, kNow);

    auto s = manager_->get_samples_since("extruder", 0);
    REQUIRE(s.size() == kLocalCount + 4); // both live samples superseded
    CHECK(s.front().timestamp_ms == local_start);
    CHECK(s.front().temp_deci == 1900);
    CHECK(s[kLocalCount - 1].timestamp_ms == local_start + (kLocalCount - 1) * 1000);
    CHECK(s[kLocalCount].timestamp_ms == kNow - 3000);
    CHECK(s[kLocalCount].temp_deci == 2000);
    CHECK(s.back().timestamp_ms == kNow);
    CHECK(s.back().temp_deci == 2030);
    for (size_t i = 1; i < s.size(); ++i) {
        INFO("pair " << i << ": " << s[i - 1].timestamp_ms << " -> " << s[i].timestamp_ms);
        CHECK(s[i].timestamp_ms - s[i - 1].timestamp_ms >=
              TemperatureHistoryManager::kSampleIntervalMs);
    }
}

TEST_CASE_METHOD(TempStoreSeedTestFixture, "seed_from_store drops the store's bad values",
                 "[temp][seed][1245]") {
    const int64_t local_ts = kNow - 300000;
    REQUIRE(
        TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder", 1900, 0, local_ts));

    // All bad: local history is left alone.
    TemperatureStore store;
    store["extruder"].temperatures = {0.0f, 0.0f, 0.0f};
    manager_->seed_from_store(store, kNow);
    auto s = manager_->get_samples_since("extruder", 0);
    REQUIRE(s.size() == 1);
    CHECK(s.front().timestamp_ms == local_ts);
    CHECK(s.front().temp_deci == 1900);

    // 0.0 is Klipper's "no data" placeholder and 401 is past the live ceiling of
    // 4000 deci. Survivors keep the timestamp their original index earned.
    store["extruder"].temperatures = {0.0f, 200.0f, 401.0f, 205.0f};
    manager_->seed_from_store(store, kNow);
    s = manager_->get_samples_since("extruder", 0);
    REQUIRE(s.size() == 3);
    CHECK(s[1].temp_deci == 2000);
    CHECK(s[1].timestamp_ms == kNow - 2000);
    CHECK(s[2].temp_deci == 2050);
    CHECK(s[2].timestamp_ms == kNow);
}

TEST_CASE_METHOD(TempStoreSeedTestFixture, "seed_from_store caps at HISTORY_SIZE", "[temp][seed]") {
    const size_t n = TemperatureHistoryManager::kHistorySize + 100; // 1300
    std::vector<float> temps;
    temps.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        temps.push_back(static_cast<float>((i % 300) + 1)); // positive, varied
    }

    TemperatureStore store;
    store["extruder"].temperatures = temps;
    manager_->seed_from_store(store, kNow);

    REQUIRE(manager_->get_sample_count("extruder") == TemperatureHistoryManager::kHistorySize);

    auto s = manager_->get_samples("extruder");
    REQUIRE(s.size() == static_cast<size_t>(TemperatureHistoryManager::kHistorySize));

    // Newest kept == kNow; oldest kept dropped the first 100 synthesized points.
    REQUIRE(s.back().timestamp_ms == kNow);
    REQUIRE(s.front().timestamp_ms ==
            kNow - static_cast<int64_t>(TemperatureHistoryManager::kHistorySize - 1) * 1000);

    // Value identity of the retained window: newest is temps.back(), oldest
    // kept is the original index (n - kHistorySize) == 100.
    REQUIRE(s.back().temp_deci == static_cast<int>(std::lround(temps.back() * 10.0f)));
    REQUIRE(
        s.front().temp_deci ==
        static_cast<int>(std::lround(temps[n - TemperatureHistoryManager::kHistorySize] * 10.0f)));
}

TEST_CASE("parse_temperature_store parses a populated payload", "[temp][seed]") {
    json result = {
        {"extruder",
         {{"temperatures", {200.0, 201.0}}, {"targets", {210.0, 210.0}}, {"powers", {0.5, 0.6}}}},
        {"temperature_sensor foo", {{"temperatures", {30.0, 31.0, 32.0}}}}};

    TemperatureStore store = MoonrakerClient::parse_temperature_store(result);
    REQUIRE(store.size() == 2);

    const auto& ex = store.at("extruder");
    REQUIRE(ex.temperatures.size() == 2);
    REQUIRE(ex.targets.size() == 2);
    REQUIRE(ex.powers.size() == 2);
    REQUIRE(ex.temperatures[0] == Catch::Approx(200.0));
    REQUIRE(ex.targets[1] == Catch::Approx(210.0));

    const auto& foo = store.at("temperature_sensor foo");
    REQUIRE(foo.temperatures.size() == 3);
    REQUIRE(foo.targets.empty());
    REQUIRE(foo.powers.empty());
    REQUIRE(foo.temperatures[2] == Catch::Approx(32.0));

    // A non-object result parses to an empty store.
    REQUIRE(MoonrakerClient::parse_temperature_store(json::array()).empty());
}
