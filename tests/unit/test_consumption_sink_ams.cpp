// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_wire.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "consumption_sink.h"
#include "core/update_queue.h"
#include "filament_consumption_tracker.h"
#include "filament_consumption_tracker_test_access.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsSlotSink;
using helix::FilamentConsumptionTracker;
using helix::FilamentConsumptionTrackerTestAccess;

namespace {

// Sets up an AmsState singleton with a single AmsBackendMock (4 slots) so the
// sink can read/write real SlotInfo via the backend's public edit and weight paths.
struct AmsSlotSinkFixture : LVGLTestFixture {
    int backend_idx = 0;
    helix::AmsBackendMock* mock = nullptr;

    AmsSlotSinkFixture() {
        auto& ams = helix::AmsState::instance();
        auto& printer = get_printer_state();
        ams.clear_backends();
        ams.deinit_subjects();
        // AmsState::init_subjects installs an observer on the global
        // PrinterState's print_state_enum subject — that subject must exist
        // before init_subjects runs, otherwise observe<int> attaches to an
        // uninitialized lv_subject_t. (Crashes on macOS where every test
        // shares one process; on Linux nightly the parallel shards happen to
        // have a prior test that already initialized PrinterState.)
        printer.init_subjects(false);
        ams.init_subjects(false);

        auto m = std::make_unique<helix::AmsBackendMock>(4);
        mock = m.get();
        backend_idx = ams.add_backend(std::move(m));

        // Seed slot 0 with a known, trackable configuration.
        helix::SlotInfo info = mock->get_slot_info(0);
        info.material = "PLA";
        info.remaining_weight_g = 500.0f;
        info.total_weight_g = 1000.0f;
        info.spoolman_id = 0;
        helix::test::apply_edit(*mock, 0, info);
    }

