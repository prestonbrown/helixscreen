// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_runout_empty_lane_scope.cpp
 * @brief Tests for backend-aware runout scoping (FilamentSensorManager::has_real_runout()).
 *
 * Run with: ./build/bin/helix-tests "[runout][scope]"
 *
 * has_real_runout() distinguishes "lane is EMPTY / never-loaded" (intentional,
 * not an alarm) from "lane was LOADED/present and lost filament mid-use" (real
 * runout). It maps each runout sensor (Snapmaker "e{N}_filament" -> slot N) to
 * its AMS lane and consults the backend's slot status.
 *
 * These tests drive a REAL AmsBackendSnapmaker (via filament_feed status) so
 * the lane EMPTY/AVAILABLE status is produced by production code, and a REAL
 * FilamentSensorManager fed via update_from_status().
 */

#include "../helix_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_state.h"
#include "ams_subscription_backend.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "external_spool_slot.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <spdlog/fmt/fmt.h>

#include <array>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;
using json = nlohmann::json;

namespace helix {

// Friend shim (declared as friend in ams_backend_snapmaker.h) to reach the
// protected handle_status() so tests can drive slot state through the
// real firmware parse. Distinct from test_ams_backend_snapmaker.cpp's
// SnapmakerTestAccess to avoid an ODR clash when both TUs link.
class RunoutScopeTestAccess {
  public:
    static void handle_status(AmsBackendSnapmaker& b, const json& n) {
        b.handle_status(n);
    }

    // Set a sensor's role directly, the way load_config (settings.json restore)
    // writes sensor->role per entry without going through set_role().
    static void force_role(helix::FilamentSensorManager& mgr, const std::string& klipper,
                           helix::FilamentSensorRole role) {
        std::lock_guard<std::recursive_mutex> lock(mgr.mutex());
        for (auto& s : mgr.entries_locked()) {
            if (s.klipper_name == klipper) {
                s.role = static_cast<uint8_t>(role);
                s.enabled = true;
                return;
            }
        }
    }

    // Reset the manager to a clean slate (sensors + states cleared, grace
    // period already expired) so each test starts deterministic despite the
    // process-singleton.
    static void reset(helix::FilamentSensorManager& mgr) {
        mgr.set_sync_mode(true);
        std::lock_guard<std::recursive_mutex> lock(mgr.mutex());
        mgr.entries_locked().clear();
        mgr.readings_.clear();
        mgr.lanes_.clear();
        mgr.known_.clear();
        mgr.master_enabled_ = true;
        mgr.initial_status_received_ = false;
        mgr.startup_time_ = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    }
};
} // namespace helix

namespace {

// Builds a filament_feed status setting per-lane physical presence. detected[i]
// drives the Snapmaker backend's slot status: true -> AVAILABLE (present),
// false (and not LOADED) -> EMPTY. Lanes 0,1 go to "left", 2,3 to "right" to
// mirror the firmware split — but the backend reads both keys, so any split
// works; we put all four under "left" for simplicity.
json make_feed_status(const std::array<bool, 4>& detected) {
    json left = json::object();
    for (int i = 0; i < 4; ++i) {
        std::string key = (i == 0) ? "extruder0" : fmt::format("extruder{}", i);
        left[key] = json{
            {"filament_detected", detected[i]}, {"channel_state", "idle"}, {"channel_error", "ok"}};
    }
    return json{{"filament_feed left", left}};
}

// Feed a per-lane motion sensor reading into FilamentSensorManager. The
// Snapmaker per-tool sensors are "filament_motion_sensor e{N}_filament".
json make_sensor_status(int lane, bool filament_detected) {
    std::string key = fmt::format("filament_motion_sensor e{}_filament", lane);
    return json{{key, json{{"filament_detected", filament_detected}, {"enabled", true}}}};
}

// RAII: install a real Snapmaker backend into AmsState and remove it on scope
// exit so the global singleton is clean for other tests.
struct ScopedSnapmakerBackend {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    AmsBackendSnapmaker* backend = nullptr;

