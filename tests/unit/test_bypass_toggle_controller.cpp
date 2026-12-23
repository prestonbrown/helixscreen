// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_bypass_toggle_controller.cpp
 * @brief Guard matrix for the shared bypass toggle policy.
 */

#include "ui_bypass_toggle_controller.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/chaining_mock_backend.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

/// PrinterState helper: set print_state_enum the way a status update would.
/// Same accessor the controller reads (singleton via app_globals), so test and
/// code under test can never disagree on which PrinterState holds the state.
void seed_print_state(PrintJobState state) {
    helix::test::set_wire_state(get_printer_state(), state);
}

/// Run the production wake path to completion. Two drains, because it is two
/// hops: the queued AmsState::on_backend_event bodies sync the backend and bump
/// ams_data_revision, and the observers that notification fires are themselves
/// deferred back onto the queue by observe<int>.
void settle_backend_events() {
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::UpdateQueue::instance().drain();
}

/// Install a started, zero-delay mock as AmsState's primary backend and hand
/// back the raw pointer — the controller resolves its backend through
/// AmsState::instance().get_backend(), so the mock must live there, not beside
/// the fixture. Same idiom as test_ams_bypass_preflight_wiring.cpp.
template <class Backend> class BypassToggleFixtureOf : public LVGLTestFixture {
  public:
    Backend* backend = nullptr;
    BypassToggleController controller;

    BypassToggleFixtureOf() {
        // PrinterState's subjects first — AmsState's init_subjects() observers
        // the print_state_enum subject, and the controller reads it raw. Same
        // order as test_abort_manager.cpp.
        get_printer_state().init_subjects(false);
        auto& ams = AmsState::instance();
        ams.init_subjects(false);

        auto owned = std::make_unique<Backend>(4);
        backend = owned.get();
        backend->set_operation_delay(0);
        ams.set_backend(std::move(owned));
        REQUIRE(backend->start());
    }

    ~BypassToggleFixtureOf() override {
        controller.cancel_pending();
        // Join any in-flight simulated op BEFORE detaching: the mock's threads
        // must not outlive the backend AmsState owns.
        if (backend) {
            backend->wait_for_operation_thread();
        }
        // Drain while the backend is still installed so queued backend-event
        // syncs do not leak into the next test.
        UpdateQueue::instance().drain();
        AmsState::instance().set_backend(nullptr);
    }
};
using BypassToggleFixture = BypassToggleFixtureOf<helix::test::ChainingMockBackend>;

/// What a sensor frame does in production: the backend's event syncs AmsState,
/// which bumps the revision the controller wakes on.
void deliver_sensor_frame() {
    AmsState::instance().sync_from_backend();
    lv_subject_t* revision = AmsState::instance().get_ams_data_revision_subject();
    lv_subject_set_int(revision, lv_subject_get_int(revision) + 1);
    settle_backend_events();
}

} // namespace

namespace {
/// Happy Hare's shape: disable_bypass() sends MMU_HOME and the bypass reading
/// changes only when the firmware reports the homed selector.
class SlowDisableBackend : public helix::test::ChainingMockBackend {
  public:
    using ChainingMockBackend::ChainingMockBackend;
    int disable_calls = 0;
    AmsError disable_bypass() override {
        ++disable_calls;
        return AmsErrorHelper::success();
    }
};
} // namespace

TEST_CASE("bypass toggle: a second tap while the disable is in flight sends nothing",
          "[ams][bypass-home]") {
    BypassToggleFixtureOf<SlowDisableBackend> fx;
    seed_print_state(PrintJobState::STANDBY);
    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();
    REQUIRE(fx.backend->enable_bypass().result == AmsResult::SUCCESS);

    fx.controller.toggle();
    fx.controller.toggle();
    CHECK(fx.backend->disable_calls == 1);

    // The firmware never answered: once the window passes a tap is a new request.
    fx.process_lvgl(BypassToggleController::kInFlightMs + 100);
    fx.controller.toggle();
    CHECK(fx.backend->disable_calls == 2);
}

namespace {
/// Happy Hare's failed unload: acked, Unloading then Idle, the lane still
/// loaded, and no ERROR, so the unload-first chain never settles.
class StuckUnloadBackend : public helix::test::ChainingMockBackend {
  public:
    using ChainingMockBackend::ChainingMockBackend;
    int unload_calls = 0;
    bool busy = false; ///< the unload still running (a cold nozzle heating first)
    AmsError unload_filament(int /*slot_index*/) override {
        ++unload_calls;
        return AmsErrorHelper::success();
    }
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = ChainingMockBackend::get_system_info();
        if (busy) {
            info.action = AmsAction::UNLOADING;
        }
        return info;
    }
};
} // namespace