    ~AmsSlotSinkFixture() override {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(AmsSlotSinkFixture,
                 "AmsSlotSink: snapshot when weight known and no spoolman link is trackable",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: skipped when remaining_weight_g is unknown",
                 "[consumption_sink][ams]") {
    helix::SlotInfo info = mock->get_slot_info(0);
    info.remaining_weight_g = -1.0f;
    helix::test::apply_edit(*mock, 0, info);

    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE_FALSE(sink.is_trackable());
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: skipped when spoolman_id is set",
                 "[consumption_sink][ams]") {
    helix::SlotInfo info = mock->get_slot_info(0);
    info.spoolman_id = 42;
    helix::test::apply_edit(*mock, 0, info);

    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE_FALSE(sink.is_trackable());
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: skipped when a registry spool is linked",
                 "[consumption_sink][ams][local_spool]") {
    helix::SlotInfo info = mock->get_slot_info(0);
    helix::set_spool_link(info, helix::LinkedSpool::local(7));
    helix::test::apply_edit(*mock, 0, info);
    REQUIRE(mock->get_slot_info(0).local_spool_id == 7);

    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE_FALSE(sink.is_trackable());
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: skipped when material density unresolvable",
                 "[consumption_sink][ams]") {
    helix::SlotInfo info = mock->get_slot_info(0);
    info.material = "UnknownNovelMaterial9000";
    helix::test::apply_edit(*mock, 0, info);

    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE_FALSE(sink.is_trackable());
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: skipped when backend declares native tracking",
                 "[consumption_sink][ams]") {
    mock->set_tracks_consumption_natively_for_testing(true);

    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE_FALSE(sink.is_trackable());
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: apply_delta decrements remaining_weight_g",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);

    // 1000mm of 1.75mm PLA at 1.24 g/cm^3 ≈ 2.98 g consumed.
    sink.apply_delta(1000.0f);
    helix::SlotInfo after = mock->get_slot_info(0);
    REQUIRE(after.remaining_weight_g < 500.0f);
    REQUIRE(after.remaining_weight_g > 496.0f);
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "consumption sinks meter at the printer's filament diameter",
                 "[consumption_sink][filament_diameter]") {
    helix::PrinterDiscovery hw;
    hw.parse_extruder_dimensions(nlohmann::json{{"extruder", {{"filament_diameter", 2.85}}}});
    get_printer_state().set_hardware(hw);

    // 1000mm of 2.85mm PLA at 1.24 g/cm^3 is 6.379 cm^3, 7.91 g.
    SECTION("AMS slot") {
        AmsSlotSink sink(backend_idx, 0);
        sink.snapshot(0.0f);
        sink.apply_delta(1000.0f);
        CHECK(mock->get_slot_info(0).remaining_weight_g ==
              Catch::Approx(500.0f - 7.91f).epsilon(1e-3));
    }
    SECTION("external spool") {
        helix::SlotInfo info;
        info.material = "PLA";
        info.remaining_weight_g = 500.0f;
        info.total_weight_g = 1000.0f;
        helix::AmsStateTestAccess::seed_external_spool(info);

        helix::ExternalSpoolSink sink;
        sink.snapshot(0.0f);
        sink.apply_delta(1000.0f);
        auto after = helix::AmsState::instance().get_external_spool_info();
        REQUIRE(after.has_value());
        CHECK(after->remaining_weight_g == Catch::Approx(500.0f - 7.91f).epsilon(1e-3));
        helix::AmsState::instance().clear_external_spool_info();
    }
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: apply_delta clamps remaining at zero",
                 "[consumption_sink][ams]") {
    helix::SlotInfo seed = mock->get_slot_info(0);
    seed.remaining_weight_g = 5.0f;
    helix::test::apply_edit(*mock, 0, seed);

    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());

    // Consume way more than 5 g worth of filament.
    sink.apply_delta(10000.0f);
    helix::SlotInfo after = mock->get_slot_info(0);
    REQUIRE(after.remaining_weight_g == 0.0f);
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: other slots untouched by neighbor's apply_delta",
                 "[consumption_sink][ams]") {
    // Seed slot 1 with a known weight so we can confirm it stays.
    helix::SlotInfo info1 = mock->get_slot_info(1);
    info1.material = "PLA";
    info1.remaining_weight_g = 750.0f;
    info1.total_weight_g = 1000.0f;
    info1.spoolman_id = 0;
    helix::test::apply_edit(*mock, 1, info1);

    AmsSlotSink sink0(backend_idx, 0);
    sink0.snapshot(0.0f);
    sink0.apply_delta(1000.0f);

    REQUIRE(mock->get_slot_info(1).remaining_weight_g == 750.0f);
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: external write mid-tick rebaselines",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    sink.apply_delta(1000.0f); // ~2.98 g -> ~497 g remaining

    // Simulate a user or Spoolman writing a new authoritative value.
    helix::SlotInfo info = mock->get_slot_info(0);
    info.remaining_weight_g = 300.0f;
    helix::test::apply_edit(*mock, 0, info);

    // Next tick should detect the mismatch and rebaseline (no decrement).
    sink.apply_delta(1100.0f);
    REQUIRE(mock->get_slot_info(0).remaining_weight_g == 300.0f);

    // Further extrusion decrements from 300 g.
    sink.apply_delta(2100.0f); // 1000 mm past rebase
    helix::SlotInfo after = mock->get_slot_info(0);
    REQUIRE(after.remaining_weight_g < 300.0f);
    REQUIRE(after.remaining_weight_g > 296.0f);
}

TEST_CASE_METHOD(AmsSlotSinkFixture,
                 "AmsSlotSink: apply_delta gates mid-stream when spoolman_id appears",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());

    // User links the slot to Spoolman mid-print.
    helix::SlotInfo info = mock->get_slot_info(0);
    info.spoolman_id = 100;
    helix::test::apply_edit(*mock, 0, info);