    ScopedSnapmakerBackend() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        auto be = std::make_unique<AmsBackendSnapmaker>(api.get(), nullptr);
        backend = be.get();
        AmsState::instance().set_backend(std::move(be));
    }
    ~ScopedSnapmakerBackend() {
        AmsState::instance().set_backend(nullptr);
    }

    /// A status frame through the backend's real firmware parse.
    void status(const json& n) {
        RunoutScopeTestAccess::handle_status(*backend, n);
    }
    void set_lane_presence(const std::array<bool, 4>& detected) {
        status(make_feed_status(detected));
    }
};

void drain() {
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

// Sets up FilamentSensorManager with four per-lane runout sensors enabled, all
// initially showing filament present. Roles are forced directly (mirroring the
// settings.json restore path) so all four lanes are RUNOUT-roled, the real
// Snapmaker U1 configuration.
void setup_four_lane_sensors(FilamentSensorManager& fsm) {
    RunoutScopeTestAccess::reset(fsm);
    fsm.set_master_enabled(true);
    std::vector<std::string> names;
    for (int i = 0; i < 4; ++i) {
        names.push_back(fmt::format("filament_motion_sensor e{}_filament", i));
    }
    discover_filament_sensors(fsm, names);
    for (int i = 0; i < 4; ++i) {
        std::string klipper = fmt::format("filament_motion_sensor e{}_filament", i);
        RunoutScopeTestAccess::force_role(fsm, klipper, FilamentSensorRole::RUNOUT);
        // Establish availability + present baseline.
        fsm.update_from_status(make_sensor_status(i, true));
    }
}

// Like setup_four_lane_sensors but does NOT feed any status, so the sensors are
// discovered + RUNOUT-roled but their state stays available=false — i.e. no
// fresh data has arrived yet (early connect). Exercises the freshness gate.
void setup_four_lane_sensors_no_status(FilamentSensorManager& fsm) {
    RunoutScopeTestAccess::reset(fsm);
    fsm.set_master_enabled(true);
    std::vector<std::string> names;
    for (int i = 0; i < 4; ++i) {
        names.push_back(fmt::format("filament_motion_sensor e{}_filament", i));
    }
    discover_filament_sensors(fsm, names);
    for (int i = 0; i < 4; ++i) {
        RunoutScopeTestAccess::force_role(
            fsm, fmt::format("filament_motion_sensor e{}_filament", i), FilamentSensorRole::RUNOUT);
    }
}

/// A Snapmaker backend with four lanes, each with a RUNOUT motion sensor reporting.
struct FourLaneRunout : HelixTestFixture {
    ScopedSnapmakerBackend backend;
    FilamentSensorManager& fsm = FilamentSensorManager::instance();
    FourLaneRunout() {
        setup_four_lane_sensors(fsm);
    }
};

} // namespace

TEST_CASE_METHOD(FourLaneRunout, "has_real_runout: only a lane that held filament runs out",
                 "[runout][scope]") {
    // Heads 0 and 2 loaded, heads 1 and 3 left empty on purpose.
    backend.set_lane_presence({true, false, true, false});

    fsm.update_from_status(make_sensor_status(1, false));
    drain();
    CHECK(fsm.has_any_runout()); // the coarse query sees the empty sensor
    CHECK_FALSE(fsm.has_real_runout());
    CHECK_FALSE(fsm.real_runout_lane().has_value());

    fsm.update_from_status(make_sensor_status(2, false));
    drain();
    CHECK(fsm.has_real_runout());
    CHECK(fsm.real_runout_lane().value_or(-1) == 2);

    // The empty lane's idle sensor never names itself.
    fsm.update_from_status(make_sensor_status(3, false));
    drain();
    CHECK(fsm.real_runout_lane().value_or(-1) == 2);
}

