// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/filament_sensor_manager_test_access.h"
#include "../test_helpers/mock_bypass.h"
#include "../test_helpers/printer_state_test_access.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "filament_sensor_types.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "printer_state.h"
#include "spoolman_manager.h"
#include "spoolman_types.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A record write's success queues a read, and the read's answer queues its filing.
void settle() {
    for (int i = 0; i < 4; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
}

/// Settings isolation plus a mock Moonraker whose database holds the bypass
/// record and whose Spoolman holds the active spool: commit_external_spool_edit
/// must be observable on both.
struct ExternalSpoolCommitFixture : LVGLTestFixture {
    MoonrakerClientMock client;
    MoonrakerAPIMock api;
    std::string temp_dir;
    std::string config_path;

    ExternalSpoolCommitFixture() : api(client, get_printer_state()) {
        temp_dir = helix::test::unique_temp_dir("helix_ext_spool_commit");
        std::filesystem::create_directories(temp_dir);
        config_path = temp_dir + "/settings.json";

        // Remove backup files: Config::init() restores from them when the
        // config file is missing.
        std::filesystem::remove(app_constants::update::config_backup_fallback());
        std::filesystem::remove(app_constants::update::legacy_config_backup_fallback());
        std::filesystem::remove(app_constants::update::env_backup_fallback());

        Config::get_instance()->init(config_path);
        AmsState::instance().clear_backends();
        AmsState::instance().set_moonraker_api(&api);
    }

    ~ExternalSpoolCommitFixture() override {
        // Detach the mock BEFORE members are destroyed and while LVGL still
        // runs (base-class teardown has not happened yet).
        settle();
        AmsState::instance().set_moonraker_api(nullptr);
        Config::get_instance()->clear_path();
        std::error_code ec;
        std::filesystem::remove_all(temp_dir, ec);
    }
};

// The bypass record round trip (no filament backend: AmsState's own store)

SpoolInfo server_spool_1() {
    SpoolInfo spool;
    spool.id = 1;
    spool.vendor = "Polymaker";
    spool.filament_name = "Jet Black";
    spool.material = "PLA";
    spool.remaining_weight_g = 850.0;
    spool.initial_weight_g = 1000.0;
    return spool;
}

} // namespace

TEST_CASE("set_external_spool_info round-trips every field through the bypass record",
          "[external_spool][bypass]") {
    ExternalSpoolCommitFixture fixture;

    SlotInfo info;
    info.slot_index = 5; // not the sentinel; the record reads back as -2
    info.color_rgb = 0xFF0000;
    info.material = "PLA";
    info.brand = "eSUN";
    info.nozzle_temp_min = 231;
    info.nozzle_temp_max = 231;
    info.bed_temp = 60;
    info.spoolman_id = 42;
    info.spool_name = "My Spool";
    info.remaining_weight_g = 450;
    info.total_weight_g = 1000;
    info.catalog_id = "sunlu-pla-plus-2-0";
    info.product_name = "PLA+ 2.0";
    info.multi_color_hexes = "#FF0000,#0000FF";
    info.color_mode = "coaxial";
    info.translucent = true;

    AmsState::instance().set_external_spool_info(info);
    settle();
    REQUIRE_FALSE(helix::ams::lane_sources(helix::ams::kBypassLaneId).pending.has_value());

    auto result = AmsState::instance().get_external_spool_info();
    REQUIRE(result.has_value());
    CHECK(result->slot_index == -2);
    CHECK(result->global_index == -2);
    CHECK(result->color_rgb == 0xFF0000);
    CHECK(result->material == "PLA");
    CHECK(result->brand == "eSUN");
    CHECK(result->nozzle_temp_min == 231);
    CHECK(result->bed_temp == 60);
    CHECK(result->spoolman_id == 42);
    CHECK(result->spool_name == "My Spool");
    CHECK(result->remaining_weight_g == Catch::Approx(450.0f));
    CHECK(result->total_weight_g == Catch::Approx(1000.0f));
    // The catalog pick rides the record too, or the editor reopens on the
    // wrong variant.
    CHECK(result->catalog_id == "sunlu-pla-plus-2-0");
    CHECK(result->product_name == "PLA+ 2.0");
    // Colors, mode and translucency persist on the record whatever tracks the spool.
    CHECK(result->multi_color_hexes == "#FF0000,#0000FF");
    CHECK(result->color_mode == "coaxial");
    CHECK(result->translucent);
}

