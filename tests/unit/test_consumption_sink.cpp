// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_wire.h"
#include "../test_helpers/ams_backend_qidi_fixtures.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_printer.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "consumption_sink.h"
#include "core/update_queue.h"
#include "filament_consumption_tracker.h"
#include "filament_consumption_tracker_test_access.h"
#include "lane_source_store.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsSlotSink;
using helix::FilamentConsumptionTracker;
using helix::FilamentConsumptionTrackerTestAccess;

namespace {

/// A trackable slot: PLA, @p remaining_g of 1000 g, not linked to any spool.
void seed_slot(helix::AmsBackendMock& mock, int slot, float remaining_g) {
    helix::SlotInfo info = mock.get_slot_info(slot);
    info.material = "PLA";
    info.remaining_weight_g = remaining_g;
    info.total_weight_g = 1000.0f;
    info.spoolman_id = 0;
    helix::test::apply_edit(mock, slot, info);
}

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
        // PrinterState's print_state_enum subject, that subject must exist
        // before init_subjects runs, otherwise observe<int> attaches to an
        // uninitialized lv_subject_t. (Crashes on macOS where every test
        // shares one process; on Linux nightly the parallel shards happen to
        // have a prior test that already initialized PrinterState.)
        printer.init_subjects(false);
        ams.init_subjects(false);

        auto m = std::make_unique<helix::AmsBackendMock>(4);
        mock = m.get();
        backend_idx = ams.add_backend(std::move(m));

        seed_slot(*mock, 0, 500.0f);
    }

    ~AmsSlotSinkFixture() override {
        auto& ams = helix::AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
    }
};

} // namespace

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

// Tracker sink registry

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
    seed_slot(*mock, 0, 500.0f);

    // Start tracker and drive the printer into PRINTING so print_in_progress_
    // is true when we register a new sink below.
    tracker.start();
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    helix::ui::UpdateQueue::instance().drain();

    // Register a fresh sink mid-print. Tracker should snapshot it immediately.
    seed_slot(*mock, 1, 800.0f);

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

    // An unregistered sink is gone: later filament moves nothing.
    tracker.unregister_sink(handle);
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 2000);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(mock->get_slot_info(1).remaining_weight_g == after.remaining_weight_g);

    // Clean up.
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::COMPLETE));
    helix::ui::UpdateQueue::instance().drain();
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
            seed_slot(*mock, slot, 500.0f);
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
        seed_slot(*backend, 0, 500.0f);
    }

    // The backend logs its stop into `log`, which dies before the base fixture's teardown.
    ~SlotPersistFixture() override {
        helix::AmsState::instance().clear_backends();
    }
};
} // namespace

// A flush at the job's end writes only what the printer does not hold yet.
TEST_CASE_METHOD(SlotPersistFixture, "AmsSlotSink: a flush writes only what is not persisted yet",
                 "[consumption_sink][ams]") {
    const std::vector<std::string> once{"flush slot 0 registered"};
    AmsSlotSink sink(0, 0);
    sink.set_persist_interval_ms_override(1000);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());
    sink.flush();
    CHECK(log.empty()); // nothing metered

    sink.apply_delta(1000.0f);
    sink.flush();
    CHECK(log == once);

    log.clear();
    sink.flush();
    CHECK(log.empty()); // the last flush persisted it

    lv_tick_inc(2000);
    sink.apply_delta(2000.0f);
    REQUIRE(log == once); // the tick persisted it
    sink.flush();
    CHECK(log == once);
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

