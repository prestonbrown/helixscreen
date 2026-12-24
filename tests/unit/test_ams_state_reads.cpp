// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/printer/ams_state_internal.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_harness.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/trait_probe_backend.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_indx.h"
#include "ams_backend_mock.h"
#include "ams_backend_openams.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_types.h"
#include "cfs_daemon_sync.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "indx_contract.h"
#include "lane_observation.h"
#include "lane_source_store.h"
#include "lane_sources.h"
#include "multiace_status.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "reactor_clock.h"
#include "ui/ui_widget_helpers.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// AmsState queries that FilamentSensorManager::update_from_status makes
// from the WebSocket thread while the main thread mutates AmsState.
//
// Plain builds rarely fail these; they exist to go red under ASAN/TSAN.

namespace {
constexpr int kCycles = 300;

struct OffMainFixture : LVGLTestFixture {
    OffMainFixture() {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.init_subjects(false);
    }
    ~OffMainFixture() override {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.set_action(AmsAction::IDLE);
    }
};
} // namespace

// Every query the WebSocket thread makes, hammered together while main runs
// the two mutations that race them: the action edge and a reconnect's
// clear_backends()/add_backend(). Snapmaker's status handler also stamps
// unload times from that thread, so the writer side is off-main here too.
TEST_CASE_METHOD(OffMainFixture, "AmsState off-main queries survive action and backend churn",
                 "[ams][threading]") {
    auto& ams = AmsState::instance();
    std::atomic<bool> stop{false};
    std::atomic<int> reads{0};

    std::thread ws([&] {
        while (!stop.load()) {
            (void)ams.is_filament_operation_active();
            (void)ams.primary_type();
            (void)ams.primary_traits();
            (void)ams.any_filament_batch_in_flight();
            (void)ams.post_unload_runout_grace_armed();
            ams.mark_slot_unloaded(1);
            (void)ams.was_slot_recently_unloaded(1);
            reads.fetch_add(1);
        }
    });

    for (int i = 0; i < kCycles; ++i) {
        ams.set_action(i % 2 ? AmsAction::UNLOADING : AmsAction::IDLE);
        ams.clear_backends();
        ams.add_backend(std::make_unique<AmsBackendMock>(4));
    }
    while (reads.load() == 0) {
        std::this_thread::yield();
    }
    stop = true;
    ws.join();

    REQUIRE(ams.get_backend() != nullptr);
    CHECK_FALSE(ams.any_filament_batch_in_flight());
    ams.set_action(AmsAction::LOADING);
    CHECK(ams.is_filament_operation_active());
    ams.set_action(AmsAction::IDLE);
    CHECK_FALSE(ams.is_filament_operation_active());
    ams.mark_slot_unloaded(1);
    CHECK(ams.was_slot_recently_unloaded(1));
    ams.clear_backends();
    CHECK_FALSE(ams.primary_type().has_value());
    CHECK_FALSE(ams.was_slot_recently_unloaded(1));
}

// Off the test build, an off-main call into main-thread state must not take
// the printer down: it reports once and carries on.
TEST_CASE_METHOD(OffMainFixture,
                 "lenient checks report an off-main AmsState call instead of aborting",
                 "[ams][threading]") {
    helix::ui::set_strict_ui_checks(false);
    {
        ExclusiveLogCapture log;
        for (int i = 0; i < 2; ++i) {
            std::thread([] { ams_state_detail::assert_main_thread("offmain_probe"); }).join();
        }
        ams_state_detail::assert_main_thread("onmain_probe");
        CHECK(log.count_containing("offmain_probe called off the main thread") == 1);
        CHECK(log.count_containing("onmain_probe") == 0);
    }
    helix::ui::set_strict_ui_checks(true);
}

using namespace helix::printer;