TEST_CASE("With no AMS the current paint follows the external spool",
          "[external_spool][ams_state]") {
    ExternalSpoolCommitFixture fixture;
    AmsState& ams = AmsState::instance();
    ams.init_subjects(false);
    ams.clear_backends();
    ams.clear_external_spool_info();
    lv_subject_t* paint = ams.get_current_color_subject();
    REQUIRE(lv_subject_get_int(paint) == static_cast<int>(kNoFilamentPaint));

    SlotInfo spool;
    spool.color_rgb = 0x12AB34;
    spool.material = "PETG";
    spool.translucent = true;
    ams.set_external_spool_info(spool);
    CHECK(lv_subject_get_int(paint) == 0x12AB34);
    CHECK(lv_subject_get_int(ams.get_current_translucent_subject()) == 1);

    SECTION("a spool with no color keeps the no-filament paint") {
        ams.clear_external_spool_info();
        spool.color_rgb = kAmsDefaultSlotColor;
        ams.set_external_spool_info(spool);
        CHECK(lv_subject_get_int(paint) == static_cast<int>(kNoFilamentPaint));
    }
    SECTION("clearing the spool clears the paint") {
        ams.clear_external_spool_info();
        CHECK(lv_subject_get_int(paint) == static_cast<int>(kNoFilamentPaint));
    }
    ams.clear_external_spool_info();
}

// Step 3: commit_external_spool_edit (single authority for external spool writes)

TEST_CASE("clearing the external spool removes the record, server link and lane sources",
          "[external-spool][commit][1632]") {
    ExternalSpoolCommitFixture fixture;

    SlotInfo linked;
    linked.spoolman_id = 1;
    linked.material = "PLA";
    AmsState::instance().commit_external_spool_edit(linked);
    settle();
    REQUIRE(SpoolmanManager::file_spool_on_lane(helix::ams::kBypassLaneId, server_spool_1()));
    fixture.client.spoolman_mock().set_active_spool_id(1);

    AmsState::instance().commit_external_spool_edit(SlotInfo{});
    settle();

    // The record is deleted, not written empty.
    CHECK(fixture.client.mock_db_get("lane_data", "lane1").is_null());
    CHECK_FALSE(AmsState::instance().get_external_spool_info().has_value());
    CHECK(fixture.client.spoolman_mock().get_mock_active_spool_id() == 0);
    const auto sources = helix::ams::lane_sources(helix::ams::kBypassLaneId);
    CHECK_FALSE(sources.spoolman.has_value());
    CHECK_FALSE(sources.pending.has_value());
}

// The bypass lane (#1632): the external spool's Spoolman record and meter file
// onto kBypassLaneId, and get_external_spool_info() reads through resolve().

TEST_CASE("the bypass lane's Spoolman record owns the external spool's shown weight",
          "[external_spool][1632]") {
    ExternalSpoolCommitFixture fixture;

    // The raw store holds the binding and the meter's count of it.
    SlotInfo raw;
    raw.spoolman_id = 1;
    raw.material = "PLA";
    raw.remaining_weight_g = 400.0f;
    raw.total_weight_g = 1000.0f;
    AmsState::instance().set_external_spool_info(raw);
    settle(); // the record echoes; no edit is in flight

    // The server's answer, filed the way the poll files it.
    REQUIRE(SpoolmanManager::file_spool_on_lane(helix::ams::kBypassLaneId, server_spool_1()));

    auto shown = AmsState::instance().get_external_spool_info();
    REQUIRE(shown.has_value());
    CHECK(shown->remaining_weight_g == 850.0f);
    CHECK(shown->total_weight_g == 1000.0f);
    CHECK(shown->spoolman_id == 1);
    // Identity rides the same record: the brand is the server's, not the
    // binding stub's blank.
    CHECK(shown->brand == "Polymaker");
}

