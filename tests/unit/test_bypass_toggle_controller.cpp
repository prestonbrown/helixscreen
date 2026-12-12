// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_bypass_toggle_controller.cpp
 * @brief Guard matrix for the shared bypass toggle policy.
 *
 * Run with: ./build/bin/helix-tests "[bypass-home]"
 */

#include "ui_bypass_toggle_controller.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/chaining_mock_backend.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_mock.h"
#include "ams_bypass_policy.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "panel_widget_registry.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <algorithm>
#include <memory>
#include <string_view>
#include <vector>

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

/// Raise a host-side pre-print phase: print_stats still reads standby, but the
/// lifecycle becomes Preparing. The wire cannot express this window at all.
void seed_preprint_phase(helix::PrintStartPhase phase) {
    get_printer_state().print_state().set_print_start_state(phase, "", 0);
    helix::ui::UpdateQueue::instance().drain();
}

/// Run the production wake path to completion. Two drains, because it is two
/// hops: the queued AmsState::on_backend_event bodies sync the backend and bump
/// ams_data_revision, and the observers that notification fires are themselves
/// deferred back onto the queue by observe<int>.
void settle_backend_events() {
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::UpdateQueue::instance().drain();
}

/// Records every value ams_action publishes, so a test can assert which edges
/// were actually observable instead of assuming the one it wants was.
class ActionRecorder {
  public:
    explicit ActionRecorder(lv_subject_t* subject) {
        // Immediate rather than deferred: recording a published value must not
        // itself be reordered against the drains the tests count on. It only
        // appends, so it touches no observer lifecycle.
        guard_ = helix::ui::observe<int>(
            subject, this,
            [](ActionRecorder* self, int value) {
                self->seen_.push_back(static_cast<AmsAction>(value));
            },
            AmsState::instance().get_subjects_lifetime(), helix::ui::Dispatch::Immediate);
    }

    [[nodiscard]] bool saw(AmsAction action) const {
        return std::find(seen_.begin(), seen_.end(), action) != seen_.end();
    }

  private:
    std::vector<AmsAction> seen_;
    ObserverGuard guard_;
};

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

/// A backend whose head sensor can still read loaded after its unload is acked,
/// and whose enable_bypass() refuses on that reading, as AD5X IFS's does until
/// the next head switch frame.
class HeadSensorMockBackend : public helix::test::ChainingMockBackend {
  public:
    using ChainingMockBackend::ChainingMockBackend;
    bool head_reads_loaded = false;
    int enable_calls = 0;
    int enable_refusals = 0;

    [[nodiscard]] bool load_unloads_toolhead_now() const override {
        return head_reads_loaded;
    }
    AmsError enable_bypass() override {
        ++enable_calls;
        if (head_reads_loaded) {
            ++enable_refusals;
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first", "", "");
        }
        return ChainingMockBackend::enable_bypass();
    }
};

/// What a sensor frame does in production: the backend's event syncs AmsState,
/// which bumps the revision the controller wakes on.
void deliver_sensor_frame() {
    AmsState::instance().sync_from_backend();
    lv_subject_t* revision = AmsState::instance().get_ams_data_revision_subject();
    lv_subject_set_int(revision, lv_subject_get_int(revision) + 1);
    settle_backend_events();
}

} // namespace

TEST_CASE("bypass toggle: refuses while printing", "[ams][bypass-home]") {
    BypassToggleFixture fx;
    REQUIRE_FALSE(fx.backend->is_bypass_active());
    seed_print_state(PrintJobState::PRINTING);
    fx.controller.toggle();
    CHECK_FALSE(fx.backend->is_bypass_active()); // no enable happened
    CHECK_FALSE(fx.controller.pending_enable());

    seed_print_state(PrintJobState::PAUSED);
    fx.controller.toggle();
    CHECK_FALSE(fx.backend->is_bypass_active());
}

TEST_CASE("bypass toggle: refuses during a host-side pre-print block", "[ams][bypass-home]") {
    // print_stats reads standby for the whole of a host-side block, so the wire
    // cannot distinguish this from idle — the tile was tappable while the
    // pre-start G-code homed and probed, and the handler agreed to drive
    // filament through a moving toolhead.
    BypassToggleFixture fx;
    REQUIRE_FALSE(fx.backend->is_bypass_active());

    seed_print_state(PrintJobState::STANDBY);
    seed_preprint_phase(helix::PrintStartPhase::BED_MESH);

    fx.controller.toggle();
    CHECK_FALSE(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());

    // Abandoning the block hands the control back — a latched refusal would be
    // worse than the bug. Unload first so this takes the DIRECT enable path, the
    // same setup the standby case below uses; the mock boots with slot 0 loaded
    // and would otherwise go down the unload-first chain.
    seed_preprint_phase(helix::PrintStartPhase::IDLE);
    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    fx.controller.toggle();
    CHECK(fx.backend->is_bypass_active());
}