namespace {
/// A lane no tool maps to, as on an ACE or OpenAMS unit the slicer has not mapped.
class UnmappedLaneMock : public AmsBackendMock {
  public:
    UnmappedLaneMock() : AmsBackendMock(4) {}
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        for (auto& unit : info.units) {
            for (auto& slot : unit.slots) {
                if (slot.global_index == 3) {
                    slot.mapped_tool = -1;
                }
            }
        }
        return info;
    }
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "the toolchange line names the target lane by tool and color",
                 "[ams][ams_state][toolchange]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<UnmappedLaneMock>();
    auto* mock_ptr = mock.get();
    // Long enough that the change is still under way when it is read.
    mock_ptr->set_operation_delay(60000);
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();
    const auto text = [&] {
        return std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject()));
    };
    const auto shown = [&] { return lv_subject_get_int(ams.get_toolchange_next_shown_subject()); };
    const auto target = [&](int slot) {
        ams.set_pending_target_slot(slot);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == slot);
    };
    const auto check_names_t2 = [&] {
        CHECK(text() == "T2");
        CHECK(lv_subject_get_int(ams.get_toolchange_next_color_subject()) ==
              static_cast<int>(mock_ptr->get_slot_info(2).color_rgb));
        CHECK(shown() == 1);
    };
    CHECK(text().empty());
    CHECK(shown() == 0);

    // A load the sidebar starts names its lane before the backend says anything.
    target(2);
    check_names_t2();
    // No tool to name: the arrow and the dot go with the label.
    target(3);
    CHECK(text().empty());
    CHECK(shown() == 0);
    target(2);
    target(-1);
    CHECK(text().empty());
    CHECK(shown() == 0);

    REQUIRE(mock_ptr->change_tool(2).success());
    ams.sync_from_backend();
    CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == 2);
    check_names_t2();

    mock_ptr->stop();
    ams.clear_backends();
    CHECK(text().empty());
    ams.deinit_subjects();
}

// What AmsState publishes from the backend that Happy Hare's status feeds: the
// spool staged for the next load, the route's sensors, and what a backend going
// away leaves behind.

using helix::AmsBackendHappyHareTestHelper;
using helix::AmsState;
using helix::test::RegisteredBackend;

TEST_CASE_METHOD(LVGLTestFixture,
                 "AmsState publishes a Happy Hare frame and drops it with the backend",
                 "[ams][ams_state][next_load][path_sensors][reset_subjects]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    const auto next_load = [&] {
        return std::string(lv_subject_get_string(ams.get_next_load_text_subject()));
    };
    {
        RegisteredBackend<AmsBackendHappyHareTestHelper> hh;
        hh->initialize_test_gates(4);
        CHECK(lv_subject_get_int(ams.get_next_load_spool_subject()) == 0);
        CHECK(next_load().empty());
        REQUIRE(ams.path_sensors().empty());

        hh->test_parse_mmu_state(
            {{"pending_spool_id", 12},
             {"gate", 0},
             {"filament_pos", 10},
             {"sensors", {{"mmu_shared_exit", true}, {"extruder", true}, {"toolhead", true}}}});
        ams.sync_from_backend();
        CHECK(lv_subject_get_int(ams.get_next_load_spool_subject()) == 12);
        CHECK(next_load().find("#12") != std::string::npos);
        const auto& sensors = ams.path_sensors();
        const auto toolhead =
            std::find_if(sensors.begin(), sensors.end(),
                         [](const helix::PathSensor& s) { return s.id == "toolhead"; });
        REQUIRE(toolhead != sensors.end());
        CHECK(toolhead->state == helix::PathSensorState::Triggered);
        REQUIRE(lv_subject_get_int(ams.get_path_sensor_count_subject()) > 0);
        REQUIRE_FALSE(ams.path_truth_route().empty());

        hh->test_parse_mmu_state({{"pending_spool_id", -1}});
        ams.sync_from_backend();
        CHECK(lv_subject_get_int(ams.get_next_load_spool_subject()) == 0);
        CHECK(next_load().empty());

        ams.set_pending_target_slot(2);
        helix::ui::UpdateQueue::instance().drain();
        lv_subject_set_int(ams.get_path_bowden_progress_subject(), 40);
        REQUIRE(lv_subject_get_int(ams.get_toolchange_next_shown_subject()) == 1);
    }
    ams.clear_backends();
    CHECK(lv_subject_get_int(ams.get_path_sensor_count_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_path_sensor_conflict_subject()) == 0);
    CHECK(ams.path_sensors().empty());
    CHECK(ams.path_truth_route().empty());
    CHECK(ams.path_truth_slot() == -1);
    CHECK(std::string(lv_subject_get_string(ams.get_toolchange_next_text_subject())).empty());
    CHECK(lv_subject_get_int(ams.get_toolchange_next_shown_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_toolchange_next_color_subject()) ==
          static_cast<int>(helix::kNoFilamentPaint));
    CHECK(lv_subject_get_int(ams.get_path_bowden_progress_subject()) == -1);
    ams.deinit_subjects();
}