namespace {

// The Snapmaker U1 mid-print: heads 0-2 fed through to their toolheads
// (load_finish), head 3's filament waiting in its feeder (preload_finish), so
// every lane reads present while head 3's toolhead switch reads empty.
json u1_feed_heads_0_to_2_loaded() {
    auto head = [](const char* channel_state) {
        return json{
            {"filament_detected", true}, {"channel_state", channel_state}, {"channel_error", "ok"}};
    };
    return json{{"filament_feed left",
                 json{{"extruder0", head("load_finish")}, {"extruder1", head("load_finish")}}},
                {"filament_feed right",
                 json{{"extruder2", head("load_finish")}, {"extruder3", head("preload_finish")}}}};
}

json u1_picked(int tool) {
    return json{
        {"toolhead", json{{"extruder", tool == 0 ? "extruder" : fmt::format("extruder{}", tool)}}}};
}

// A toolhead switch reading, delivered to both of its readers.
void feed_switch(ScopedSnapmakerBackend& backend, FilamentSensorManager& fsm, int lane,
                 bool detected) {
    const json frame = make_sensor_status(lane, detected);
    backend.status(frame);
    fsm.update_from_status(frame);
    drain();
}

void setup_u1_printing_on_head_2(ScopedSnapmakerBackend& backend, FilamentSensorManager& fsm,
                                 bool pick_head_2) {
    setup_four_lane_sensors(fsm);
    backend.status(u1_feed_heads_0_to_2_loaded());
    if (pick_head_2) {
        backend.status(u1_picked(2));
    }
    for (int lane = 0; lane < 3; ++lane) {
        feed_switch(backend, fsm, lane, true);
    }
    feed_switch(backend, fsm, 3, false);

    AmsBackend* be = AmsState::instance().get_backend();
    for (int lane = 0; lane < 4; ++lane) {
        INFO("lane " << lane);
        REQUIRE(be->get_slot_info(lane).is_present());
    }
    get_printer_state().init_subjects(false);
}
} // namespace

TEST_CASE("has_real_runout: a U1 printing from head 2 runs out only when head 2 does",
          "[runout][scope]") {
    HelixTestFixture fx;
    ScopedSnapmakerBackend backend;
    auto& fsm = FilamentSensorManager::instance();
    setup_u1_printing_on_head_2(backend, fsm, /*pick_head_2=*/true);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    REQUIRE(AmsState::instance().get_backend()->get_current_slot() == 2);

    // Head 3's switch reads empty, so the coarse query fires.
    CHECK(fsm.has_any_runout());
    // Head 3 is not the lane being fed: a pause for any other reason (a dirty
    // bed) is not a runout.
    CHECK_FALSE(fsm.has_real_runout());

    // The head being fed runs out: that is a runout.
    feed_switch(backend, fsm, 2, false);
    CHECK(fsm.has_real_runout());

    // Refilled, and only the idle head reads empty again.
    feed_switch(backend, fsm, 2, true);
    CHECK_FALSE(fsm.has_real_runout());

    // Run dry: the switch drops, then the feeder port, and the channel waits
    // for a new spool, so the lane reads EMPTY. The job paused on it still
    // draws from it.
    feed_switch(backend, fsm, 2, false);
    backend.status(
        json{{"filament_feed right", json{{"extruder2", json{{"filament_detected", false},
                                                             {"channel_state", "wait_insert"},
                                                             {"channel_error", "ok"}}}}}});
    drain();
    REQUIRE_FALSE(AmsState::instance().get_backend()->get_slot_info(2).is_present());
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PAUSED);
    CHECK(fsm.real_runout_lane().value_or(-1) == 2);

    // With head 1 picked, only the firmware's pause cause names the head the
    // job waits on, and only a runout cause naming head 2 adopts it.
    backend.status(u1_picked(1));
    CHECK_FALSE(fsm.has_real_runout());
    const auto pause_on = [](int id, int index, int code) {
        get_printer_state().update_from_status(
            json{{"print_stats",
                  json{{"state", "paused"},
                       {"exception", json{{"id", id}, {"index", index}, {"code", code}}}}}});
    };
    pause_on(523, 2, 0);
    CHECK(fsm.real_runout_lane().value_or(-1) == 2);
    pause_on(532, 2, 1); // a dirty bed, which carries an index too
    CHECK_FALSE(fsm.has_real_runout());
    pause_on(523, 0, 0);
    CHECK_FALSE(fsm.has_real_runout());

    // With no job running, the empty head is an idle lane whatever is picked.
    pause_on(523, 2, 0);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    CHECK_FALSE(fsm.has_real_runout());
}