// The Box stores no weight, so the lane's record holds it, and a status frame
// between persists lays that record back over the metered slot.
TEST_CASE_METHOD(AmsSlotSinkFixture, "AmsSlotSink: a QIDI Box spool counts down through repaints",
                 "[consumption_sink][ams][qidi_box]") {
    helix::test::RegisteredWired<helix::test::RecordingQidiBackend> qidi;
    helix::ams::FilamentSlotOverride record;
    record.material = "PLA";
    record.remaining_weight_g = 500.0f;
    record.total_weight_g = 1000.0f;
    helix::QidiBoxTestAccess::seed_override(*qidi, 0, record);
    const auto shown = [&] { return qidi->get_slot_info(0).remaining_weight_g; };
    const auto repaint = [&] {
        fire_vars(*qidi, nlohmann::json{{"slot0", 1}});
        REQUIRE(shown() == 500.0f);
    };
    repaint();

    AmsSlotSink sink(0, 0);
    sink.snapshot(0.0f);
    REQUIRE(sink.is_trackable());
    sink.apply_delta(1000.0f); // 2.98 g
    CHECK(shown() == Catch::Approx(497.02f).margin(0.02));
    repaint();
    sink.apply_delta(2000.0f);
    CHECK(shown() == Catch::Approx(494.04f).margin(0.02));
    repaint();
    sink.flush();
    CHECK(helix::QidiBoxTestAccess::get_override(*qidi, 0)->remaining_weight_g ==
          Catch::Approx(494.04f).margin(0.02));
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

using helix::ExternalSpoolSink;

namespace {

// Uses LVGLTestFixture because AmsState::init_subjects + lv_tick_get require
// LVGL initialization. Mirrors the existing tracker tests.
struct ExternalSpoolSinkFixture : LVGLTestFixture {
    /// The database the bypass record is written to.
    MockPrinter db;

    ExternalSpoolSinkFixture() {
        auto& ams = helix::AmsState::instance();
        ams.init_subjects(false);
        ams.set_moonraker_api(&db.api);

        helix::SlotInfo info;
        info.material = "PLA";
        info.remaining_weight_g = 1000.0f;
        info.total_weight_g = 1000.0f;
        helix::AmsStateTestAccess::seed_external_spool(info);
    }

    ~ExternalSpoolSinkFixture() override {
        helix::AmsState::instance().clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        helix::AmsState::instance().set_moonraker_api(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ExternalSpoolSinkFixture,
                 "ExternalSpoolSink: external write rebaselines instead of applying delta",
                 "[consumption_sink][external]") {
    ExternalSpoolSink sink;
    sink.snapshot(0.0f);
    sink.apply_delta(1000.0f); // ~3 g consumed → ~997 g remaining

    // Simulate an external writer replacing remaining_weight_g.
    auto current = helix::AmsState::instance().get_external_spool_info();
    REQUIRE(current.has_value());
    helix::SlotInfo edited = *current;
    edited.remaining_weight_g = 500.0f;
    helix::AmsStateTestAccess::seed_external_spool(edited);

    // Next tick detects the external write and rebaselines (no decrement).
    sink.apply_delta(1100.0f);
    auto snap_after_rebase = helix::AmsState::instance().get_external_spool_info();
    REQUIRE(snap_after_rebase->remaining_weight_g == 500.0f);

    // Subsequent extrusion decrements from 500g, not from the original baseline.
    sink.apply_delta(1200.0f); // only 100 mm past rebase
    auto after = helix::AmsState::instance().get_external_spool_info();
    REQUIRE(after->remaining_weight_g < 500.0f);
    REQUIRE(after->remaining_weight_g > 499.0f);
}

TEST_CASE_METHOD(ExternalSpoolSinkFixture,
                 "ExternalSpoolSink: flush writes the meter's count, not the resolved view",
                 "[consumption_sink][external][1632]") {
    ExternalSpoolSink sink;
    sink.snapshot(0.0f);
    sink.apply_delta(1000.0f); // ~3 g consumed, filed as Metered
    const float counted = helix::AmsState::instance().get_external_spool_info()->remaining_weight_g;
    REQUIRE(counted < 1000.0f);
    // The record still holds the weight it was read with.
    REQUIRE(helix::AmsState::instance().raw_external_spool_info()->remaining_weight_g == 1000.0f);

    // A resolved weight that disagrees with the meter (another reading filed
    // on the lane). Flushing must write what this sink counted.
    helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
    metered.remaining_weight_g = 500.0f;
    helix::ams::ingest(helix::ams::kBypassLaneId, metered);

    sink.flush();

    const auto written = db.client.mock_db_get("lane_data", "lane1");
    REQUIRE(written.is_object());
    CHECK(written["remaining_weight_g"].get<float>() == Catch::Approx(counted));
    CHECK(helix::AmsState::instance().raw_external_spool_info()->remaining_weight_g ==
          Catch::Approx(counted));
}

// A printer switch disconnects the client, and the external spool's sink lives
// on past it: grams metered since its last throttled persist go to this
// printer's bypass record before the disconnect, or nowhere.
TEST_CASE_METHOD(ExternalSpoolSinkFixture,
                 "teardown persists the external spool's metered weight before the disconnect",
                 "[consumption_sink][external][teardown]") {
    auto& printer = get_printer_state();
    auto& tracker = helix::FilamentConsumptionTracker::instance();
    printer.init_subjects(false);
    tracker.start();
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 0);
    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::PRINTING));
    helix::ui::UpdateQueue::instance().drain();
    // Inside the persist interval: the meter counts without persisting.
    lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), 1000);
    helix::ui::UpdateQueue::instance().drain();
    const float counted = helix::AmsState::instance().get_external_spool_info()->remaining_weight_g;
    REQUIRE(counted < 1000.0f);
    REQUIRE(helix::AmsState::instance().raw_external_spool_info()->remaining_weight_g == 1000.0f);

    helix::AmsState::instance().before_disconnect();

    const auto written = db.client.mock_db_get("lane_data", "lane1");
    REQUIRE(written.is_object());
    CHECK(written["remaining_weight_g"].get<float>() == Catch::Approx(counted));

    lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                       static_cast<int>(helix::PrintJobState::STANDBY));
    helix::ui::UpdateQueue::instance().drain();
    tracker.stop();
}