TEST_CASE("the external spool's meter outranks a stale local weight on the bypass lane",
          "[external_spool][1632]") {
    ExternalSpoolCommitFixture fixture;

    // A manual entry: no spool, a weight the user stated when they edited.
    SlotInfo manual;
    manual.material = "PLA";
    manual.remaining_weight_g = 500.0f;
    manual.total_weight_g = 1000.0f;
    AmsState::instance().commit_external_spool_edit(manual);
    settle(); // the record echoes; no edit is in flight

    // The consumption sink meters the print, filing what it wrote.
    helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
    metered.remaining_weight_g = 490.0f;
    metered.total_weight_g = 1000.0f;
    helix::ams::ingest(helix::ams::kBypassLaneId, metered);

    auto shown = AmsState::instance().get_external_spool_info();
    REQUIRE(shown.has_value());
    CHECK(shown->remaining_weight_g == 490.0f);
}

TEST_CASE("a weight edit on the external spool reaches observers as the edited weight",
          "[external_spool][1632]") {
    ExternalSpoolCommitFixture fixture;
    AmsState::instance().init_subjects(true);

    // A manual entry the user already declared a weight for.
    SlotInfo manual;
    manual.material = "PLA";
    manual.remaining_weight_g = 0.0f;
    manual.total_weight_g = 1000.0f;
    AmsState::instance().commit_external_spool_edit(manual);
    REQUIRE(helix::ams::lane_sources(helix::ams::kBypassLaneId).pending.has_value());

    // Displays re-read the resolved record when the colour subject fires, and
    // never again until it fires next, so what they read then is what stays on screen.
    static float seen_weight = -1.0f;
    seen_weight = -1.0f;
    lv_observer_t* observer = lv_subject_add_observer(
        AmsState::instance().get_external_spool_color_subject(),
        [](lv_observer_t*, lv_subject_t*) {
            if (auto ext = AmsState::instance().get_external_spool_info()) {
                seen_weight = ext->remaining_weight_g;
            }
        },
        nullptr);

    SlotInfo edited = manual;
    edited.remaining_weight_g = 100.0f;
    AmsState::instance().commit_external_spool_edit(edited);
    lv_observer_delete(observer);

    REQUIRE(AmsState::instance().get_external_spool_info()->remaining_weight_g == 100.0f);
    CHECK(seen_weight == 100.0f);
}

TEST_CASE("re-binding the external spool drops the previous spool's lane data",
          "[external_spool][1632]") {
    // An edit on this screen, or another client setting the active spool (the notify handler's
    // write, through set_external_spool_info).
    const bool by_edit = GENERATE(true, false);
    CAPTURE(by_edit);
    ExternalSpoolCommitFixture fixture;
    const auto bind = [&](const SlotInfo& slot) {
        if (by_edit) {
            AmsState::instance().commit_external_spool_edit(slot);
        } else {
            AmsState::instance().set_external_spool_info(slot);
        }
    };

    SlotInfo first;
    first.spoolman_id = 1;
    first.material = "PLA";
    bind(first);
    REQUIRE(SpoolmanManager::file_spool_on_lane(helix::ams::kBypassLaneId, server_spool_1()));

    if (!by_edit) {
        // The user's color pick outranks the spool's, and a meter count is on the lane.
        helix::ams::Observation pick(helix::ams::ObservationSource::Pending);
        pick.color_rgb = 0x00FF00;
        pick.color_name = "Picked for spool 1";
        helix::ams::file_pending(helix::ams::kBypassLaneId, pick);
        helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
        metered.remaining_weight_g = 490.0f;
        helix::ams::ingest(helix::ams::kBypassLaneId, metered);
        const auto before = helix::ams::lane_sources(helix::ams::kBypassLaneId);
        REQUIRE(before.pending.has_value());
        REQUIRE(before.metered.has_value());
        REQUIRE(AmsState::instance().get_external_spool_info()->color_rgb == 0x00FF00);
    }

    SlotInfo second;
    second.spoolman_id = 2;
    second.material = "PETG";
    second.color_rgb = 0xFF0000;
    second.remaining_weight_g = 600.0f;
    second.total_weight_g = 750.0f;
    bind(second);

    const auto sources = helix::ams::lane_sources(helix::ams::kBypassLaneId);
    CHECK_FALSE(sources.spoolman.has_value());
    CHECK_FALSE(sources.metered.has_value());
    auto shown = AmsState::instance().get_external_spool_info();
    REQUIRE(shown.has_value());
    CHECK(shown->spoolman_id == 2);
    CHECK(shown->color_rgb == 0xFF0000);
    CHECK(shown->color_name.empty());
    CHECK(shown->remaining_weight_g == 600.0f);
}