TEST_CASE("has_real_runout: with no current lane every present lane still counts",
          "[runout][scope]") {
    HelixTestFixture fx;
    ScopedSnapmakerBackend backend;
    auto& fsm = FilamentSensorManager::instance();
    setup_u1_printing_on_head_2(backend, fsm, /*pick_head_2=*/false);
    REQUIRE(AmsState::instance().get_backend()->get_current_slot() < 0);

    // Nothing names the lane being fed, so a present lane's empty switch is
    // taken at its word.
    CHECK(fsm.has_real_runout());
}

namespace {

// The shape of a multi-extruder lane system (AFC feeding several toolheads):
// eight lanes, four toolheads with their own e<N>_filament switch. The
// current slot counts lanes (lane 4 feeds tool 1), while each toolhead
// sensor's lane is its tool index.
class MultiExtruderLanes : public AmsBackendMock {
  public:
    MultiExtruderLanes() : AmsBackendMock(8) {}
    [[nodiscard]] SlotInfo get_slot_info(int slot) const override {
        SlotInfo info;
        if (slot >= 0 && slot < 8) {
            info.slot_index = slot;
            info.global_index = slot;
            info.status = slot == empty_lane ? SlotStatus::EMPTY : SlotStatus::AVAILABLE;
        }
        return info;
    }
    [[nodiscard]] int get_current_slot() const override {
        return 4;
    }
    int empty_lane = -1;
    [[nodiscard]] int get_current_tool() const override {
        return 1;
    }
};

} // namespace

TEST_CASE("has_real_runout: a toolhead sensor on a multi-extruder lane system follows the tool",
          "[runout][scope]") {
    HelixTestFixture fx;
    auto owned = std::make_unique<MultiExtruderLanes>();
    MultiExtruderLanes& lanes = *owned;
    AmsState::instance().set_backend(std::move(owned));
    auto& fsm = FilamentSensorManager::instance();
    setup_four_lane_sensors(fsm);

    SECTION("the active toolhead running out is a runout, though its index is no slot's") {
        fsm.update_from_status(make_sensor_status(1, false));
        drain();
        CHECK(fsm.has_real_runout());
    }
    SECTION("an idle toolhead's empty switch is not") {
        fsm.update_from_status(make_sensor_status(2, false));
        drain();
        CHECK(fsm.has_any_runout());
        CHECK_FALSE(fsm.has_real_runout());
    }
    SECTION("mid-print, an empty lane that shares only the tool's number is not fed") {
        // Tool 1 prints from lane 4; only the current slot vouches for an
        // empty lane being drawn from.
        lanes.empty_lane = 1;
        get_printer_state().init_subjects(false);
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        fsm.update_from_status(make_sensor_status(1, false));
        drain();
        CHECK(fsm.has_any_runout());
        CHECK_FALSE(fsm.has_real_runout());
        helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    }
    AmsState::instance().set_backend(nullptr);
}

namespace {

// A load half mid-print: nothing seated (current_slot -1), a load running toward lane 2.
class LoadHalf : public AmsBackendMock {
  public:
    LoadHalf() : AmsBackendMock(4) {}
    [[nodiscard]] SlotInfo get_slot_info(int slot) const override {
        SlotInfo info;
        if (slot >= 0 && slot < 4) {
            info.slot_index = slot;
            info.global_index = slot;
            info.status = SlotStatus::AVAILABLE;
        }
        return info;
    }
    [[nodiscard]] int get_current_slot() const override {
        return -1;
    }
    [[nodiscard]] int get_current_tool() const override {
        return -1;
    }
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.current_slot = -1;
        info.action = action;
        info.pending_target_slot = 2;
        return info;
    }
    AmsAction action = AmsAction::LOADING;
};

} // namespace