using Catch::Approx;
using namespace helix;

namespace {

/// An external spool feeding a standby printer, with the tracker's bypass record kept in a
/// mock database. The tracker is a process singleton, so teardown stops and detaches it.
struct TrackerFx {
    LVGLTestFixture fx;
    AmsState& ams = AmsState::instance();
    PrinterState& printer = get_printer_state();
    MockPrinter db;
    FilamentConsumptionTracker& tracker = FilamentConsumptionTracker::instance();

    TrackerFx() {
        ams.set_moonraker_api(&db.api);
        ams.init_subjects(false);
        printer.init_subjects(false);
    }
    ~TrackerFx() {
        tracker.stop();
        ams.clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        ams.set_moonraker_api(nullptr);
    }

    void seed_spool(const char* material, float remaining) {
        SlotInfo info;
        info.material = material;
        info.remaining_weight_g = remaining;
        info.total_weight_g = 1000.0f;
        helix::AmsStateTestAccess::seed_external_spool(info);
    }
    void set_state(PrintJobState s) {
        lv_subject_set_int(printer.print_state().get_print_state_enum_subject(),
                           static_cast<int>(s));
        helix::ui::UpdateQueue::instance().drain();
    }
    void use(int mm) {
        lv_subject_set_int(printer.print_state().get_print_filament_used_subject(), mm);
        helix::ui::UpdateQueue::instance().drain();
    }
    float remaining() {
        return ams.get_external_spool_info()->remaining_weight_g;
    }
    float persisted() {
        const auto doc = db.client.mock_db_get("lane_data", "lane1");
        REQUIRE(doc.is_object());
        return doc["remaining_weight_g"].get<float>();
    }
};

} // namespace

// 1000 mm of 1.75mm PLA at 1.24 g/cm^3 is about 2.982 g.
TEST_CASE("tracker follows a print from start to finish", "[filament][tracker]") {
    {
        TrackerFx t;
        t.seed_spool("PLA", 1000.0f);
        t.set_state(PrintJobState::STANDBY);
        t.tracker.start();
        t.use(0);
        REQUIRE_FALSE(t.tracker.is_active());
        t.set_state(PrintJobState::PRINTING);
        REQUIRE(t.tracker.is_active());

        t.use(1000);
        CHECK(t.remaining() == Approx(997.018f).margin(0.05));

        // An outside write (a user edit) replaces the weight. The next tick re-snapshots and
        // the one after counts only its own 100 mm, not 1200 mm (which gives about 496 g).
        SlotInfo edited = *t.ams.get_external_spool_info();
        edited.remaining_weight_g = 500.0f;
        helix::AmsStateTestAccess::seed_external_spool(edited);
        t.use(1100);
        t.use(1200);
        CHECK(t.remaining() == Approx(499.7f).margin(0.1));

        t.set_state(PrintJobState::COMPLETE);
        CHECK(t.persisted() == Approx(499.7f).margin(0.1));
        CHECK_FALSE(t.tracker.is_active());
    }

    // Using more than the spool holds clamps at zero.
    TrackerFx t;
    t.seed_spool("PLA", 5.0f);
    t.tracker.start();
    t.use(0);
    t.set_state(PrintJobState::PRINTING);
    t.use(10000);
    CHECK(t.remaining() == 0.0f);
}

TEST_CASE("tracker throttles disk persist during print", "[filament][tracker]") {
    TrackerFx t;
    t.seed_spool("PLA", 1000.0f);
    // start() installs the ExternalSpoolSink on its first call in the process, so the
    // override comes after it, or it silently misses and the 60 s interval applies.
    t.tracker.start();
    REQUIRE(FilamentConsumptionTrackerTestAccess::set_persist_interval(t.tracker, 1));
    t.use(0);
    t.set_state(PrintJobState::PRINTING);
    REQUIRE(t.tracker.is_active());

    lv_tick_inc(2);
    t.use(10000);
    CHECK(t.persisted() == Approx(970.18f).margin(0.1));

    // The sink is a process-lifetime singleton: put the production interval back.
    (void)FilamentConsumptionTrackerTestAccess::set_persist_interval(t.tracker, 0);
}
