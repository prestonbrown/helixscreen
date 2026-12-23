// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/temperature_history_manager.h"
#include "../../include/temperature_sensor_manager.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/temperature_history_manager_test_access.h"
#include "../ui_test_utils.h"
#include "printer_temperature_state.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

// A fixed wall-clock base (Unix ms) so timestamp math is deterministic.
constexpr int64_t kNow = 1700000000000LL;

} // namespace

class TemperatureHistoryManagerTestFixture : public LVGLTestFixture {
  public:
    TemperatureHistoryManagerTestFixture() {
        printer_state_.init_subjects(false);
        manager_ = std::make_unique<TemperatureHistoryManager>(printer_state_);
    }

    ~TemperatureHistoryManagerTestFixture() {
        manager_.reset();
        helix::ui::UpdateQueue::instance().drain();
    }

  protected:
    /// Extruder reading in decidegrees, through the PrinterState subject.
    void set_extruder_temp(int decidegrees) {
        lv_subject_set_int(printer_state_.temperature_state().get_active_extruder_temp_subject(),
                           decidegrees);
        helix::ui::UpdateQueue::instance().drain();
    }

    void set_extruder_target(int decidegrees) {
        lv_subject_set_int(printer_state_.temperature_state().get_active_extruder_target_subject(),
                           decidegrees);
        helix::ui::UpdateQueue::instance().drain();
    }

    /**
     * @brief Wait for sample count to reach expected value
     *
     * @param heater Heater name (e.g., "extruder")
     * @param count Expected sample count
     * @param timeout_ms Maximum time to wait
     * @return true if count reached, false if timeout
     */
    bool wait_for_sample_count(const std::string& heater, int count, int timeout_ms = 500) {
        for (int i = 0; i < timeout_ms / 10; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            if (manager_->get_sample_count(heater) >= count) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    /**
     * @brief Get current Unix timestamp in milliseconds
     */
    static int64_t now_ms() {
        using namespace std::chrono;
        return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    PrinterState printer_state_;
    std::unique_ptr<TemperatureHistoryManager> manager_;
};

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager stores sample when temperature subject changes",
                 "[temperature_history]") {
    int64_t before_ms = now_ms();

    set_extruder_temp(2053);   // 205.3°C
    set_extruder_target(2100); // 210.0°C target

    REQUIRE(wait_for_sample_count("extruder", 1, 100));

    auto samples = manager_->get_samples("extruder");
    REQUIRE(samples.size() == 1);
    REQUIRE(samples[0].temp_deci == 2053);
    REQUIRE(samples[0].target_deci == 2100);
    REQUIRE(samples[0].timestamp_ms >= before_ms);
    REQUIRE(samples[0].timestamp_ms <= now_ms());
}

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager evicts oldest samples at HISTORY_SIZE",
                 "[temperature_history]") {
    int64_t base_ts = now_ms();

    helix::test::SampleChecks fill;
    for (int i = 0; i < TemperatureHistoryManager::kHistorySize; ++i) {
        int64_t ts = base_ts + (i * TemperatureHistoryManager::kSampleIntervalMs);
        bool stored = TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder",
                                                                      2000 + i, 2100, ts);
        SAMPLE_REQUIRE(fill, stored, i);
    }
    fill.done(TemperatureHistoryManager::kHistorySize);

    REQUIRE(manager_->get_sample_count("extruder") == TemperatureHistoryManager::kHistorySize);