// A status frame is timed by when it came off the wire, not by when the main
// thread got to it: a countdown Klipper publishes (a drying cycle's end) must
// not lose the seconds the frame sat in the UI queue.

using helix::ReactorClock;
using helix::test::WiredBackend;

namespace {

ReactorClock::LocalClock::time_point at(double seconds) {
    return ReactorClock::LocalClock::time_point(
        std::chrono::duration_cast<ReactorClock::LocalClock::duration>(
            std::chrono::duration<double>(seconds)));
}

/// A drying cycle ending 240 minutes after reactor second 1000, in a frame
/// stamped as reactor second 1060.
nlohmann::json drying_frame() {
    return {{"params", nlohmann::json::array({{{"mmu",
                                                {{"drying",
                                                  {{{"temp", 55},
                                                    {"time", 240},
                                                    {"humidity_target", nullptr},
                                                    {"start_time", 1000.0},
                                                    {"end_time", 1000.0 + 240 * 60}}}}}}},
                                              1060.0})}};
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "A status frame's countdown starts when it arrived, not when it was processed",
                 "[ams][happy_hare][dryer][drying_cycle][reactor_clock]") {
    WiredBackend<AmsBackendHappyHareTestHelper> backend;
    backend.initialize_test_gates(4);
    double local_now = 5000.0;
    HappyHareTestAccess::local_clock(backend) = [&local_now] { return at(local_now); };
    REQUIRE(backend.start().success());
    helix::ui::UpdateQueue::instance().drain();

    // The frame arrives; the UI queue gets to it a minute later.
    REQUIRE(backend.wire().fake_client().fire_notification("notify_status_update", drying_frame()));
    local_now += 60.0;
    helix::ui::UpdateQueue::instance().drain();

    // 240 min cycle, frame stamped 1060 s: the minute the frame waited has
    // already run off the cycle (15400 s end, 1120 s on the reactor clock now).
    CHECK(backend.get_dryer_info(0).remaining_min == 238);

    // And the clock keeps counting from there.
    local_now += 600.0;
    CHECK(backend.get_dryer_info(0).remaining_min == 228);
}

// One slots_version bump costs one backend read, whoever is listening
//        (prestonbrown/helixscreen#1777).
//
// AmsState::system_info() hands every reader the same reading of a backend's
// AmsSystemInfo until the backend changes. A sync that bumps slots_version takes
// that reading itself, so the observers it wakes read nothing more.

namespace {

/// A mock that counts its full system-info copies. Moving `tint` changes slot 0's
/// color without raising an event, so only an explicit sync can see it. A
/// nonzero `unit_size` regroups the slots into units of that many, each with a
/// climate reading, the shape of a multi-box fleet.
class CountingMock : public AmsBackendMock {
  public:
    explicit CountingMock(int slots, int unit_size = 0)
        : AmsBackendMock(slots), unit_size(unit_size) {}