TEST_CASE("bypass toggle chain: an unload that never settles holds taps only for a while",
          "[ams][bypass-home]") {
    enum class Unload { STUCK, SLOW, ABANDONED };
    const Unload unload = GENERATE(Unload::STUCK, Unload::SLOW, Unload::ABANDONED);
    CAPTURE(static_cast<int>(unload));
    BypassToggleFixtureOf<StuckUnloadBackend> fx;
    seed_print_state(PrintJobState::STANDBY);
    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());
    REQUIRE(fx.backend->unload_calls == 1);
    fx.controller.toggle();
    CHECK(fx.backend->unload_calls == 1);

    fx.backend->busy = unload == Unload::SLOW;
    fx.process_lvgl(BypassToggleController::kPendingChainMs + 100);

    if (unload == Unload::ABANDONED) {
        CHECK_FALSE(fx.controller.pending_enable());
        // Some other unload clears the lane later: nobody asked for bypass now.
        REQUIRE(fx.backend->ChainingMockBackend::unload_filament(0).result == AmsResult::SUCCESS);
        fx.backend->wait_for_operation_thread();
        deliver_sensor_frame();
        CHECK_FALSE(fx.backend->is_bypass_active());
    } else {
        fx.controller.toggle();
        CHECK(fx.backend->unload_calls == (unload == Unload::SLOW ? 1 : 2));
        CHECK(fx.controller.pending_enable());
        fx.backend->busy = false;
    }
}

// A Load offered on the bypass spool must not dispatch until bypass is engaged: the
// continuation runs on a successful engage and on nothing else.

TEST_CASE("ensure_engaged_then: runs inline when engaged, dropped when the owner goes",
          "[ams][bypass-home]") {
    const bool engaged = GENERATE(true, false);
    CAPTURE(engaged);
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);
    REQUIRE(
        (engaged ? fx.backend->unload_active_filament() : fx.backend->load_filament(0)).result ==
        AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    int ran = 0;
    if (engaged) {
        fx.controller.toggle();
        REQUIRE(fx.backend->is_bypass_active());
        fx.controller.ensure_engaged_then([&ran]() { ++ran; });
        CHECK(ran == 1);
        CHECK(fx.backend->is_bypass_active());
        return;
    }
    // The owning panel goes away mid-chain.
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    REQUIRE(fx.controller.pending_enable());
    fx.controller.cancel_pending();
    fx.backend->wait_for_operation_thread();
    settle_backend_events();
    CHECK_FALSE(fx.controller.poll_pending_engage());
    CHECK_FALSE(fx.backend->is_bypass_active());
    CHECK(ran == 0);
    // It stays dropped: a later engage is a different request.
    fx.controller.toggle();
    CHECK(fx.backend->is_bypass_active());
    CHECK(ran == 0);
}

TEST_CASE("ensure_engaged_then: the unload chain defers the continuation to the enable",
          "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    int ran = 0;
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    // Dispatching here would feed the bypass spool down a path still set to the
    // lane, which is the whole reason the continuation exists.
    CHECK(ran == 0);
    CHECK(fx.controller.pending_enable());

    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    CHECK(fx.backend->is_bypass_active());
    CHECK(ran == 1);
}

TEST_CASE("ensure_engaged_then: a failed unload never runs the continuation",
          "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    int ran = 0;
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    REQUIRE(fx.controller.pending_enable());
    // Join without draining, so the backend can be put into ERROR before any
    // sync settles the chain.
    fx.backend->wait_for_operation_thread();
    fx.backend->simulate_error(AmsResult::FILAMENT_JAM);

    settle_backend_events();
    REQUIRE_FALSE(fx.controller.pending_enable());
    CHECK_FALSE(fx.backend->is_bypass_active());
    CHECK(ran == 0);

    // The continuation belongs to the chain that failed: left armed, the next
    // engage — a plain tile toggle, nothing to do with Load — runs it. Clear the
    // fault first so that engage is refused for no other reason.
    REQUIRE(fx.backend->recover().result == AmsResult::SUCCESS);
    // recover() raises a brief transient action on the operation thread; join it
    // or the engage below is refused for a busy backend rather than for the
    // reason under test.
    fx.backend->wait_for_operation_thread();
    settle_backend_events();
    fx.controller.toggle();
    CHECK(fx.backend->is_bypass_active());
    CHECK(ran == 0);
}

TEST_CASE("ensure_engaged_then: a refused engage never runs the continuation",
          "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::PRINTING);

    int ran = 0;
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    CHECK(ran == 0);
    CHECK_FALSE(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());

    // The refusal must not leave the continuation armed for the next engage,
    // which would run a Load the user never asked for.
    seed_print_state(PrintJobState::STANDBY);
    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();
    fx.controller.toggle();
    REQUIRE(fx.backend->is_bypass_active());
    CHECK(ran == 0);
}