    float before = mock->get_slot_info(0).remaining_weight_g;
    sink.apply_delta(1000.0f);
    REQUIRE_FALSE(sink.is_trackable());
    REQUIRE(mock->get_slot_info(0).remaining_weight_g == before);
}

TEST_CASE_METHOD(AmsSlotSinkFixture,
                 "AmsSlotSink: apply_delta gates mid-stream when a registry spool is linked",
                 "[consumption_sink][ams][local_spool]") {
    AmsSlotSink sink(backend_idx, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());

    helix::SlotInfo info = mock->get_slot_info(0);
    helix::set_spool_link(info, helix::LinkedSpool::local(7));
    helix::test::apply_edit(*mock, 0, info);
    REQUIRE(mock->get_slot_info(0).local_spool_id == 7);

    float before = mock->get_slot_info(0).remaining_weight_g;
    sink.apply_delta(1000.0f);
    REQUIRE_FALSE(sink.is_trackable());
    REQUIRE(mock->get_slot_info(0).remaining_weight_g == before);
}

// Tracker sink registry

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentConsumptionTracker: register_sink returns a usable handle",
                 "[consumption_sink][ams][tracker_registry]") {
    auto& ams = helix::AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(false);

    auto& tracker = FilamentConsumptionTracker::instance();
    auto sink = std::make_unique<helix::AmsSlotSink>(0, 0);
    helix::AmsSlotSink* raw = sink.get();
    auto handle = tracker.register_sink(std::move(sink));
    REQUIRE(handle == raw);
    tracker.unregister_sink(handle);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "AmsState: add_backend registers one slot sink per slot; clear unregisters",
                 "[consumption_sink][ams][tracker_registry]") {
    auto& ams = helix::AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(false);

    constexpr int kSlots = 4;
    auto m = std::make_unique<helix::AmsBackendMock>(kSlots);
    int idx = ams.add_backend(std::move(m));
    REQUIRE(idx == 0);

    // After add_backend, kSlots sinks should have been registered.
    REQUIRE(FilamentConsumptionTrackerTestAccess::sink_count() >= static_cast<std::size_t>(kSlots));

    ams.clear_backends();
    // After clear_backends, slot sinks should be gone (but an external sink may
    // still be present if start() ran — we only check no leftover AMS sinks).
    REQUIRE(FilamentConsumptionTrackerTestAccess::ams_sink_count() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "AmsState: slots a backend reports after add get sinks",
                 "[consumption_sink][ams][tracker_registry]") {
    auto& ams = helix::AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(false);

    // AFC reports its lanes in the first status frame, after the backend is added.
    auto owned = std::make_unique<helix::test::WiredBackend<helix::AmsBackendAfc>>();
    auto* afc = owned.get();
    REQUIRE(ams.add_backend(std::move(owned)) == 0);
    REQUIRE(FilamentConsumptionTrackerTestAccess::ams_sink_count() == 0);

    helix::test::bring_up_afc(*afc, helix::test::afc_rig("multi"));
    const int grown = afc->get_system_info().total_slots;
    REQUIRE(grown == 6);
    ams.sync_from_backend();
    CHECK(FilamentConsumptionTrackerTestAccess::ams_sink_count() ==
          static_cast<std::size_t>(grown));

    // A second sync with no new slots registers nothing more.
    ams.sync_from_backend();
    CHECK(FilamentConsumptionTrackerTestAccess::ams_sink_count() ==
          static_cast<std::size_t>(grown));

    ams.clear_backends();
    REQUIRE(FilamentConsumptionTrackerTestAccess::ams_sink_count() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Tracker: mid-print register_sink auto-snapshots and tracks deltas",
                 "[consumption_sink][ams][registration]") {
    auto& ams = helix::AmsState::instance();
    auto& printer = get_printer_state();
    auto& tracker = FilamentConsumptionTracker::instance();

    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(false);
    printer.init_subjects(false);
    ams.clear_external_spool_info();

    // Backend gets added pre-start so its per-slot sinks are registered while
    // no print is in progress. Seed slot 0 with a trackable configuration.
    auto m = std::make_unique<helix::AmsBackendMock>(4);
    helix::AmsBackendMock* mock = m.get();
    int backend_idx = ams.add_backend(std::move(m));
    helix::SlotInfo seed = mock->get_slot_info(0);
    seed.material = "PLA";
    seed.remaining_weight_g = 500.0f;
    seed.total_weight_g = 1000.0f;
    seed.spoolman_id = 0;
    helix::test::apply_edit(*mock, 0, seed);

    // Start tracker and drive the printer into PRINTING so print_in_progress_
    // is true when we register a new sink below.
    tracker.start();
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    helix::ui::UpdateQueue::instance().drain();

    // Register a fresh sink mid-print. Tracker should snapshot it immediately.
    helix::SlotInfo seed1 = mock->get_slot_info(1);
    seed1.material = "PLA";
    seed1.remaining_weight_g = 800.0f;
    seed1.total_weight_g = 1000.0f;
    seed1.spoolman_id = 0;
    helix::test::apply_edit(*mock, 1, seed1);

    auto late_sink = std::make_unique<helix::AmsSlotSink>(backend_idx, 1);
    helix::AmsSlotSink* raw = late_sink.get();
    auto handle = tracker.register_sink(std::move(late_sink));
    REQUIRE(handle == raw);
    REQUIRE(raw->is_trackable());

    // Post-Phase-5: the aggregate filament_used path only decrements the slot
    // whose index matches the backend's get_current_slot(). Point the mock at
    // slot 1 before pushing the delta so the late-registered sink receives it.
    mock->start();
    REQUIRE(mock->select_slot(1).success());
    REQUIRE(mock->get_current_slot() == 1);

    // Push a filament_used delta and verify the late sink's slot decremented.
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 1000);
    helix::ui::UpdateQueue::instance().drain();

    helix::SlotInfo after = mock->get_slot_info(1);
    // 1000mm PLA @ 1.75mm / 1.24 g/cm^3 ≈ 2.98 g.
    REQUIRE(after.remaining_weight_g < 800.0f);
    REQUIRE(after.remaining_weight_g > 796.0f);

    // Clean up.
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::COMPLETE));
    helix::ui::UpdateQueue::instance().drain();
    tracker.unregister_sink(handle);
    tracker.stop();
    ams.clear_backends();
    ams.clear_external_spool_info();
}