    AmsSystemInfo get_system_info() const override {
        ++reads;
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        if (unit_size > 0) {
            std::vector<SlotInfo> all;
            for (const auto& unit : info.units)
                all.insert(all.end(), unit.slots.begin(), unit.slots.end());
            info.units.clear();
            for (size_t first = 0; first < all.size(); first += unit_size) {
                AmsUnit unit;
                unit.unit_index = static_cast<int>(info.units.size());
                unit.name = "unit_" + std::to_string(unit.unit_index);
                unit.display_name = "Box " + unit.name;
                unit.first_slot_global_index = static_cast<int>(first);
                EnvironmentData env;
                env.temperature_c = 21.0f;
                env.humidity_pct = 35.0f;
                env.has_humidity = true;
                unit.environment = env;
                for (size_t i = first; i < all.size() && i < first + unit_size; ++i)
                    unit.slots.push_back(all[i]);
                unit.slot_count = static_cast<int>(unit.slots.size());
                info.units.push_back(unit);
            }
        }
        if (SlotInfo* slot = info.get_slot_global(0)) {
            slot->color_rgb = 0x100000 + tint;
        }
        return info;
    }

    mutable int reads = 0;
    uint32_t tint = 0;
    const size_t unit_size;
};

class SnapshotFixture : public LVGLUITestFixture {
  public:
    explicit SnapshotFixture(int slots = 4, int unit_size = 0) {
        auto& ams = AmsState::instance();
        ams.init_subjects(false);
        auto owned = std::make_unique<CountingMock>(slots, unit_size);
        mock = owned.get();
        ams.set_backend(std::move(owned));
        REQUIRE(mock->start().success());
        ams.sync_from_backend();
        drain();
    }