    int64_t overflow_ts = base_ts + (TemperatureHistoryManager::kHistorySize *
                                     TemperatureHistoryManager::kSampleIntervalMs);
    // 3999 deci: a distinct value inside the recorder's 4000 ceiling.
    bool overflow_stored = TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder",
                                                                           3999, 2100, overflow_ts);
    REQUIRE(overflow_stored);

    REQUIRE(manager_->get_sample_count("extruder") == TemperatureHistoryManager::kHistorySize);

    auto samples = manager_->get_samples("extruder");
    REQUIRE(samples.back().temp_deci == 3999);

    REQUIRE(samples.front().temp_deci != 2000);
    REQUIRE(samples.front().temp_deci == 2001); // Second sample is now first
}

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager notifies each observer until it is removed",
                 "[temperature_history]") {
    std::vector<std::string> first;
    std::vector<std::string> second;
    TemperatureHistoryManager::HistoryCallback callback1 = [&](const std::string& heater) {
        first.push_back(heater);
    };
    TemperatureHistoryManager::HistoryCallback callback2 = [&](const std::string& heater) {
        second.push_back(heater);
    };
    manager_->add_observer(&callback1);
    manager_->add_observer(&callback2);

    const int64_t ts = now_ms();
    TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder", 2000, 2100, ts);
    TemperatureHistoryManagerTestAccess::add_sample(*manager_, "heater_bed", 600, 700, ts);
    CHECK(first == std::vector<std::string>{"extruder", "heater_bed"});
    CHECK(second == first);

    manager_->remove_observer(&callback1);
    TemperatureHistoryManagerTestAccess::add_sample(*manager_, "extruder", 2050, 2100, ts + 1000);
    CHECK(first.size() == 2);
    CHECK(second.size() == 3);
}

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager handles concurrent reads and writes",
                 "[temperature_history][slow]") {
    std::atomic<int> reads_completed{0};
    std::atomic<int> writes_completed{0};

    // Start writer thread
    std::thread writer([&]() {
        int64_t ts = now_ms();
        for (int i = 0; i < 100; ++i) {
            TemperatureHistoryManagerTestAccess::add_sample(
                *manager_, "extruder", 2000 + i, 2100,
                ts + (i * TemperatureHistoryManager::kSampleIntervalMs));
            writes_completed++;
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    });

    // Start reader threads
    std::thread reader1([&]() {
        while (reads_completed < 50) {
            auto samples = manager_->get_samples("extruder");
            (void)samples.size(); // Use result to prevent optimization
            reads_completed++;
        }
    });

    std::thread reader2([&]() {
        while (reads_completed < 50) {
            auto count = manager_->get_sample_count("extruder");
            (void)count;
            reads_completed++;
        }
    });

    writer.join();
    reader1.join();
    reader2.join();

    REQUIRE(writes_completed > 0);
    REQUIRE(reads_completed > 0);

    // And: data is consistent (count matches vector size)
    auto final_samples = manager_->get_samples("extruder");
    auto final_count = manager_->get_sample_count("extruder");
    REQUIRE(static_cast<int>(final_samples.size()) == final_count);
}

// Test Case: Per-Extruder Recording (multi-tool changers)
//
// A tool changer exposes extruder, extruder1..extruderN. Each one needs its own
// history bucket keyed by its real Klipper name, because TempGraphController's
// backfill asks for history by that name. Recording every tool's reading into a
// single "extruder" bucket puts the ACTIVE tool's trace under Nozzle 1 and
// leaves every idle tool frozen at whatever seed_from_store loaded.

// A tool changer exposes extruder..extruderN, and the graph's backfill asks for
// history by those names. One shared "extruder" bucket would draw the active
// tool's trace under Nozzle 1 and leave every idle tool frozen.
TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager keeps each extruder's readings and target apart",
                 "[temperature_history][multi_tool]") {
    // Discovered after the manager was built, as at startup.
    auto& temps = printer_state_.temperature_state();
    temps.init_extruders({"extruder", "extruder1", "extruder2"});
    helix::ui::UpdateQueue::instance().drain();

    struct Row {
        const char* name;
        int temp, target;
    };
    const Row rows[] = {{"extruder", 438, 0}, {"extruder1", 419, 2300}, {"extruder2", 2295, 2100}};
    for (const Row& row : rows) {
        lv_subject_set_int(temps.get_extruder_target_subject(row.name), row.target);
    }
    helix::ui::UpdateQueue::instance().drain();
    for (const Row& row : rows) {
        lv_subject_set_int(temps.get_extruder_temp_subject(row.name), row.temp);
    }
    helix::ui::UpdateQueue::instance().drain();

    for (const Row& row : rows) {
        INFO(row.name);
        REQUIRE(manager_->get_sample_count(row.name) == 1);
        CHECK(manager_->get_samples(row.name).back().temp_deci == row.temp);
        CHECK(manager_->get_samples(row.name).back().target_deci == row.target);
    }
}

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager drops the pre-discovery extruder fallback",
                 "[temperature_history][multi_tool]") {
    // Before discovery there are no per-extruder subjects, so the active
    // subject is the only source — keep recording it so a graph opened during
    // startup still has a trace.
    lv_subject_set_int(printer_state_.temperature_state().get_active_extruder_temp_subject(), 2000);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(manager_->get_sample_count("extruder") == 1);

    // Once discovery lands, the per-extruder subjects take over and the
    // fallback must go away, or a tool change reintroduces the mixing bug.
    printer_state_.temperature_state().init_extruders({"extruder", "extruder1"});
    helix::ui::UpdateQueue::instance().drain();

    lv_subject_set_int(printer_state_.temperature_state().get_active_extruder_temp_subject(), 2295);
    helix::ui::UpdateQueue::instance().drain();

    for (const auto& sample : manager_->get_samples("extruder")) {
        REQUIRE(sample.temp_deci != 2295);
    }
}