TEST_CASE("has_real_runout: a mid-print load half does not read the loading lane as run out",
          "[runout][scope]") {
    HelixTestFixture fx;
    auto owned = std::make_unique<LoadHalf>();
    LoadHalf& backend = *owned;
    AmsState::instance().set_backend(std::move(owned));
    auto& fsm = FilamentSensorManager::instance();
    setup_four_lane_sensors(fsm);
    get_printer_state().init_subjects(false);
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);

    SECTION("the loading lane's sensor empty before its filament arrives: no runout") {
        fsm.update_from_status(make_sensor_status(2, false));
        drain();
        REQUIRE(fsm.has_any_runout());
        CHECK_FALSE(fsm.has_real_runout());
    }
    SECTION("another lane, not the one being fed: no runout") {
        fsm.update_from_status(make_sensor_status(1, false));
        drain();
        CHECK_FALSE(fsm.has_real_runout());
    }
    SECTION("the load over with nothing seated: the empty lane counts again") {
        backend.action = AmsAction::IDLE;
        fsm.update_from_status(make_sensor_status(2, false));
        drain();
        CHECK(fsm.has_real_runout());
    }
    helix::test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE("runout: with no AMS backend the plain sensor decides, and no lane is named",
          "[runout][scope][print-start]") {
    HelixTestFixture fx;
    AmsState::instance().set_backend(nullptr);
    auto& fsm = FilamentSensorManager::instance();

    // A single-extruder runout sensor whose name encodes no lane.
    RunoutScopeTestAccess::reset(fsm);
    fsm.set_master_enabled(true);
    discover_filament_sensors(fsm, {"filament_switch_sensor fsensor"});
    fsm.set_role("filament_switch_sensor fsensor",
                 static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
    fsm.set_enabled("filament_switch_sensor fsensor", true);

    for (bool detected : {true, false, true}) {
        CAPTURE(detected);
        fsm.update_from_status(
            json{{"filament_switch_sensor fsensor", json{{"filament_detected", detected}}}});
        drain();
        CHECK(fsm.has_real_runout() == !detected);
        CHECK(fsm.find_empty_required_lanes({0}, {}).empty());
        CHECK(fsm.compute_scoped_runout_value({0}, {}) == (detected ? 1 : 0));
    }
}

// find_empty_required_lanes() and compute_scoped_runout_value() scope lane truth to the
// tools the print uses. Lane truth comes from the AMS backend, not the per-tool motion
// sensor, which reads empty while filament is staged but retracted: every row has all
// four sensors reading empty.
namespace {
struct ScopeRow {
    const char* name;
    std::array<bool, 4> present;
    std::set<int> tools_used;
    std::map<int, int> remap;
    std::vector<std::pair<int, int>> empty; // (tool, lane) warned about
    int badge;                              // -1 hidden, 0 runout, 1 loaded, 2 muted
    bool master = true;
};
} // namespace

TEST_CASE_METHOD(FourLaneRunout, "scoped runout: the warning and the badge follow the used lanes",
                 "[runout][scope][print-start][2295]") {
    const auto row = GENERATE(values<ScopeRow>({
        {"used lane present, unused heads empty", {true, false, false, false}, {0}, {}, {}, 1},
        {"used lane empty", {false, true, true, true}, {0}, {}, {{0, 0}}, 0},
        {"one of two used lanes empty", {true, false, false, false}, {0, 2}, {}, {{2, 2}}, 0},
        {"remapped onto a present lane", {false, false, true, false}, {0}, {{0, 2}}, {}, 1},
        {"picked onto the external spool",
         {false, true, true, true},
         {0},
         {{0, helix::ui::kExternalSpoolSlot}},
         {},
         1},
        {"no such slot is not an empty one", {true, true, true, true}, {0}, {{0, 99}}, {}, 1},
        {"a tool past the last head draws from head 0",
         {false, true, true, true},
         {9},
         {},
         {{9, 0}},
         0},
        {"no used tools", {false, false, false, false}, {}, {}, {}, -1},
        {"runout protection off", {false, false, false, false}, {0}, {}, {}, 2, false},
    }));
    INFO(row.name);
    backend.set_lane_presence(row.present);
    for (int i = 0; i < 4; ++i) {
        fsm.update_from_status(make_sensor_status(i, false));
    }
    fsm.set_master_enabled(row.master);
    drain();

    CHECK(fsm.find_empty_required_lanes(row.tools_used, row.remap) == row.empty);
    CHECK(fsm.compute_scoped_runout_value(row.tools_used, row.remap) == row.badge);
}

namespace {

/// Lane 1 empty, the others loaded, and an external spool position the backend answers for
/// itself, reading empty: some backends keep a slot record for the bypass.
class ExternalSlotLanes : public AmsBackendMock {
  public:
    ExternalSlotLanes() : AmsBackendMock(4) {}
    [[nodiscard]] SlotInfo get_slot_info(int slot) const override {
        SlotInfo info;
        info.slot_index = slot;
        info.global_index = slot;
        info.status = slot == helix::ui::kExternalSpoolSlot || slot == 1 ? SlotStatus::EMPTY
                                                                         : SlotStatus::AVAILABLE;
        return info;
    }
};

} // namespace

TEST_CASE("scoped runout: the external spool is no lane, whatever the backend says of -2 (#2295)",
          "[runout][scope][print-start][2295]") {
    HelixTestFixture fx;
    AmsState::instance().set_backend(std::make_unique<ExternalSlotLanes>());
    auto& fsm = FilamentSensorManager::instance();
    setup_four_lane_sensors(fsm);
    drain();
    // The scan reads this backend: its empty lane 1 warns.
    REQUIRE(fsm.find_empty_required_lanes({1}, {}).size() == 1);
    CHECK(fsm.find_empty_required_lanes({0}, {{0, helix::ui::kExternalSpoolSlot}}).empty());
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE("scoped runout (issue 8): no fresh status -> no warning, badge hidden",
          "[runout][scope][print-start]") {
    HelixTestFixture fx;
    ScopedSnapmakerBackend backend;
    auto& fsm = FilamentSensorManager::instance();

    // Sensors discovered + RUNOUT-roled, but NO status fed yet (available=false).
    setup_four_lane_sensors_no_status(fsm);
    // Backend reports lane 0 empty (stale filament_exist before any status).
    backend.set_lane_presence({false, true, true, true});
    drain();

    // Freshness gate: without fresh sensor data, do NOT manufacture a warning.
    CHECK(fsm.find_empty_required_lanes({0}, {}).empty());
    // Badge: no opinion (hidden) rather than a premature red.
    CHECK(fsm.compute_scoped_runout_value({0}, {}) == -1);

    // Once fresh status arrives (lane 0 sensor reports, marking available), the
    // empty lane 0 is now actionable.
    fsm.update_from_status(make_sensor_status(0, false));
    drain();
    auto empty = fsm.find_empty_required_lanes({0}, {});
    REQUIRE(empty.size() == 1);
    CHECK(empty[0].second == 0);
    CHECK(fsm.compute_scoped_runout_value({0}, {}) == 0);
}

// A finished print's tools_used has not cleared, so the state alone hides its badge.
TEST_CASE("scoped runout: the badge shows only while the printer has a job",
          "[runout][scope][print-status]") {
    CHECK(helix::print_scopes_runout_badge(PrintJobState::PRINTING));
    CHECK(helix::print_scopes_runout_badge(PrintJobState::PAUSED));
    CHECK_FALSE(helix::print_scopes_runout_badge(PrintJobState::COMPLETE));
    CHECK_FALSE(helix::print_scopes_runout_badge(PrintJobState::CANCELLED));
    CHECK_FALSE(helix::print_scopes_runout_badge(PrintJobState::ERROR));
    CHECK_FALSE(helix::print_scopes_runout_badge(PrintJobState::STANDBY));
}