    ~SnapshotFixture() override {
        drain();
        mock->stop();
        AmsState::instance().clear_backends();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    CountingMock* mock = nullptr;
};

} // namespace

TEST_CASE_METHOD(SnapshotFixture, "AMS system_info: one reading until the backend changes",
                 "[ams][1777]") {
    auto& ams = AmsState::instance();
    const auto first = ams.system_info();
    REQUIRE(first != nullptr);
    const int reads = mock->reads;

    SECTION("readers share the reading") {
        CHECK(ams.system_info() == first);
        CHECK(mock->reads == reads);
    }

    SECTION("a slots_version bump drops it") {
        ams.bump_slots_version();
        const auto next = ams.system_info();
        CHECK(next != first);
        CHECK(mock->reads == reads + 1);
        drain();
    }

    SECTION("a backend event drops it") {
        // Before the queued sync runs: the reading must not outlive the event.
        REQUIRE(mock->select_slot(2).success());
        const auto next = ams.system_info();
        REQUIRE(next != nullptr);
        CHECK(next != first);
        CHECK(next->current_slot == 2);
        CHECK(mock->reads == reads + 1);
        drain();
    }

    SECTION("a sync replaces it, and a held reading keeps its values") {
        const uint32_t held_color = first->get_slot_global(0)->color_rgb;
        ++mock->tint;
        ams.sync_from_backend();
        const auto next = ams.system_info();
        REQUIRE(next != nullptr);
        CHECK(next != first);
        CHECK(next->get_slot_global(0)->color_rgb == held_color + 1);
        CHECK(first->get_slot_global(0)->color_rgb == held_color);
        CHECK(mock->reads == reads + 1);
    }

    SECTION("clearing the backends drops it") {
        mock->stop();
        ams.clear_backends();
        CHECK(ams.system_info() == nullptr);
        mock = nullptr;
        auto owned = std::make_unique<CountingMock>(4);
        mock = owned.get();
        ams.set_backend(std::move(owned));
        REQUIRE(mock->start().success());
        const auto fresh = ams.system_info();
        REQUIRE(fresh != nullptr);
        CHECK(fresh != first);
        CHECK(ams.system_info() == fresh);
    }
}

// AmsSubscriptionBackend's clear template: the one announcement, and the lane
// reset that reaches a slot no frame has cached on the backends whose traits
// say so.

namespace {

class IdentityProbe : public AmsBackendOpenAms {
  public:
    IdentityProbe() : AmsBackendOpenAms(nullptr, nullptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        AmsUnit unit;
        unit.name = "probe";
        unit.slot_count = 2;
        unit.first_slot_global_index = 0;
        unit.slots.resize(2);
        for (int i = 0; i < 2; ++i) {
            unit.slots[static_cast<size_t>(i)].slot_index = i;
        }
        system_info_.units.push_back(std::move(unit));
        system_info_.total_slots = 2;
    }
};

} // namespace

TEST_CASE("The subscription base announces a clear once", "[ams][ams_subscription]") {
    IdentityProbe backend;
    std::vector<std::string> events;
    backend.set_event_callback([&events](const std::string& event, const std::string& data) {
        events.push_back(event + ":" + data);
    });

    backend.clear_slot_override(1);
    REQUIRE(events.size() == 1);
    CHECK(events[0] == std::string(AmsBackend::kEventSlotChanged) + ":1");
}

namespace {

/// Whether a clear on a registered, never-started @p Backend drops the record
/// of lane @p slot, which no frame has cached.
template <class Backend> bool clear_drops_uncached_record(int slot = 1) {
    auto owned = std::make_unique<Backend>(nullptr, nullptr);
    auto* backend = owned.get();
    REQUIRE(helix::AmsState::instance().add_backend(std::move(owned)) >= 0);
    REQUIRE(backend->get_system_info().total_slots <= slot);

    const helix::ams::LaneId lane = backend->lane_id(slot);
    helix::ams::Observation record(helix::ams::ObservationSource::Record);
    record.material = "PETG";
    helix::ams::ingest(lane, record);
    REQUIRE(helix::ams::lane_sources(lane).record.has_value());

    backend->clear_slot_override(slot);
    const bool dropped = !helix::ams::lane_sources(lane).record.has_value();
    helix::AmsState::instance().clear_backends();
    return dropped;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "A clear reaches a slot no frame has cached only where the backend says so",
                 "[ams][ams_subscription]") {
    CHECK(clear_drops_uncached_record<AmsBackendOpenAms>());
    CHECK(clear_drops_uncached_record<AmsBackendHappyHare>());
    CHECK(clear_drops_uncached_record<AmsBackendToolChanger>());
    CHECK(clear_drops_uncached_record<AmsBackendIndx>());
    // AD5X builds its four ports up front; a fifth index is one no frame cached.
    CHECK_FALSE(clear_drops_uncached_record<AmsBackendAd5xIfs>(4));
}

// The JSON the CFS daemon sync builds and the members the INDX and multiACE
// status readers walk, pinned member by member so the walks and builders can
// change shape without changing what crosses the wire or what is read.

using json = nlohmann::json;
using namespace helix::multiace;

TEST_CASE("INDX read: list and map members keep only what they can use", "[json_wire][j7a]") {
    const json status = {
        {"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", {1, "x", 2.5, 3, 1, nullptr}}}},
        {"gcode_macro LOAD_FILAMENT",
         {{"filament_presets",
           {{"PLA", {{"temp", 210}, {"density", 1.24}, {"hc", 1.8}}},
            {"broken", 5},
            {"ABS", {{"temp", 250}}}}}}},
        {"save_variables",
         {{"variables",
           {{"t0_spool", 12},
            {"t1_spool", 1.5},
            {"t2_spool", -4},
            {"t99_spool", 3},
            {"t_spool", 3},
            {"t12x_spool", 3},
            {"active_tool", 2}}}}},
        {"gcode_macro T1", {{"spool_id", nullptr}}},
        {"gcode_macro T2", {{"spool_id", "str"}}},
        {"gcode_macro T3", {{"spool_id", 7}}},
        {"toolhead", 5}};
    const auto r = indx::read_status(status);
    REQUIRE(r.has_value());

    REQUIRE(r->no_heat_tools.has_value());
    CHECK(*r->no_heat_tools == std::set<int>{1, 3});

    REQUIRE(r->presets.has_value());
    CHECK(r->presets->size() == 2);
    CHECK(r->presets->at("PLA").temp_c == Catch::Approx(210.0f));
    CHECK(r->presets->at("PLA").density == Catch::Approx(1.24f));
    CHECK(r->presets->at("PLA").heat_capacity == Catch::Approx(1.8f));
    CHECK(r->presets->count("broken") == 0);
    CHECK(r->presets->count("ABS") == 1);