namespace {
// Records the order clear_backends() reaches each teardown step, and whether
// the backend was still registered when its sink's final flush persisted.
class TeardownOrderBackend : public helix::AmsBackendMock {
  public:
    TeardownOrderBackend(int slots, std::vector<std::string>& log)
        : helix::AmsBackendMock(slots), log_(log) {}
    void persist_slot_weight(int slot_index, float, float) override {
        const bool registered = helix::AmsState::instance().get_backend() == this;
        log_.push_back("flush slot " + std::to_string(slot_index) +
                       (registered ? " registered" : " unregistered"));
    }
    void stop() override {
        log_.push_back(helix::AmsState::instance().get_backend() == this ? "stop registered"
                                                                         : "stop unregistered");
        helix::AmsBackendMock::stop();
    }

  private:
    std::vector<std::string>& log_;
};
} // namespace

namespace {
// A TeardownOrderBackend with slots 0 and 1 trackable, the tracker printing,
// and slot 0 (the current slot) metered 1000 mm short of its last persist.
struct MeteredTeardownFixture : LVGLTestFixture {
    std::vector<std::string> log;
    TeardownOrderBackend* mock = nullptr;

    MeteredTeardownFixture() {
        auto& ams = helix::AmsState::instance();
        auto& printer = get_printer_state();
        ams.clear_backends();
        ams.deinit_subjects();
        printer.init_subjects(false);
        ams.init_subjects(false);
        ams.clear_backends();

        auto m = std::make_unique<TeardownOrderBackend>(4, log);
        mock = m.get();
        REQUIRE(ams.add_backend(std::move(m)) == 0);
        for (int slot : {0, 1}) {
            helix::SlotInfo seed = mock->get_slot_info(slot);
            seed.material = "PLA";
            seed.remaining_weight_g = 500.0f;
            seed.total_weight_g = 1000.0f;
            seed.spoolman_id = 0;
            helix::test::apply_edit(*mock, slot, seed);
        }
        mock->start();
        REQUIRE(mock->select_slot(0).success());

        FilamentConsumptionTracker::instance().start();
        lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
        lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::PRINTING));
        helix::ui::UpdateQueue::instance().drain();
        // Inside the persist interval: the meter moves the slot without persisting it.
        lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 1000);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(mock->get_slot_info(0).remaining_weight_g < 500.0f);
        REQUIRE(log.empty());
    }

    ~MeteredTeardownFixture() override {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        lv_subject_set_int(get_printer_state().print_state().get_print_state_enum_subject(),
                           static_cast<int>(helix::PrintJobState::STANDBY));
        helix::ui::UpdateQueue::instance().drain();
        FilamentConsumptionTracker::instance().stop();
        ams.deinit_subjects();
    }
};
} // namespace

