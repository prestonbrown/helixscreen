// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_filament_op_claim.cpp
 * @brief The filament-op gate is a claim, not a check: exactly one op enters.
 *
 * AmsSubscriptionBackend::claim_filament_op() takes an in-flight flag in the same critical section
 * as the busy read and holds it across the do_* hook. No backend reads busy that early: the hooks
 * publish the action later, or wait for firmware to echo it.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_happy_hare.h"
#include "ams_error.h"
#include "ams_types.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsError;
using helix::AmsErrorHelper;
using helix::AmsResult;

namespace {

using namespace std::chrono_literals;

class PrintGateOnly : public helix::AmsBackendHappyHare {
    using AmsBackendHappyHare::AmsBackendHappyHare;
    FilamentOpGate filament_op_gate() const override {
        return FilamentOpGate::PrintActiveOnly;
    }
};

/// A backend whose do_* hooks are instrumented and controllable, and which
/// changes nothing else. Overriding the hooks (not the public entry points —
/// those are `final`) is the only way in, which is the NVI property under test.
///
/// Templated on the real backend so the same assertions run against both gate
/// modes: Happy Hare declares FilamentOpGate::Standard, PrintGateOnly the other.
template <typename Backend> class ClaimDouble : public Backend {
  public:
    ClaimDouble(MoonrakerAPI* api, helix::MoonrakerClient* client) : Backend(api, client) {
        this->running_.store(true);
    }

    /// Total do_* entries. The headline assertion: a refused op must not reach
    /// its hook at all, so this counts dispatches, not successes.
    std::atomic<int> hook_entries{0};

    /// When true the FIRST entrant parks until release() (or a 2s escape hatch).
    /// Later entrants never park — a wedged suite would hide the regression this
    /// file exists to catch, so an extra entrant has to run and be counted.
    std::atomic<bool> block_first_entrant{false};

    /// What the hook returns, and whether it throws instead. Both exercise claim
    /// release on a non-success exit.
    AmsError hook_result{AmsErrorHelper::success()};
    bool hook_throws{false};

    /// The busy state the gate consults, without a live Moonraker.
    void set_action_for_test(helix::AmsAction action) {
        std::lock_guard<std::mutex> lock(this->mutex_);
        this->system_info_.action = action;
    }

    /// Blocks until the first entrant is parked inside its hook.
    void wait_for_first_entrant() {
        std::unique_lock<std::mutex> lock(gate_m_);
        REQUIRE(gate_cv_.wait_for(lock, 5s, [this] { return entered_; }));
    }

    void release() {
        {
            std::lock_guard<std::mutex> lock(gate_m_);
            released_ = true;
        }
        gate_cv_.notify_all();
    }

  protected:
    AmsError do_load_filament(int) override {
        return run_hook();
    }
    AmsError do_unload_filament(int) override {
        return run_hook();
    }
    AmsError do_select_slot(int) override {
        return run_hook();
    }
    AmsError do_change_tool(int) override {
        return run_hook();
    }

  private:
    AmsError run_hook() {
        const int ordinal = hook_entries.fetch_add(1);

        if (ordinal == 0 && block_first_entrant.load()) {
            {
                std::lock_guard<std::mutex> lock(gate_m_);
                entered_ = true;
            }
            gate_cv_.notify_all();
            std::unique_lock<std::mutex> lock(gate_m_);
            // Bounded, so a broken gate fails the case and does not hang it.
            gate_cv_.wait_for(lock, 2s, [this] { return released_; });
        }

        if (hook_throws) {
            throw std::runtime_error("hook blew up");
        }
        return hook_result;
    }

    std::mutex gate_m_;
    std::condition_variable gate_cv_;
    bool entered_ = false;
    bool released_ = false;
};

struct ClaimFixture : public LVGLTestFixture {
    ClaimFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    void set_print_state(helix::PrintJobState s) {
        helix::test::set_wire_state(state, s);
    }

    /// Concurrency doubles get a NULL api on purpose: refuse_if_printing() reads
    /// the print state out of an lv_subject, and worker threads must not touch
    /// LVGL. A null api_ short-circuits it to success, leaving the claim as the
    /// only thing under test. Print-state assertions use with_api() instead,
    /// single-threaded.
    template <typename Backend> std::unique_ptr<ClaimDouble<Backend>> headless() {
        return std::make_unique<ClaimDouble<Backend>>(nullptr, nullptr);
    }

