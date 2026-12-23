// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_bypass.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_constants.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_spoolman.h"
#include "spoolman_manager.h"
#include "spoolman_types.h"
#include "test_helpers/unique_temp_dir.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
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

} // namespace

// The bypass record round trip (no filament backend: AmsState's own store)

namespace {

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
}

TEST_CASE("a black bypass spool is a colour, not an empty record", "[external_spool][bypass]") {
    ExternalSpoolCommitFixture fixture;

    SlotInfo info;
    info.color_rgb = 0x000000;
    info.material = "PLA";
    AmsState::instance().set_external_spool_info(info);
    settle();

    auto result = AmsState::instance().get_external_spool_info();
    REQUIRE(result.has_value());
    CHECK(result->color_rgb == 0x000000);
    CHECK(fixture.client.mock_db_get("lane_data", "lane1")["color"] == "#000000");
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

TEST_CASE("commit_external_spool_edit set arm syncs active spool and persists",
          "[external-spool][commit]") {
    ExternalSpoolCommitFixture fixture;

    SlotInfo info;
    info.spoolman_id = 169;
    info.material = "PLA";
    info.color_rgb = 0xFF8800;

    AmsState::instance().commit_external_spool_edit(info);

    // written as the bypass record
    const auto persisted = fixture.client.mock_db_get("lane_data", "lane1");
    REQUIRE(persisted.is_object());
    CHECK(persisted["spool_id"] == 169);
    CHECK(persisted["filament_type"] == "PLA");
    // server told which spool is active
    REQUIRE(fixture.client.spoolman_mock().get_mock_active_spool_id() == 169);
}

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

TEST_CASE("commit_external_spool_edit keeps manual entry without spoolman id",
          "[external-spool][commit]") {
    ExternalSpoolCommitFixture fixture;

    // Sentinel: any set_active_spool call from the commit lands here and fails
    // the final check (7 stays 7 only if NO call fired).
    fixture.client.spoolman_mock().set_active_spool_id(7);

    SlotInfo info;
    info.spoolman_id = 0;
    info.material = "PLA";
    info.color_rgb = 0x00FF00;

    AmsState::instance().commit_external_spool_edit(info);

    // manual entry (material set, no spoolman link) still persists
    const auto persisted = fixture.client.mock_db_get("lane_data", "lane1");
    REQUIRE(persisted.is_object());
    CHECK(persisted["spool_id"].is_null());
    CHECK(persisted["filament_type"] == "PLA");
    // No API call — a manual entry is not a server-side spool assignment
    CHECK(fixture.client.spoolman_mock().get_mock_active_spool_id() == 7);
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

TEST_CASE("a Spoolman record naming a different spool than the binding is not resolved",
          "[external_spool][1632]") {
    ExternalSpoolCommitFixture fixture;

    // The binding names spool 2; spool 1's record arrives on the lane after
    // that, the shape a late poll answer or a restored config leaves behind.
    SlotInfo rebound;
    rebound.spoolman_id = 2;
    rebound.material = "PETG";
    rebound.remaining_weight_g = 600.0f;
    rebound.total_weight_g = 750.0f;
    AmsState::instance().set_external_spool_info(rebound);
    REQUIRE(SpoolmanManager::file_spool_on_lane(helix::ams::kBypassLaneId, server_spool_1()));

    // Spool 1's weight and brand must not paint spool 2's record.
    auto shown = AmsState::instance().get_external_spool_info();
    REQUIRE(shown.has_value());
    CHECK(shown->spoolman_id == 2);
    CHECK(shown->remaining_weight_g == 600.0f);
    CHECK(shown->brand.empty());
}

// The guard Application's notify_active_spool_set handler consults before writing the record. An
// AMS slot edit sets Moonraker's global active spool too, so a lane's notification must not reach
// it.
TEST_CASE("the active spool describes the bypass unless an AMS feeds from a lane",
          "[external-spool][bypass-guard]") {
    enum class Feed { NoAms, Lane, Bypass };
    const Feed feed = GENERATE(Feed::NoAms, Feed::Lane, Feed::Bypass);
    CAPTURE(static_cast<int>(feed));
    ExternalSpoolCommitFixture fixture;

    if (feed != Feed::NoAms) {
        auto mock = std::make_unique<AmsBackendMock>(4);
        mock->set_operation_delay(0);
        AmsBackendMock* raw = mock.get();
        AmsState::instance().set_backend(std::move(mock));
        if (feed == Feed::Bypass) {
            REQUIRE(raw->start());
            REQUIRE(helix::test::unload_for_bypass(*raw));
            REQUIRE(raw->enable_bypass().success());
        }
        REQUIRE(AmsState::instance().any_bypass_active() == (feed == Feed::Bypass));
    }

    CHECK(AmsState::instance().active_spool_describes_bypass() == (feed != Feed::Lane));
    AmsState::instance().clear_backends();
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