TEST_CASE_METHOD(
    MeteredTeardownFixture,
    "clear_backends flushes slot sinks while the backend is registered and stops it after",
    "[consumption_sink][ams][tracker_registry]") {
    helix::AmsState::instance().clear_backends();

    CHECK(log == std::vector<std::string>{"flush slot 0 registered", "stop unregistered"});
    CHECK(helix::AmsState::instance().get_backend() == nullptr);
}

// Teardown runs before_disconnect() while the client still reaches the printer
// and clear_backends() after the disconnect, when a write is refused or, with
// the next printer's client up, lands on the wrong printer.
TEST_CASE_METHOD(MeteredTeardownFixture,
                 "teardown persists metered weight before the disconnect and nothing after",
                 "[consumption_sink][ams][tracker_registry][teardown]") {
    auto& ams = helix::AmsState::instance();

    ams.before_disconnect();
    // Slot 1 was trackable but never moved, so it owes the printer nothing.
    CHECK(log == std::vector<std::string>{"flush slot 0 registered"});
    CHECK(FilamentConsumptionTrackerTestAccess::ams_sink_count() == 0);

    log.clear();
    ams.clear_backends();
    CHECK(log == std::vector<std::string>{"stop unregistered"});
}

namespace {
// A backend that logs every weight persist, with slot 0 trackable at 500 g.
struct SlotPersistFixture : AmsSlotSinkFixture {
    std::vector<std::string> log;
    TeardownOrderBackend* backend = nullptr;

    SlotPersistFixture() {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        auto m = std::make_unique<TeardownOrderBackend>(4, log);
        backend = m.get();
        REQUIRE(ams.add_backend(std::move(m)) == 0);
        helix::SlotInfo seed = backend->get_slot_info(0);
        seed.material = "PLA";
        seed.remaining_weight_g = 500.0f;
        seed.total_weight_g = 1000.0f;
        seed.spoolman_id = 0;
        helix::test::apply_edit(*backend, 0, seed);
    }

    // The backend logs its stop into `log`, which dies before the base fixture's teardown.
    ~SlotPersistFixture() override {
        helix::AmsState::instance().clear_backends();
    }
};
} // namespace

TEST_CASE_METHOD(SlotPersistFixture, "AmsSlotSink: a flush with nothing metered writes nothing",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(0, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());
    sink.flush();
    CHECK(log.empty());

    sink.apply_delta(1000.0f);
    sink.flush();
    CHECK(log == std::vector<std::string>{"flush slot 0 registered"});

    // The flush persisted it; a second one has nothing left to say.
    log.clear();
    sink.flush();
    CHECK(log.empty());
}