TEST_CASE("moving the bypass to another registry spool retires the meter's count",
          "[external_spool][local_spools]") {
    ExternalSpoolCommitFixture fixture;

    SlotInfo first;
    first.material = "PLA";
    helix::set_spool_link(first, helix::LinkedSpool::local(7));
    first.remaining_weight_g = 500.0f;
    first.total_weight_g = 1000.0f;
    AmsState::instance().commit_external_spool_edit(first);
    settle();

    helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
    metered.remaining_weight_g = 490.0f;
    metered.total_weight_g = 1000.0f;
    helix::ams::ingest(helix::ams::kBypassLaneId, metered);
    REQUIRE(helix::ams::lane_sources(helix::ams::kBypassLaneId).metered.has_value());

    // The same weight, so only the spool changed.
    SlotInfo second = first;
    helix::set_spool_link(second, helix::LinkedSpool::local(8));
    AmsState::instance().commit_external_spool_edit(second);
    settle();

    CHECK_FALSE(helix::ams::lane_sources(helix::ams::kBypassLaneId).metered.has_value());
}

TEST_CASE("a bypass edit reaches the lane edit listener with the origin it was made with",
          "[external_spool][local_spools]") {
    ExternalSpoolCommitFixture fixture;

    std::vector<helix::SlotEditOrigin> origins;
    AmsState::instance().set_lane_edit_listener(
        [&origins](int, const SlotInfo&, const SlotInfo&, helix::SlotEditOrigin origin) {
            origins.push_back(origin);
        });

    SlotInfo spool;
    spool.material = "PLA";
    helix::set_spool_link(spool, helix::LinkedSpool::local(7));
    AmsState::instance().commit_external_spool_edit(spool, helix::SlotEditOrigin::Registry);
    settle();
    AmsState::instance().set_lane_edit_listener(nullptr);

    REQUIRE(origins.size() == 1);
    CHECK(origins.front() == helix::SlotEditOrigin::Registry);
}

// Bypass⇄runout-sensor arming policy (FilamentSensorManager).
//
// When bypass engages, RUNOUT-role sensors the firmware holds disabled are
// armed via SET_FILAMENT_SENSOR and restored on disengage. Policy lives
// entirely in FilamentSensorManager (sensor abstraction layer); AmsState only
// notifies the transition. The bypass spool's lane record is
// test_bypass_lane_record.cpp.

using json = nlohmann::json;

namespace helix {

// Friend shim reaching the manager's private state, same idiom as
// RunoutScopeTestAccess in test_runout_empty_lane_scope.cpp (per-TU class to
// avoid an ODR clash).
class BypassArmingTestAccess {
  public:
    static void reset(FilamentSensorManager& mgr) {
        mgr.set_sync_mode(true);
        std::lock_guard<std::recursive_mutex> lock(mgr.mutex());
        mgr.entries_locked().clear();
        mgr.readings_.clear();
        mgr.lanes_.clear();
        mgr.known_.clear();
        mgr.bypass_armed_.clear();
        mgr.master_enabled_ = true;
        mgr.initial_status_received_ = false;
        mgr.startup_time_ = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    }
};
} // namespace helix

namespace {
/// Fixture with the mock pair + API; the gcode wire is the client mock's
/// gcode_script_history().
class BypassArmingFixture : public HelixTestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    FilamentSensorManager& mgr = FilamentSensorManager::instance();

    BypassArmingFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        BypassArmingTestAccess::reset(mgr);
        mgr.set_moonraker_api(api.get());
    }

    ~BypassArmingFixture() override {
        helix::ui::UpdateQueue::instance().drain();
        BypassArmingTestAccess::reset(mgr);
        mgr.set_moonraker_api(nullptr);
    }

    /// Discover one switch sensor and give it a first status frame.
    void seed_toolhead_sensor(bool firmware_enabled) {
        discover_filament_sensors(mgr, {"filament_switch_sensor filament_sensor"});
        mgr.set_role("filament_switch_sensor filament_sensor",
                     static_cast<uint8_t>(FilamentSensorRole::RUNOUT));
        mgr.update_from_status(
            json{{"filament_switch_sensor filament_sensor",
                  {{"filament_detected", true}, {"enabled", firmware_enabled}}}});
        helix::ui::UpdateQueue::instance().drain();
    }

    std::vector<std::string> gcode_sent() {
        return client.gcode_script_history();
    }
};
} // namespace

TEST_CASE("bypass arming: one enable on engage, one disable on disengage", "[ams][bypass-arming]") {
    BypassArmingFixture fx;
    fx.seed_toolhead_sensor(/*firmware_enabled=*/false);
    const auto change = [&](bool active) {
        fx.client.clear_gcode_script_history();
        fx.mgr.on_bypass_active_changed(active);
        helix::ui::UpdateQueue::instance().drain();
        return fx.gcode_sent();
    };
    // SET_FILAMENT_SENSOR takes the bare name, without the config section prefix.
    CHECK(change(true) ==
          std::vector<std::string>{"SET_FILAMENT_SENSOR SENSOR=filament_sensor ENABLE=1"});
    CHECK(FilamentSensorManagerTestAccess::has_bypass_armed_sensors(fx.mgr));
    CHECK(change(true).empty()); // a second backend reporting the same edge
    CHECK(change(false) ==
          std::vector<std::string>{"SET_FILAMENT_SENSOR SENSOR=filament_sensor ENABLE=0"});
    CHECK_FALSE(FilamentSensorManagerTestAccess::has_bypass_armed_sensors(fx.mgr));
    CHECK(change(false).empty());
}

TEST_CASE("bypass arming: re-arm after a real firmware disable echo", "[ams][bypass-arming]") {
    BypassArmingFixture fx;
    fx.seed_toolhead_sensor(/*firmware_enabled=*/false);

    fx.mgr.on_bypass_active_changed(true);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(fx.gcode_sent().size() == 1);

    // Someone else (a vendor macro) disabled the sensor again mid-bypass; the
    // next status frame reports it, and a subsequent engage edge re-arms.
    fx.mgr.update_from_status(json{{"filament_switch_sensor filament_sensor",
                                    {{"filament_detected", true}, {"enabled", false}}}});
    helix::ui::UpdateQueue::instance().drain();
    fx.client.clear_gcode_script_history();
    fx.mgr.on_bypass_active_changed(false); // restore path: nothing held armed
    helix::ui::UpdateQueue::instance().drain();

    fx.mgr.on_bypass_active_changed(true);
    helix::ui::UpdateQueue::instance().drain();
    auto sent = fx.gcode_sent();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0] == "SET_FILAMENT_SENSOR SENSOR=filament_sensor ENABLE=1");
}

TEST_CASE("bypass arming: a wrapped SET_FILAMENT_SENSOR is bypassed for the renamed builtin",
          "[ams][bypass-arming]") {
    BypassArmingFixture fx;
    // A [gcode_macro SET_FILAMENT_SENSOR] with rename_existing saves the state
    // as a user setting; the temporary arm and restore go to the builtin.
    REQUIRE(helix::writable_hardware(*fx.api).parse_sensor_toggle_command(
        json{{"gcode_macro set_filament_sensor",
              {{"rename_existing", "_SET_FILAMENT_SENSOR"}, {"gcode", "..."}}}}));
    fx.seed_toolhead_sensor(/*firmware_enabled=*/false);

    fx.mgr.on_bypass_active_changed(true);
    helix::ui::UpdateQueue::instance().drain();
    auto sent = fx.gcode_sent();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0] == "_SET_FILAMENT_SENSOR SENSOR=filament_sensor ENABLE=1");

    fx.client.clear_gcode_script_history();
    fx.mgr.on_bypass_active_changed(false);
    helix::ui::UpdateQueue::instance().drain();
    sent = fx.gcode_sent();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0] == "_SET_FILAMENT_SENSOR SENSOR=filament_sensor ENABLE=0");
}