TEST_CASE("bypass toggle: standby allows enable/disable", "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    // The mock boots with slot 0 loaded (demo appearance). Unload it first so
    // this case exercises the DIRECT enable/disable path — the unload-first
    // chain is covered by its own tests below.
    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    fx.controller.toggle();
    CHECK(fx.backend->is_bypass_active());

    fx.controller.toggle();
    CHECK_FALSE(fx.backend->is_bypass_active());
}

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

TEST_CASE("bypass toggle chain: a stuck unload holds taps only for a while", "[ams][bypass-home]") {
    BypassToggleFixtureOf<StuckUnloadBackend> fx;
    seed_print_state(PrintJobState::STANDBY);

    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());
    REQUIRE(fx.backend->unload_calls == 1);

    fx.controller.toggle();
    CHECK(fx.backend->unload_calls == 1);

    fx.process_lvgl(BypassToggleController::kPendingChainMs + 100);
    fx.controller.toggle();
    CHECK(fx.backend->unload_calls == 2);
}

TEST_CASE("bypass toggle chain: a slow unload still running is not given up",
          "[ams][bypass-home]") {
    BypassToggleFixtureOf<StuckUnloadBackend> fx;
    seed_print_state(PrintJobState::STANDBY);
    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());
    fx.backend->busy = true;

    fx.process_lvgl(BypassToggleController::kPendingChainMs + 100);
    fx.controller.toggle();
    CHECK(fx.backend->unload_calls == 1);
    CHECK(fx.controller.pending_enable());
    fx.backend->busy = false;
}

TEST_CASE("bypass toggle chain: a stuck chain nobody taps never enables on a later unload",
          "[ams][bypass-home]") {
    BypassToggleFixtureOf<StuckUnloadBackend> fx;
    seed_print_state(PrintJobState::STANDBY);
    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());

    fx.process_lvgl(BypassToggleController::kPendingChainMs + 100);
    CHECK_FALSE(fx.controller.pending_enable());

    // Some other unload clears the lane later: nobody asked for bypass now.
    REQUIRE(fx.backend->ChainingMockBackend::unload_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    deliver_sensor_frame();
    CHECK_FALSE(fx.backend->is_bypass_active());
}

TEST_CASE("bypass toggle chain: unload completes -> enable fires", "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    // Load a slot first so the toggle takes the unload-first path. The load
    // settles on the mock's operation thread — join it, then the system info
    // snapshot inside toggle() sees filament actually loaded.
    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    fx.controller.toggle();
    CHECK(fx.controller.pending_enable());
    CHECK_FALSE(fx.backend->is_bypass_active());

    // No hand-driven chain step: the unload settles on the operation thread and
    // the backend events it emitted carry the chain the rest of the way.
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    CHECK(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());
}

TEST_CASE("bypass toggle chain: waits for the head sensor after the unload's ack",
          "[ams][bypass-home][bypass_guard]") {
    BypassToggleFixtureOf<HeadSensorMockBackend> fx;
    seed_print_state(PrintJobState::STANDBY);
    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    // The unload is acked and the lane reads empty, but the head switch has
    // not reported yet.
    fx.backend->head_reads_loaded = true;
    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());
    fx.backend->wait_for_operation_thread();
    settle_backend_events();
    REQUIRE_FALSE(fx.backend->get_system_info().filament_loaded);
    CHECK(fx.controller.pending_enable());
    CHECK(fx.backend->enable_calls == 0);

    fx.backend->head_reads_loaded = false;
    deliver_sensor_frame();

    CHECK(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());
    CHECK(fx.backend->enable_calls == 1);
    CHECK(fx.backend->enable_refusals == 0);
}