// A tick that persisted its metered weight left the printer holding it: the
// flush at the job's end owes the printer nothing past that.
TEST_CASE_METHOD(SlotPersistFixture,
                 "AmsSlotSink: a flush after a tick persisted the weight writes nothing",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(0, 0);
    sink.set_persist_interval_ms_override(1);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());

    lv_tick_inc(2);
    sink.apply_delta(1000.0f);
    REQUIRE(log == std::vector<std::string>{"flush slot 0 registered"});

    sink.flush();
    CHECK(log == std::vector<std::string>{"flush slot 0 registered"});
}

// The weight an edit left in the slot is already the printer's own: once the
// meter rebaselines on it, a flush has nothing to write.
TEST_CASE_METHOD(SlotPersistFixture,
                 "AmsSlotSink: a flush after rebaselining on an external write writes nothing",
                 "[consumption_sink][ams]") {
    AmsSlotSink sink(0, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());

    helix::SlotInfo edit = backend->get_slot_info(0);
    edit.remaining_weight_g = 300.0f;
    helix::test::apply_edit(*backend, 0, edit);
    REQUIRE(backend->get_slot_info(0).remaining_weight_g == 300.0f);

    sink.apply_delta(700.0f);
    sink.flush();
    CHECK(log.empty());

    // The meter counts on from the edited weight.
    sink.apply_delta(1700.0f);
    const float remaining = backend->get_slot_info(0).remaining_weight_g;
    CHECK(remaining < 300.0f);
    CHECK(remaining > 296.0f);
}

// A slot mapped to an extruder Klipper does not report never receives a delta,
// so it silently stops tracking. The tracker names such mappings at print
// start instead (prestonbrown/helixscreen#1373).

TEST_CASE_METHOD(AmsSlotSinkFixture,
                 "tracker reports slot mappings past the printer's extruder count",
                 "[filament][tracker][ams_slot]") {
    auto& tracker = FilamentConsumptionTracker::instance();
    auto& printer = get_printer_state();

    SECTION("identity mapping on a single-extruder printer: three dead slots") {
        mock->set_identity_extruder_mapping_for_testing(true);
        printer.temperature_state().init_extruders({"extruder"});
        CHECK(FilamentConsumptionTrackerTestAccess::warn_unreported_extruder_mappings(tracker) ==
              3);
    }
    SECTION("every mapped extruder reported: nothing to say") {
        mock->set_identity_extruder_mapping_for_testing(true);
        printer.temperature_state().init_extruders(
            {"extruder", "extruder1", "extruder2", "extruder3"});
        CHECK(FilamentConsumptionTrackerTestAccess::warn_unreported_extruder_mappings(tracker) ==
              0);
    }
    SECTION("no mapping declared: nothing to say") {
        printer.temperature_state().init_extruders({"extruder"});
        CHECK(FilamentConsumptionTrackerTestAccess::warn_unreported_extruder_mappings(tracker) ==
              0);
    }
    SECTION("before extruder discovery the count is unknown, not zero") {
        mock->set_identity_extruder_mapping_for_testing(true);
        printer.temperature_state().init_extruders({});
        CHECK(FilamentConsumptionTrackerTestAccess::warn_unreported_extruder_mappings(tracker) ==
              0);
    }
}

TEST_CASE_METHOD(AmsSlotSinkFixture, "the PRINTING transition is what reports dead slot mappings",
                 "[filament][tracker][ams_slot]") {
    auto& tracker = FilamentConsumptionTracker::instance();
    auto& printer = get_printer_state();

    mock->set_identity_extruder_mapping_for_testing(true);
    printer.temperature_state().init_extruders({"extruder"});

    tracker.start();
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::STANDBY));
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(FilamentConsumptionTrackerTestAccess::unreported_mappings_at_start(tracker) == 0);

    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(FilamentConsumptionTrackerTestAccess::unreported_mappings_at_start(tracker) == 3);

    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::COMPLETE));
    helix::ui::UpdateQueue::instance().drain();
    tracker.stop();
}