    CHECK(r->active_tool == 2);
    // t2_spool is negative (clamped to none); t1_spool and the odd keys are no spool.
    CHECK(r->tool_spool_ids == std::map<int, int>{{0, 12}, {1, 0}, {2, 0}, {3, 7}});
}

TEST_CASE("INDX read: screen actions, tool and mode hints, speed modes", "[json_wire][j7a]") {
    const json screen = {
        {"speed_modes", {"Stealth", 3, "RACE", nullptr}},
        {"actions",
         {{"change",
           {{"cmd", "T{tool}"},
            {"tools",
             {{"0", {{"allowed", false}, {"why", "no"}}},
              {"x", {{"allowed", false}}},
              {"-1", {{"allowed", false}}},
              {"2", 5},
              {"3", {{"allowed", true}}}}}}},
          {"speed",
           {{"cmd", "MODE_{mode}"},
            {"modes", {{"Race", {{"allowed", false}, {"why", "hot"}}}, {"Eco", 1}}}}},
          {"scalar", 4},
          {"nocmd", {{"confirmed", "X"}}}}}};
    const auto r =
        indx::read_status(json{{"indx_api", {{"api", 1}, {"api_minor", 2}, {"screen", screen}}}});
    REQUIRE(r.has_value());
    CHECK(r->speed_modes == std::vector<std::string>{"stealth", "race"});
    REQUIRE(r->actions.has_value());
    CHECK(r->actions->size() == 2);

    const auto& change = r->actions->at("change");
    CHECK(change.tools.size() == 2);
    CHECK(change.tools.at(0) == indx::ActionHint{false, "no"});
    CHECK(change.tools.at(3) == indx::ActionHint{true, ""});
    CHECK(change.modes.empty());

    const auto& speed = r->actions->at("speed");
    CHECK(speed.tools.empty());
    REQUIRE(speed.modes.size() == 1);
    CHECK(speed.modes.at("race") == indx::ActionHint{false, "hot"});
}

TEST_CASE("multiACE read: arrays keep position, dicts keep their head keys", "[json_wire][j7a]") {
    const json ace = {{"ace_heads", {0, "x", 2, 1.5, 3, nullptr}},
                      {"head_ace", {{"0", 3}, {"1", "bad"}, {"9", 2}, {"x", 1}, {"3", 0}}},
                      {"aces",
                       {{{"idx", 0},
                         {"gate_status", {1, "x", 0, nullptr, 2}},
                         {"slots",
                          {{{"status", "empty"}},
                           7,
                           {{"index", 5}, {"status", "available"}},
                           {{"status", "empty"}}}}},
                        5,
                        {{"unit_present", false}, {"unit_key", ""}},
                        {{"gate_status", json::array()}, {"slots", {{{"material", "PLA"}}}}}}}};
    const StatusDelta d = parse_ace_status(ace);

    REQUIRE(d.ace_heads.has_value());
    CHECK(*d.ace_heads == std::vector<int>{0, 2, 3});

    REQUIRE(d.head_ace.has_value());
    CHECK(*d.head_ace == std::array<int, 4>{3, 1, 2, 0});

    REQUIRE(d.aces.has_value());
    REQUIRE(d.aces->size() == 2);
    const auto& u0 = (*d.aces)[0];
    CHECK(u0.idx == 0);
    CHECK(u0.gate_status == std::vector<int>{1, -1, 0, -1, 2});
    REQUIRE(u0.bays.size() == 3);
    CHECK(u0.bays[0].index == 0);
    CHECK(u0.bays[1].index == 5);
    CHECK(u0.bays[2].index == 3); // a bay without an index takes its position past the 7
    CHECK(u0.bays[1].status == SlotStatus::AVAILABLE);

    // The non-object and the emptied place still count a position.
    const auto& u1 = (*d.aces)[1];
    CHECK(u1.idx == 3);
    CHECK(u1.place == 3);
    REQUIRE(u1.bays.size() == 1);
    CHECK(u1.bays[0].index == 0);
}