TEST_CASE("bypass toggle chain: a head that reads loaded with no lane loaded unloads first",
          "[ams][bypass-home][bypass_guard]") {
    BypassToggleFixtureOf<HeadSensorMockBackend> fx;
    seed_print_state(PrintJobState::STANDBY);
    // The mock starts with its first lane loaded; empty every lane first.
    REQUIRE(fx.backend->unload_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();
    REQUIRE_FALSE(fx.backend->get_system_info().filament_loaded);
    fx.backend->head_reads_loaded = true;

    fx.controller.toggle();

    // Never the enable the backend would refuse.
    CHECK(fx.backend->enable_calls == 0);
}

TEST_CASE("bypass toggle chain: an unload publishing no action edge still enables bypass",
          "[ams][bypass-home][1512]") {
    // The production sequence: no status sync lands while the unload is in
    // flight, so the next one re-reads a backend that is already idle again and
    // publishes ams_action IDLE -> IDLE, which notifies nobody. A chain hung off
    // an UNLOADING -> IDLE edge waits for an edge nothing ever emits.
    //
    // Built by detaching event delivery rather than by racing the operation
    // thread: with AmsState unsubscribed, the whole unload provably happens
    // between two syncs instead of probably happening between them.
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    ActionRecorder actions(AmsState::instance().get_ams_action_subject());

    // Long enough that the drain below lands while the unload is still running,
    // so the observer's subscribe-time notification cannot settle the chain on
    // its own and the wake feed is the only thing left that can.
    fx.backend->set_operation_delay(80);
    fx.backend->set_event_callback(nullptr);

    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());

    settle_backend_events();
    REQUIRE(fx.controller.pending_enable()); // still unloading — nothing to settle

    fx.backend->wait_for_operation_thread(); // the unload lands, unobserved

    // One status sync over a backend that finished while nobody was looking.
    // This is what AmsState::on_backend_event() does: sync, then bump the
    // revision. The sync publishes nothing — the action it reads is the action
    // already on the subject — so the revision bump is the whole signal.
    AmsState::instance().sync_from_backend();
    lv_subject_t* revision = AmsState::instance().get_ams_data_revision_subject();
    lv_subject_set_int(revision, lv_subject_get_int(revision) + 1);
    settle_backend_events();

    // The precondition this case exists for. Without it the test degrades into
    // the happy path above the moment the mock's timing shifts.
    CHECK_FALSE(actions.saw(AmsAction::UNLOADING));
    CHECK(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());
}

TEST_CASE("bypass toggle chain: enables whether or not a sync lands mid-unload",
          "[ams][bypass-home][1512]") {
    // The same request at two sampling rates. At delay 0 the unload is over
    // before the first drain; a slower one is still running when that drain
    // syncs, which is the only case an edge-chained controller could settle.
    // Both must reach bypass.
    const int delay_ms = GENERATE(0, 60);

    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    fx.backend->set_operation_delay(delay_ms);
    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());

    // Sample first, join second — at delay 0 this drain lands after the unload,
    // at delay 60 while it is still in flight.
    settle_backend_events();
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    CHECK(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());
}

TEST_CASE("bypass toggle chain: unload ERROR disarms (regression)", "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());
    // Join without draining: the chain is still armed, and the backend can be
    // put into ERROR before any sync gets to settle it.
    fx.backend->wait_for_operation_thread();
    fx.backend->simulate_error(AmsResult::FILAMENT_JAM);

    settle_backend_events();
    CHECK_FALSE(fx.controller.pending_enable());
    CHECK_FALSE(fx.backend->is_bypass_active());
}

TEST_CASE("bypass toggle chain: controller self-observes ams_data_revision", "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    // Lane loaded so toggle() takes the unload-first path (arms the chain and
    // the controller's own revision observer).
    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    // The unload has to still be running when the bump below lands, or the
    // controller settles on it and the "not yet" assertion becomes a coin toss
    // decided by the operation thread — the same timing dependence this whole
    // change is about. A delay makes it a fact of the test.
    fx.backend->set_operation_delay(80);

    fx.controller.toggle();
    REQUIRE(fx.controller.pending_enable());
    CHECK_FALSE(fx.backend->is_bypass_active());

    // A revision bump while the lane is still loaded is not a settle: the
    // controller re-reads the backend and finds the unload it asked for
    // outstanding. Bumped by hand here, the way a mid-unload sync would.
    lv_subject_t* revision = AmsState::instance().get_ams_data_revision_subject();
    lv_subject_set_int(revision, lv_subject_get_int(revision) + 1);
    settle_backend_events();
    CHECK(fx.controller.pending_enable());
    CHECK_FALSE(fx.backend->is_bypass_active());

    // Nobody hand-drives the chain step: the unload lands, the backend events
    // it emitted bump the revision, and the controller's own observer settles.
    fx.backend->wait_for_operation_thread();
    settle_backend_events();
    CHECK(fx.backend->is_bypass_active());
    CHECK_FALSE(fx.controller.pending_enable());

    // Settled exactly once: the observer came off the subject, and a replayed
    // bump neither re-enables nor re-arms anything.
    lv_subject_set_int(revision, lv_subject_get_int(revision) + 1);
    settle_backend_events();
    CHECK_FALSE(fx.controller.poll_pending_engage());
    CHECK(fx.backend->is_bypass_active());
}