    template <typename Backend> std::unique_ptr<ClaimDouble<Backend>> with_api() {
        return std::make_unique<ClaimDouble<Backend>>(api.get(), &mock_client);
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
};

} // namespace

TEST_CASE_METHOD(ClaimFixture, "AMS filament op: a second op cannot enter while one is dispatching",
                 "[ams][threading][claim]") {
    auto second_is_refused = [](auto backend) {
        backend->block_first_entrant.store(true);
        AmsError first_result = AmsErrorHelper::busy("not yet run");
        std::thread first([&] { first_result = backend->load_filament(0); });

        // Parked in its hook with the action still IDLE: only the claim can refuse the next one.
        backend->wait_for_first_entrant();
        CHECK(backend->get_current_action() == helix::AmsAction::IDLE);
        const AmsError contender = backend->change_tool(1);
        backend->release();
        first.join();

        CHECK(first_result.success());
        CHECK(contender.result == AmsResult::BUSY);
        CHECK(backend->hook_entries.load() == 1);
    };
    second_is_refused(headless<helix::AmsBackendHappyHare>());
    // FilamentOpGate::PrintActiveOnly skips the busy check, not the claim.
    second_is_refused(headless<PrintGateOnly>());
}

TEST_CASE_METHOD(ClaimFixture, "AMS filament op: exactly one of many concurrent ops wins",
                 "[ams][threading][claim]") {
    constexpr int kThreads = 8;
    auto backend = headless<helix::AmsBackendHappyHare>();
    backend->block_first_entrant.store(true);

    std::atomic<bool> go{false};
    std::atomic<int> refused{0};
    std::vector<AmsError> results(kThreads, AmsErrorHelper::success());
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            while (!go.load()) {
                std::this_thread::yield();
            }
            results[static_cast<size_t>(i)] = backend->load_filament(i);
            if (!results[static_cast<size_t>(i)].success()) {
                ++refused;
            }
        });
    }
    go.store(true);
    // The winner keeps the claim until every other op has been turned away.
    for (int i = 0; i < 1000 && refused.load() < kThreads - 1; ++i) {
        std::this_thread::sleep_for(1ms);
    }
    backend->release();
    for (auto& t : threads) {
        t.join();
    }

    CHECK(backend->hook_entries.load() == 1);
    CHECK(refused.load() == kThreads - 1);
    for (const AmsError& r : results) {
        CHECK((r.success() || r.result == AmsResult::BUSY));
    }
}

// A leaked claim is a backend that refuses everything with no action to explain it.

TEST_CASE_METHOD(ClaimFixture, "AMS filament op: the claim is released on every exit path",
                 "[ams][claim]") {
    SECTION("hook returned success") {
        auto backend = headless<helix::AmsBackendHappyHare>();
        CHECK(backend->load_filament(0).success());
        CHECK(backend->load_filament(0).success());
        CHECK(backend->hook_entries.load() == 2);
    }

    SECTION("hook returned a failure") {
        auto backend = headless<helix::AmsBackendHappyHare>();
        backend->hook_result = AmsErrorHelper::invalid_slot(helix::ui::LaneNoun::Slot, 9, 3);
        CHECK(backend->load_filament(9).result == AmsResult::INVALID_SLOT);
        backend->hook_result = AmsErrorHelper::success();
        CHECK(backend->load_filament(0).success());
    }

    SECTION("hook threw") {
        auto backend = headless<helix::AmsBackendHappyHare>();
        backend->hook_throws = true;
        CHECK_THROWS(backend->load_filament(0));
        backend->hook_throws = false;
        CHECK(backend->load_filament(0).success());
    }

    SECTION("the print-active gate refused, so the hook never ran") {
        auto backend = with_api<helix::AmsBackendHappyHare>();
        set_print_state(helix::PrintJobState::PRINTING);
        const AmsError refused = backend->load_filament(0);
        CHECK_FALSE(refused.success());
        CHECK(backend->hook_entries.load() == 0);

        // The refusal claimed before it checked the print state. If that claim
        // leaked, the backend is dead for the rest of its life.
        set_print_state(helix::PrintJobState::STANDBY);
        CHECK(backend->load_filament(0).success());
        CHECK(backend->hook_entries.load() == 1);
    }

    SECTION("a backend that reports busy is refused without claiming") {
        auto backend = headless<helix::AmsBackendHappyHare>();
        backend->set_action_for_test(helix::AmsAction::UNLOADING);
        CHECK(backend->load_filament(0).result == AmsResult::BUSY);
        backend->set_action_for_test(helix::AmsAction::IDLE);
        CHECK(backend->load_filament(0).success());
    }
}