// #1348: rejected samples are logged per state transition, not per sample

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager bounds logging for a permanently open thermistor",
                 "[1348][temperature_history]") {
    // An unmounted tool on a MedusaHC reads ~-70C forever, and the user sets
    // min_temp: -100 so Klipper tolerates it. Every sample is rejected, which
    // used to mean every sample was logged: 19,098 of 20,000 crash-ring lines
    // in one debug bundle were this one message.
    constexpr int64_t kSamples = 600; // ten minutes at 1 Hz
    const int64_t base = now_ms();
    const int64_t lines_before =
        TemperatureHistoryManagerTestAccess::reject_log(*manager_).log_events();

    for (int64_t i = 0; i < kSamples; ++i) {
        const bool stored = TemperatureHistoryManagerTestAccess::add_sample(
            *manager_, "extruder4", -700, 0, base + i * 1000);
        // Rejection behaviour itself is unchanged.
        REQUIRE_FALSE(stored);
    }
    REQUIRE(manager_->get_sample_count("extruder4") == 0);

    const auto& policy = TemperatureHistoryManagerTestAccess::reject_log(*manager_);

    // Every drop is still accounted for...
    CHECK(policy.dropped_in_run("extruder4") == kSamples);
    // ...but the recorder asked for only a handful of lines, not 600.
    const int64_t lines = policy.log_events() - lines_before;
    CHECK(lines > 0);
    CHECK(lines <= 5);
}

TEST_CASE_METHOD(TemperatureHistoryManagerTestFixture,
                 "TemperatureHistoryManager records a heater_generic's target",
                 "[temperature_history][heater_generic]") {
    auto& tsm = helix::sensors::TemperatureSensorManager::instance();
    tsm.init_subjects();
    tsm.set_sync_mode(true);
    tsm.discover(helix::test::discovery_of({"heater_generic filament_dryer"}));
    // A manager built after discovery subscribes to what discovery found. (The
    // fixture's was built before the sensor manager's subjects existed here.)
    manager_ = std::make_unique<TemperatureHistoryManager>(printer_state_);
    helix::ui::UpdateQueue::instance().drain();

    tsm.update_from_status({{"heater_generic filament_dryer", {{"target", 55.0}}}});
    tsm.update_from_status({{"heater_generic filament_dryer", {{"temperature", 48.5}}}});

    REQUIRE(wait_for_sample_count("heater_generic filament_dryer", 1, 200));
    auto samples = manager_->get_samples("heater_generic filament_dryer");
    CHECK(samples.back().temp_deci == 485);
    CHECK(samples.back().target_deci == 550);

    tsm.discover({});
    tsm.set_sync_mode(false);
}

// Seeding temperature history from Moonraker's temperature_store (#944, #1245).
// The seed re-runs on every discovery and reconnect, so it must not duplicate
// timestamps where the store and live samples overlap, nor drop local history
// older than the store window (a restarted Klipper holds only seconds).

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