TEST_CASE("bypass toggle chain: a poll with nothing armed is inert", "[ams][bypass-home]") {
    // Every backend event reaches every armed controller, so the ones with no
    // chain of their own must not read the enable out of somebody else's unload.
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);
    CHECK_FALSE(fx.controller.poll_pending_engage());
    CHECK_FALSE(fx.backend->is_bypass_active());

    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    settle_backend_events();
    CHECK_FALSE(fx.controller.poll_pending_engage());
    CHECK_FALSE(fx.backend->is_bypass_active());
}

// --- Tile render/gate (needs LVGL + XML registration) ---

TEST_CASE("bypass widget: gated on ams_supports_bypass", "[ams][bypass-home]") {
    LVGLUITestFixture fx; // registers XML components incl. panel_widget_bypass

    const auto* def = helix::find_widget_def("bypass");
    REQUIRE(def != nullptr);
    CHECK(def->hardware_gate_subject != nullptr);
    CHECK(std::string_view(def->hardware_gate_subject) == "ams_supports_bypass");
    // Default span one cell (2x2 tracks), resizable out to the whole grid on
    // both axes, per the registry row - spans are in grid tracks, half a cell
    // (prestonbrown/helixscreen#1559).
    CHECK(def->colspan == 2);
    CHECK(def->rowspan == 2);
    CHECK(def->max_colspan == helix::GridLayout::kMaxTracks);
    CHECK(def->max_rowspan == helix::GridLayout::kMaxTracks);
    // opt-in tile, like the ams row
    CHECK_FALSE(def->default_enabled);
}

// ============================================================================
// ensure_engaged_then(): the continuation a bypass Load hangs off
// ============================================================================
//
// A Load offered on the bypass spool has to reach the toolhead through the
// bypass path, so it must not dispatch until bypass is actually engaged. These
// pin the one rule that makes that safe: the continuation runs on a successful
// engage and on nothing else.

TEST_CASE("ensure_engaged_then: already engaged runs the continuation inline",
          "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();
    fx.controller.toggle();
    REQUIRE(fx.backend->is_bypass_active());

    int ran = 0;
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    CHECK(ran == 1);
    CHECK(fx.backend->is_bypass_active());
}

TEST_CASE("ensure_engaged_then: a direct enable runs the continuation", "[ams][bypass-home]") {
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    // Nothing loaded, so the engage takes the direct path with no chain.
    REQUIRE(fx.backend->unload_active_filament().result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();
    REQUIRE_FALSE(fx.backend->is_bypass_active());

    int ran = 0;
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    CHECK(fx.backend->is_bypass_active());
    CHECK(ran == 1);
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

TEST_CASE("ensure_engaged_then: cancel_pending drops the continuation", "[ams][bypass-home]") {
    // The owning panel going away mid-chain: the enable still lands, but nobody
    // is left to dispatch the Load into.
    BypassToggleFixture fx;
    seed_print_state(PrintJobState::STANDBY);

    REQUIRE(fx.backend->load_filament(0).result == AmsResult::SUCCESS);
    fx.backend->wait_for_operation_thread();
    UpdateQueue::instance().drain();

    int ran = 0;
    fx.controller.ensure_engaged_then([&ran]() { ++ran; });
    REQUIRE(fx.controller.pending_enable());

    fx.controller.cancel_pending();
    fx.backend->wait_for_operation_thread();
    settle_backend_events();

    CHECK_FALSE(fx.controller.poll_pending_engage());
    CHECK_FALSE(fx.backend->is_bypass_active());
    CHECK(ran == 0);

    // And it stays dropped: a later engage is a different request.
    fx.controller.toggle();
    CHECK(fx.backend->is_bypass_active());
    CHECK(ran == 0);
}

TEST_CASE("bypass_toggle_offered: the two static reasons a toggle is pointless",
          "[ams][bypass-home]") {
    // Every surface that draws a bypass control asks this before drawing it, and
    // BypassToggleController refuses on the same answer — so a control offered
    // here is one the controller will actually act on.
    CHECK(helix::bypass_toggle_offered(/*available=*/true, /*has_hardware_sensor=*/false));
    // A hardware sensor owns the bypass; the firmware ignores the command.
    CHECK_FALSE(helix::bypass_toggle_offered(true, /*has_hardware_sensor=*/true));
    // No bypass on this machine at all.
    CHECK_FALSE(helix::bypass_toggle_offered(/*available=*/false, false));
    CHECK_FALSE(helix::bypass_toggle_offered(false, true));
}
