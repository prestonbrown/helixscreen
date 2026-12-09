// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_telemetry_manager.cpp
 * @brief Unit tests for TelemetryManager - Anonymous device telemetry
 *
 * Tests UUID v4 generation, SHA-256 double-hash anonymization,
 * event queue management, session/print outcome event schemas,
 * enable/disable toggle, and queue persistence.
 *
 * Written TDD-style - tests WILL FAIL if TelemetryManager is removed.
 */

#include "ui_ams_device_operations_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_spaghetti_detection_modal.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/armed_timers.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_board.h"
#include "../test_helpers/scoped_mock_ams.h"
#include "../test_helpers/scoped_moonraker_api.h"
#include "../test_helpers/scoped_moonraker_client.h"
#include "../test_helpers/telemetry_manager_test_access.h"
#include "../test_helpers/telemetry_test_fixture.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "config.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "filament_database.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "platform_table.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "runtime_config.h"
#include "screensaver_registry.h"
#include "screensaver_usage.h"
#include "system/debug_bundle_collector.h"
#include "system/sha256_util.h"
#include "system/telemetry_manager.h"
#include "system/usage_actions.h"
#include "system/usage_history.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "version.h"
#include "wizard_step.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
namespace fs = std::filesystem;

// TelemetryManager is a global singleton (not namespaced)

// ============================================================================
// UUID v4 Generation [telemetry][uuid]
// ============================================================================

TEST_CASE("UUID v4: random 8-4-4-4-12 hex with version 4 and an RFC 4122 variant",
          "[telemetry][uuid]") {
    // xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx: version nibble at 14, variant at 19
    const std::regex uuid_regex(
        "^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$");
    constexpr int kNumUuids = 50;
    std::set<std::string> uuids;
    for (int i = 0; i < kNumUuids; ++i) {
        auto uuid = TelemetryManager::generate_uuid_v4();
        INFO("UUID: " << uuid);
        REQUIRE(uuid.size() == 36);
        REQUIRE(std::regex_match(uuid, uuid_regex));
        uuids.insert(uuid);
    }
    REQUIRE(uuids.size() == kNumUuids);
}

// ============================================================================
// Double-hash Anonymization [telemetry][hash]
// ============================================================================

TEST_CASE("sha256_hex matches the FIPS 180-4 test vectors", "[telemetry][hash]") {
    REQUIRE(helix::sha256_hex("") ==
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(helix::sha256_hex("abc") ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(helix::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

TEST_CASE("hash_device_id: a stable, salted 64-hex SHA-256 of the UUID", "[telemetry][hash]") {
    const std::string uuid = "550e8400-e29b-41d4-a716-446655440000";
    const std::regex hex64("^[0-9a-f]{64}$");

    // A known value keeps stored device ids stable across releases; it also
    // shows the UUID itself does not survive into the output.
    REQUIRE(TelemetryManager::hash_device_id(uuid, "test-salt") ==
            "21fffeed629d1a1d7ff8bfcf6af51553abfc0ed61b5351a1f2aaa9ef513380b1");
    CHECK(TelemetryManager::hash_device_id(uuid, "salt-alpha") !=
          TelemetryManager::hash_device_id(uuid, "salt-beta"));
    CHECK(TelemetryManager::hash_device_id("aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee", "shared-salt") !=
          TelemetryManager::hash_device_id("11111111-2222-4333-8444-555555555555", "shared-salt"));
    CHECK(std::regex_match(TelemetryManager::hash_device_id("", ""), hex64));
}

// ============================================================================
// Event Queue [telemetry][queue]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: enqueue, snapshot and clear", "[telemetry][queue]") {
    auto& tm = TelemetryManager::instance();
    REQUIRE(tm.queue_size() == 0);
    REQUIRE(tm.get_queue_snapshot().is_array());
    REQUIRE(tm.get_queue_snapshot().empty());

    tm.set_enabled(true);
    tm.record_session();
    REQUIRE(tm.queue_size() == 1);

    // The snapshot is a copy: later events do not reach it
    auto snapshot = tm.get_queue_snapshot();
    tm.record_session();
    CHECK(snapshot.size() == 1);
    REQUIRE(tm.queue_size() == 2);

    tm.clear_queue();
    CHECK(tm.queue_size() == 0);
    CHECK(tm.get_queue_snapshot().empty());
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "A mock printer records nothing, and the user's choice is still saved",
                 "[telemetry][queue]") {
    auto& tm = TelemetryManager::instance();
    RuntimeConfig* rc = get_runtime_config();
    struct TestModeGuard {
        RuntimeConfig* rc;
        bool prev_test = rc->test_mode;
        bool prev_real = rc->use_real_moonraker;
        ~TestModeGuard() {
            rc->test_mode = prev_test;
            rc->use_real_moonraker = prev_real;
        }
    } guard{rc};

    rc->test_mode = true;
    rc->use_real_moonraker = false;
    tm.set_enabled(true);
    tm.record_session();
    CHECK_FALSE(tm.is_enabled());
    CHECK(tm.queue_size() == 0);
    CHECK(Config::get_instance()->get<bool>("/telemetry_enabled", false));

    // --test against a real Moonraker reports that real printer.
    rc->use_real_moonraker = true;
    tm.set_enabled(true);
    tm.record_session();
    CHECK(tm.is_enabled());
    CHECK(tm.queue_size() == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "A mock printer loads an opted-in install as inactive at init",
                 "[telemetry][queue]") {
    auto& tm = TelemetryManager::instance();
    RuntimeConfig* rc = get_runtime_config();
    auto* cfg = Config::get_instance();
    struct Restore {
        RuntimeConfig* rc;
        Config* cfg;
        bool prev_test = rc->test_mode;
        bool prev_real = rc->use_real_moonraker;
        ~Restore() {
            rc->test_mode = prev_test;
            rc->use_real_moonraker = prev_real;
            cfg->set<bool>("/telemetry_enabled", false);
        }
    } restore{rc, cfg};

    cfg->set<bool>("/telemetry_enabled", true);
    rc->test_mode = true;
    rc->use_real_moonraker = false;
    tm.shutdown();
    tm.init(temp_dir().string());
    tm.record_session();
    CHECK_FALSE(tm.is_enabled());
    CHECK(tm.queue_size() == 0);
    CHECK(cfg->get<bool>("/telemetry_enabled", false));

    // --test against a real Moonraker loads the opt-in as made.
    rc->use_real_moonraker = true;
    tm.shutdown();
    tm.init(temp_dir().string());
    CHECK(tm.is_enabled());
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: respects max capacity and drops oldest",
                 "[telemetry][queue]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // Fill the queue to max capacity
    for (size_t i = 0; i < TelemetryManager::kMaxQueueSize; ++i) {
        tm.record_session();
    }
    REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);

    // Record one more - should drop the oldest
    tm.record_print_outcome("completed", 600, 10, 1500.0f, "PLA", 210, 60);
    REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);

    // The newest event should be the print outcome, not a session event
    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.is_array());
    auto last_event = snapshot.back();
    REQUIRE(last_event["event"] == "print_outcome");
}

// ============================================================================
// Session Event Schema [telemetry][session]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Session event: envelope, app and host fields, no PII",
                 "[telemetry][session]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // Two sessions: the zip probe is cached per process, and caching must not
    // make zip_tool a first-session-only field.
    tm.record_session();
    tm.record_session();
    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 2);

    const std::set<std::string> zip_tools{"unzip", "python", "none"};
    for (const auto& event : snapshot) {
        CHECK(event["event"] == "session");
        CHECK(event["schema_version"].is_number_integer());
        REQUIRE(event["device_id"].is_string());
        // ISO 8601: YYYY-MM-DDTHH:MM:SS...
        const std::string timestamp = event["timestamp"];
        CHECK(timestamp.size() >= 19);
        CHECK(timestamp.find('T') != std::string::npos);

        CHECK(event["app"]["version"].is_string());
        CHECK(event["app"]["platform"].is_string());
        // Gates the .tar.gz retirement (#993); present even with no DisplayManager
        const std::string zip_tool = event["app"]["zip_tool"];
        INFO("zip_tool was: " << zip_tool);
        CHECK(zip_tools.count(zip_tool) == 1);
        // From helix::is_moonraker_on_same_host, independent of any connection
        const std::string locality = event["host"]["screen_locality"];
        INFO("screen_locality was: " << locality);
        CHECK((locality == "local" || locality == "remote"));

        for (const char* pii : {"ip", "ip_address", "hostname", "username", "mac_address",
                                "filename", "serial_number", "email", "ssid"}) {
            INFO("PII field: " << pii);
            CHECK_FALSE(event.contains(pii));
        }
        // The device id is a hash, not the raw UUID
        const std::regex uuid_regex(
            "^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$");
        CHECK_FALSE(std::regex_match(event["device_id"].get<std::string>(), uuid_regex));
    }
    CHECK(snapshot[0]["app"]["zip_tool"] == snapshot[1]["app"]["zip_tool"]);

    const auto& event = snapshot[0];
    CHECK(event["schema_version"] == TelemetryManager::kSchemaVersion);
    const std::string theme = event["app"]["theme"];
    CHECK((theme == "dark" || theme == "light"));
    CHECK_FALSE(event["app"]["locale"].get<std::string>().empty());
    // host is present without a printer and always names the architecture
    CHECK_FALSE(event["host"]["arch"].get<std::string>().empty());
    // A test printer may report no features: absent, or an array of strings
    CHECK((!event.contains("features") ||
           (event["features"].is_array() &&
            std::all_of(event["features"].begin(), event["features"].end(),
                        [](const json& f) { return f.is_string(); }))));
    // No PII key at any depth, printer/features/host included
    const std::string dumped = event.dump();
    for (const char* key : {"\"hostname\"", "\"ip\"", "\"mac_address\"", "\"username\"",
                            "\"serial_number\"", "\"email\"", "\"ssid\""}) {
        INFO("key: " << key);
        CHECK(dumped.find(key) == std::string::npos);
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "Session event: app.board is the resolved board",
                 "[telemetry][session]") {
    helix::test::ScopedBoard board(helix::board::Board::Creator5Pro);
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session();
    auto event = tm.get_queue_snapshot()[0];

    CHECK(event["app"]["board"] == "creator5-pro");
    CHECK(event["app"]["platform"] == helix::platform::current_key());
}

// ============================================================================
// Print Outcome Event Schema [telemetry][print_outcome]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Print outcome event: carries the job's figures, no file",
                 "[telemetry][print_outcome]") {
    struct Row {
        const char* outcome;
        int duration;
        int phases;
        float filament_mm;
        const char* type;
        int nozzle;
        int bed;
    };
    const Row rows[] = {
        {"completed", 7200, 10, 3200.5f, "ABS", 250, 110},
        {"failed", 1800, 5, 800.0f, "PETG", 240, 80},
        {"cancelled", 900, 3, 150.0f, "PLA", 200, 55},
        // A multi-tool job lists every material; a job with none reports ""
        {"success", 600, 5, 3100.0f, "ABS;PLA", 200, 60},
        {"success", 3600, 10, 0.0f, "", 210, 60},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.outcome << " " << r.type) {
            auto& tm = TelemetryManager::instance();
            tm.set_enabled(true);
            tm.record_print_outcome(r.outcome, r.duration, r.phases, r.filament_mm, r.type,
                                    r.nozzle, r.bed);
            auto snapshot = tm.get_queue_snapshot();
            REQUIRE(snapshot.size() == 1);
            const auto& event = snapshot[0];

            CHECK(event["event"] == "print_outcome");
            CHECK(event.contains("schema_version"));
            CHECK(event.contains("device_id"));
            CHECK(event.contains("timestamp"));
            CHECK(event["outcome"] == r.outcome);
            CHECK(event["duration_sec"] == r.duration);
            CHECK(event["phases_completed"] == r.phases);
            CHECK(event["filament_used_mm"].get<float>() == Catch::Approx(r.filament_mm));
            CHECK(event["filament_type"] == r.type);
            CHECK(event["nozzle_temp"] == r.nozzle);
            CHECK(event["bed_temp"] == r.bed);
            for (const char* leak :
                 {"filename", "file", "filepath", "gcode", "gcode_file", "path"}) {
                INFO("field: " << leak);
                CHECK_FALSE(event.contains(leak));
            }
        }
    }
}

namespace {

json last_print_outcome(TelemetryManager& tm) {
    json found;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "print_outcome") {
            found = e;
        }
    }
    return found;
}

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome observer reports the highest targets of the job, not the "
                 "cooled-down ones at its end",
                 "[telemetry][print_outcome]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto* job = state.print_state().get_print_state_enum_subject();
    auto* nozzle = state.temperature_state().get_active_extruder_target_subject();
    auto* bed = state.temperature_state().get_bed_target_subject();
    auto set_job = [&](PrintJobState s) { lv_subject_set_int(job, static_cast<int>(s)); };

    {
        auto guards = tm.init_print_outcome_observer();

        // Targets left over from before the job do not count toward it.
        lv_subject_set_int(nozzle, 2800);
        lv_subject_set_int(bed, 1100);
        lv_subject_set_int(nozzle, 0);
        lv_subject_set_int(bed, 0);

        set_job(PrintJobState::PRINTING);
        lv_subject_set_int(bed, 600);
        lv_subject_set_int(nozzle, 1500); // probing temperature
        lv_subject_set_int(nozzle, 2150);
        lv_subject_set_int(nozzle, 2050);
        // End gcode turns the heaters off before the printer reports the end.
        lv_subject_set_int(nozzle, 0);
        lv_subject_set_int(bed, 0);
        set_job(PrintJobState::COMPLETE);

        auto first = last_print_outcome(tm);
        REQUIRE(first.is_object());
        CHECK(first["nozzle_temp"] == 215);
        CHECK(first["bed_temp"] == 60);

        // The next job starts from nothing: its cooler targets are its own.
        set_job(PrintJobState::STANDBY);
        set_job(PrintJobState::PRINTING);
        lv_subject_set_int(nozzle, 2000);
        lv_subject_set_int(bed, 500);
        set_job(PrintJobState::CANCELLED);

        auto second = last_print_outcome(tm);
        CHECK(second["nozzle_temp"] == 200);
        CHECK(second["bed_temp"] == 50);
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome observer asks for metadata only when the job names a file",
                 "[telemetry][print_outcome]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api(client, state);
    ScopedMoonrakerApi installed(&api);

    auto* job = state.print_state().get_print_state_enum_subject();
    auto start_job = [&](const char* name) {
        lv_subject_set_int(job, static_cast<int>(PrintJobState::STANDBY));
        lv_subject_set_string(state.print_state().get_print_filename_subject(), name);
        lv_subject_set_int(job, static_cast<int>(PrintJobState::PRINTING));
    };
    {
        auto guards = tm.init_print_outcome_observer();
        lv_subject_set_int(job, static_cast<int>(PrintJobState::STANDBY));

        // Kalico's PRINT_PA_TOWER: a job with no file behind it.
        start_job("PA tower");
        CHECK(client.rpc_count("server.files.metadata") == 0);

        start_job("PA tower v2.gcode");
        CHECK(client.rpc_count("server.files.metadata") == 1);
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome observer says how far the job got, who canceled it and why "
                 "it failed",
                 "[telemetry][print_outcome]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto* job = state.print_state().get_print_state_enum_subject();
    auto* progress = state.print_state().get_print_progress_subject();
    auto* message = state.print_state().get_print_message_subject();
    lv_subject_set_int(state.network_state().get_klippy_state_subject(),
                       static_cast<int>(KlippyState::READY));
    auto set_job = [&](PrintJobState s) { lv_subject_set_int(job, static_cast<int>(s)); };
    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api(client, state);
    ScopedMoonrakerApi installed(&api);
    auto cancel_from_screen = [&]() {
        api.job().cancel_print([] {}, [](const MoonrakerError&) {});
    };

    {
        auto guards = tm.init_print_outcome_observer();

        // A cancel from elsewhere, after the cancel macro reset the file position.
        set_job(PrintJobState::PRINTING);
        lv_subject_set_int(progress, 37);
        lv_subject_set_int(progress, 0);
        set_job(PrintJobState::CANCELLED);
        auto external = last_print_outcome(tm);
        CHECK(external["progress_pct"] == 37);
        CHECK(external["cancel_origin"] == "external");
        CHECK(external["failure_class"] == "none");

        // A cancel the screen sent.
        set_job(PrintJobState::STANDBY);
        set_job(PrintJobState::PRINTING);
        lv_subject_set_int(progress, 12);
        cancel_from_screen();
        set_job(PrintJobState::CANCELLED);
        auto in_app = last_print_outcome(tm);
        CHECK(in_app["progress_pct"] == 12);
        CHECK(in_app["cancel_origin"] == "in_app");

        // A cancel the screen sent as a CANCEL_PRINT macro.
        set_job(PrintJobState::STANDBY);
        set_job(PrintJobState::PRINTING);
        tm.notify_print_cancel_requested();
        set_job(PrintJobState::CANCELLED);
        CHECK(last_print_outcome(tm)["cancel_origin"] == "in_app");

        // A cancel asked for before a job started is not that job's.
        set_job(PrintJobState::STANDBY);
        cancel_from_screen();
        set_job(PrintJobState::PRINTING);
        set_job(PrintJobState::CANCELLED);
        CHECK(last_print_outcome(tm)["cancel_origin"] == "external");

        // A failure says why, as a class and never in Klipper's words.
        set_job(PrintJobState::STANDBY);
        set_job(PrintJobState::PRINTING);
        lv_subject_set_int(progress, 80);
        lv_subject_set_string(message, "Heater extruder not heating at expected rate");
        set_job(PrintJobState::ERROR);
        auto failed = last_print_outcome(tm);
        CHECK(failed["failure_class"] == "thermal_runaway");
        CHECK_FALSE(failed.contains("cancel_origin"));
        CHECK(failed.dump().find("Heater") == std::string::npos);

        // A finished job reports neither.
        lv_subject_set_string(message, "");
        set_job(PrintJobState::STANDBY);
        set_job(PrintJobState::PRINTING);
        lv_subject_set_int(progress, 100);
        set_job(PrintJobState::COMPLETE);
        auto done = last_print_outcome(tm);
        CHECK(done["progress_pct"] == 100);
        CHECK_FALSE(done.contains("cancel_origin"));
        CHECK_FALSE(done.contains("failure_class"));
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome falls back to the loaded lane's material when the file names "
                 "none",
                 "[telemetry][print_outcome]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto* job = state.print_state().get_print_state_enum_subject();
    auto set_job = [&](PrintJobState s) { lv_subject_set_int(job, static_cast<int>(s)); };

    {
        helix::test::ScopedMockAms ams({{0xFF0000, "PETG"}});
        auto guards = tm.init_print_outcome_observer();
        set_job(PrintJobState::PRINTING);
        set_job(PrintJobState::COMPLETE);
        CHECK(last_print_outcome(tm)["filament_type"] == "PETG");

        // The lane printed from outranks what is loaded when the job ends: end
        // gcode may have unloaded it and loaded another.
        set_job(PrintJobState::STANDBY);
        set_job(PrintJobState::PRINTING);
        ams.load(0, 0x00FF00, "ABS", helix::SlotStatus::LOADED);
        set_job(PrintJobState::COMPLETE);
        CHECK(last_print_outcome(tm)["filament_type"] == "PETG");
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome observer registered mid-job keeps nothing from the job before it",
                 "[telemetry][print_outcome]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto* job = state.print_state().get_print_state_enum_subject();
    auto* progress = state.print_state().get_print_progress_subject();
    auto set_job = [&](PrintJobState s) { lv_subject_set_int(job, static_cast<int>(s)); };

    {
        helix::test::ScopedMockAms ams({{0xFF0000, "PETG"}});
        {
            auto guards = tm.init_print_outcome_observer();
            set_job(PrintJobState::PRINTING);
            lv_subject_set_int(progress, 90);
        }
        // Another job is running when the observer comes back (a reconnect or
        // printer switch), so it sees no start of a job to reset on.
        lv_subject_set_int(progress, 10);
        ams.load(0, 0x00FF00, "ABS", helix::SlotStatus::LOADED);
        {
            auto guards = tm.init_print_outcome_observer();
            lv_subject_set_int(progress, 20);
            set_job(PrintJobState::CANCELLED);
            auto outcome = last_print_outcome(tm);
            REQUIRE(outcome.is_object());
            CHECK(outcome["progress_pct"] == 20);
            CHECK(outcome["filament_type"] == "ABS");
        }
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome never sends a material type only the user defined",
                 "[telemetry][print_outcome]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto* job = state.print_state().get_print_state_enum_subject();
    auto set_job = [&](PrintJobState s) { lv_subject_set_int(job, static_cast<int>(s)); };

    write_file("user_types.json", R"({"types": [{"name": "Bobs Garage Blend", "nozzle_min": 210,
                                                 "nozzle_max": 230, "bed": 60}]})");
    filament::load_materials_from("assets/filaments.json",
                                  (temp_dir() / "user_types.json").string());
    REQUIRE(filament::find_material("Bobs Garage Blend"));
    {
        helix::test::ScopedMockAms ams({{0xFF0000, "Bobs Garage Blend"}});
        auto guards = tm.init_print_outcome_observer();
        set_job(PrintJobState::PRINTING);
        set_job(PrintJobState::COMPLETE);
        auto outcome = last_print_outcome(tm);
        REQUIRE(outcome.is_object());
        CHECK(outcome["filament_type"] == "");
    }
    filament::reload_materials();
    PrinterStateTestAccess::reset(state);
}

// ============================================================================
// filament_op [telemetry][filament_op]
// ============================================================================

namespace {

std::vector<json> events_named(TelemetryManager& tm, const std::string& name) {
    std::vector<json> out;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == name) {
            out.push_back(e);
        }
    }
    return out;
}

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture, "filament_op event carries fixed tokens only",
                 "[telemetry][filament_op]") {
    using namespace helix::telemetry;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.record_filament_op("afc", FilamentOp::ToolChange, FilamentOpOutcome::Failed,
                          FilamentOpError::Hub, 75, true);
    auto events = events_named(tm, "filament_op");
    REQUIRE(events.size() == 1);
    const auto& e = events[0];
    CHECK(e["backend"] == "afc");
    CHECK(e["op"] == "tool_change");
    CHECK(e["outcome"] == "failed");
    CHECK(e["error_class"] == "hub");
    CHECK(e["duration_bucket"] == "1-2min");
    CHECK(e["during_print"] == true);
    CHECK(e["count"] == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "filament_op pools repeats into counted tallies so nothing floods or is lost",
                 "[telemetry][filament_op]") {
    using namespace helix::telemetry;
    using namespace std::chrono_literals;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto fail = [&](FilamentOpError error) {
        tm.record_filament_op("ace", FilamentOp::Load, FilamentOpOutcome::Failed, error, 20, false);
    };
    auto total = [&]() {
        int64_t n = 0;
        for (const auto& e : events_named(tm, "filament_op")) {
            n += e["count"].get<int64_t>();
        }
        return n;
    };

    // A failure is queued at once; the same failure repeating is pooled.
    for (int i = 0; i < 20; ++i) {
        fail(FilamentOpError::Jam);
    }
    CHECK(events_named(tm, "filament_op").size() == 1);
    // A different failure is its own.
    fail(FilamentOpError::Hub);
    CHECK(events_named(tm, "filament_op").size() == 2);
    // After the interval the next one is queued and carries the repeats pooled since.
    TelemetryManagerTestAccess::advance_clock(tm, 5min);
    fail(FilamentOpError::Jam);
    auto events = events_named(tm, "filament_op");
    REQUIRE(events.size() == 3);
    CHECK(events[2]["count"] == 20);
    CHECK(total() == 22);

    // A long multicolor print: every success counted, in one pooled row.
    tm.clear_queue();
    for (int i = 0; i < 600; ++i) {
        tm.record_filament_op("ace", FilamentOp::ToolChange, FilamentOpOutcome::Succeeded,
                              FilamentOpError::NoError, 20, true);
    }
    CHECK(events_named(tm, "filament_op").empty());
    tm.flush_filament_ops();
    events = events_named(tm, "filament_op");
    REQUIRE(events.size() == 1);
    CHECK(events[0]["count"] == 600);
    CHECK(events[0]["outcome"] == "success");
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "filament_op observer records the filament system's operations",
                 "[telemetry][filament_op]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    {
        helix::test::ScopedMockAms ams(2);
        auto guards = tm.init_filament_op_observer();
        auto& ams_state = helix::AmsState::instance();
        ams_state.set_action(helix::AmsAction::UNLOADING);
        ams_state.set_action(helix::AmsAction::LOADING);
        ams_state.set_action(helix::AmsAction::IDLE);
        CHECK(events_named(tm, "filament_op").empty()); // successes are pooled
        tm.flush_filament_ops();
        auto events = events_named(tm, "filament_op");
        REQUIRE(events.size() == 1);
        CHECK(events[0]["op"] == "tool_change");
        CHECK(events[0]["outcome"] == "success");
        CHECK(events[0]["error_class"] == "none");
        CHECK(events[0]["during_print"] == false);

        ams_state.set_action(helix::AmsAction::LOADING);
        tm.notify_filament_op_cancel_requested();
        ams_state.set_action(helix::AmsAction::IDLE);
        events = events_named(tm, "filament_op");
        REQUIRE(events.size() == 2);
        CHECK(events[1]["outcome"] == "aborted");

        // A failure is classed by the fault's cause, not the operation's line.
        ams_state.set_action(helix::AmsAction::LOADING);
        state.print_state().set_last_gcode_error("Filament jam detected in lane 1",
                                                 helix::wall_now_s());
        ams_state.set_action(helix::AmsAction::ERROR);
        events = events_named(tm, "filament_op");
        REQUIRE(events.size() == 3);
        CHECK(events[2]["outcome"] == "failed");
        CHECK(events[2]["error_class"] == "jam");

        // The filament panel's Abort ends the running operation as aborted.
        ams_state.set_action(helix::AmsAction::IDLE);
        ams_state.set_action(helix::AmsAction::LOADING);
        helix::ui::abort_ams_operation();
        ams_state.set_action(helix::AmsAction::IDLE);
        tm.flush_filament_ops(); // a repeat of the abort above is pooled
        events = events_named(tm, "filament_op");
        REQUIRE(events.size() == 4);
        CHECK(events[3]["outcome"] == "aborted");
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "filament_op pool is sent by the snapshot and at shutdown, and dropped with "
                 "the queue or when telemetry is turned off",
                 "[telemetry][filament_op]") {
    using namespace helix::telemetry;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto succeed = [&]() {
        tm.record_filament_op("ace", FilamentOp::Load, FilamentOpOutcome::Succeeded,
                              FilamentOpError::NoError, 20, false);
    };
    auto pooled_sent = [&]() {
        tm.flush_filament_ops();
        return events_named(tm, "filament_op").size();
    };

    SECTION("the periodic snapshot queues the pool") {
        succeed();
        tm.fire_periodic_snapshot();
        auto events = events_named(tm, "filament_op");
        REQUIRE(events.size() == 1);
        CHECK(events[0]["count"] == 1);
    }
    SECTION("shutdown queues the pool before saving the queue") {
        succeed();
        tm.shutdown();
        tm.init(temp_dir().string());
        CHECK(events_named(tm, "filament_op").size() == 1);
    }
    SECTION("turning telemetry off drops what was pooled while it was on") {
        succeed();
        tm.set_enabled(false);
        tm.set_enabled(true);
        CHECK(pooled_sent() == 0);
    }
    SECTION("clearing the queue drops the pool too") {
        succeed();
        tm.clear_queue();
        CHECK(pooled_sent() == 0);
    }
    SECTION("a new session forgets the last one's failures") {
        auto fail = [&]() {
            tm.record_filament_op("ercf", FilamentOp::Unload, FilamentOpOutcome::Failed,
                                  FilamentOpError::Jam, 20, false);
        };
        fail();
        REQUIRE(events_named(tm, "filament_op").size() == 1);
        tm.shutdown();
        tm.init(temp_dir().string());
        tm.set_enabled(true);
        tm.clear_queue();
        // Inside the repeat interval, but the first failure of this session.
        fail();
        CHECK(events_named(tm, "filament_op").size() == 1);
    }
}

// ============================================================================
// Enable/Disable Toggle [telemetry][toggle]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Toggle: recording follows the enabled flag",
                 "[telemetry][toggle]") {
    auto& tm = TelemetryManager::instance();
    REQUIRE_FALSE(tm.is_enabled()); // the fixture's default

    tm.record_session();
    tm.record_print_outcome("completed", 3600, 10, 2500.0f, "PLA", 215, 60);
    REQUIRE(tm.queue_size() == 0);

    tm.set_enabled(true);
    REQUIRE(tm.is_enabled());
    tm.record_session();
    tm.record_print_outcome("completed", 1000, 5, 500.0f, "PLA", 200, 60);
    REQUIRE(tm.queue_size() == 2);

    // Disabling keeps what is queued and stops new events; re-enabling resumes
    tm.set_enabled(false);
    REQUIRE(tm.queue_size() == 2);
    tm.record_session();
    REQUIRE(tm.queue_size() == 2);
    tm.set_enabled(true);
    tm.record_session();
    REQUIRE(tm.queue_size() == 3);
}

// ============================================================================
// Queue File Round-Trip (Persistence) [telemetry][persistence]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Persistence: the queue file round-trips the queue",
                 "[telemetry][persistence]") {
    auto& tm = TelemetryManager::instance();

    SECTION("an empty queue reads back empty") {
        tm.save_queue();
        tm.load_queue();
        REQUIRE(tm.queue_size() == 0);
        REQUIRE(tm.get_queue_snapshot().is_array());
    }

    SECTION("events survive several save/load cycles in order") {
        tm.set_enabled(true);
        tm.record_session();
        tm.save_queue();
        tm.clear_queue();
        tm.load_queue();
        REQUIRE(tm.queue_size() == 1);

        tm.record_print_outcome("completed", 600, 5, 300.0f, "PETG", 230, 70);
        const auto before = tm.get_queue_snapshot();
        tm.save_queue();
        tm.clear_queue();
        tm.load_queue();
        REQUIRE(tm.get_queue_snapshot() == before);
        CHECK(before[0]["event"] == "session");
        CHECK(before[1]["event"] == "print_outcome");

        // What sits on disk is a plain JSON array of those events
        bool found = false;
        for (auto& entry : fs::recursive_directory_iterator(temp_dir_)) {
            if (entry.path().extension() != ".json") {
                continue;
            }
            std::ifstream ifs(entry.path());
            auto parsed = json::parse(ifs, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_array()) {
                found = true;
                CHECK(parsed.size() == 2);
            }
        }
        CHECK(found);
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "Persistence: load from missing file produces empty queue",
                 "[telemetry][persistence]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // Add an event so queue is non-empty
    tm.record_session();
    REQUIRE(tm.queue_size() == 1);

    // Load from a config dir that has no queue file - should reset to empty
    // (Re-init with a fresh empty dir to simulate missing file)
    auto empty_dir = fs::temp_directory_path() /
                     ("helix_telemetry_empty_" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(empty_dir);

    tm.shutdown();
    tm.init(empty_dir.string());
    tm.load_queue();

    REQUIRE(tm.queue_size() == 0);

    // Cleanup
    std::error_code ec;
    fs::remove_all(empty_dir, ec);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Persistence: load from corrupt file produces empty queue (graceful degradation)",
                 "[telemetry][persistence]") {
    auto& tm = TelemetryManager::instance();

    // Write corrupt data to the queue file location
    write_file("telemetry_queue.json", "{{not valid json at all!!!");

    // Loading should not crash and should produce empty queue
    tm.load_queue();
    REQUIRE(tm.queue_size() == 0);
}

// ============================================================================
// Queue size, drain capacity and retry spacing [telemetry][send][1476]
// ============================================================================

TEST_CASE("Drain: a send window keeps up with the unattended producers",
          "[telemetry][queue][send][1476]") {
    REQUIRE(TelemetryManager::kMaxQueueSize == 100);

    // A window that cannot clear a full queue leaves it saturated, and
    // enqueue_event() then discards the oldest events unsent.
    CHECK(TelemetryManager::kMaxBatchesPerSend * TelemetryManager::kMaxBatchSize >=
          TelemetryManager::kMaxQueueSize);

    // record_memory_snapshot("hourly") fires from the auto-send timer: one event
    // an hour with nobody at the device, more than one batch per kSendInterval
    // can carry. The batch bound is what covers that rate.
    constexpr int hourly_events_per_send_interval =
        static_cast<int>(TelemetryManager::kSendInterval.count());
    CHECK(hourly_events_per_send_interval > static_cast<int>(TelemetryManager::kMaxBatchSize));
    CHECK(static_cast<int>(TelemetryManager::kMaxBatchesPerSend * TelemetryManager::kMaxBatchSize) >
          hourly_events_per_send_interval);

    // With nobody touching the device the periodic timers are the whole producer
    // set; a budget above kMaxQueueSize is what gets discarded unsent every day.
    CHECK(TelemetryManager::kUnattendedEventsPerSendWindow <= TelemetryManager::kMaxQueueSize);
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: a day of unattended production survives to the send",
                 "[telemetry][send][1476]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // The hourly memory snapshot is one of the producers the budget counts, so
    // enqueueing the whole budget through it reproduces a day's worth of
    // unattended enqueue pressure without waiting on the timers.
    for (size_t i = 0; i < TelemetryManager::kUnattendedEventsPerSendWindow; ++i) {
        tm.record_memory_snapshot("hourly");
    }

    REQUIRE(tm.queue_size() == TelemetryManager::kUnattendedEventsPerSendWindow);
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: a discarded event is counted, not silent",
                 "[telemetry][send][1476]") {
    // A queue at kMaxQueueSize looks the same whether it just filled or has
    // been shedding events for hours, so the count is the only thing that can
    // tell the next batch's window is incomplete.
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    for (size_t i = 0; i < TelemetryManager::kMaxQueueSize; ++i) {
        tm.record_session();
    }
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);

    tm.record_session();
    REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 1);

    // The count covers the span since the last batch reached the server, so a
    // batch that lands starts a fresh window rather than carrying the old
    // shortfall into every send that follows.
    tm.remove_sent_events(TelemetryManager::kMaxBatchSize);
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: a purge ends the window the drop count describes",
                 "[telemetry][send][1476]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    for (size_t i = 0; i < TelemetryManager::kMaxQueueSize + 1; ++i) {
        tm.record_session();
    }
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 1);

    // clear_queue() is the opt-out purge. Nothing it discards belongs to a
    // batch anyone will send, so the shortfall it leaves is not one to report
    // against the first batch of the next opt-in.
    tm.clear_queue();
    REQUIRE(tm.queue_size() == 0);
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);
}

TEST_CASE("Send delay: retries back off from hours to a seven-day ceiling",
          "[telemetry][send][1476]") {
    using TM = TelemetryManager;
    // A healthy sender (backoff 1) keeps the daily cadence.
    CHECK(TM::next_attempt_delay(1) == TM::kSendInterval);
    // A first failure retries sooner, so a momentary outage does not leave the
    // queue filling for a day.
    CHECK(TM::next_attempt_delay(2) < TM::kSendInterval);
    CHECK(TM::next_attempt_delay(2) < TM::next_attempt_delay(4));
    CHECK(TM::next_attempt_delay(4) < TM::next_attempt_delay(64));
    // A printer that never reaches the endpoint must not try MORE often than a
    // healthy one: each attempt is a thread, a DNS lookup and a 30s timeout.
    // kRetryInterval is the base, so the multiplier climbs to a full week.
    CHECK(TM::next_attempt_delay(TM::kMaxBackoffMultiplier) >= TM::kSendInterval);
    CHECK(TM::next_attempt_delay(TM::kMaxBackoffMultiplier) == std::chrono::hours{24 * 7});
    CHECK(TM::next_attempt_delay(100000) <= std::chrono::hours{24 * 7});
}

// try_send() has to actually consult next_attempt_delay(). Pinning the helper
// alone leaves the call site free to keep its own spacing rule, so these drive
// the gate: it stamps last_send_time_ when it passes and leaves it when it
// skips, which is the only outward sign of the decision.

TEST_CASE_METHOD(TelemetryTestFixture, "Send window: a backed-off sender retries within hours",
                 "[telemetry][send][1476]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.record_session();
    REQUIRE(tm.queue_size() > 0); // an empty queue returns before the gate

    // The previous attempt failed (backoff 2) three hours ago. Spaced off
    // kRetryInterval that is a 2h wait, so this attempt is due.
    const auto three_hours_ago = std::chrono::steady_clock::now() - std::chrono::hours{3};
    TelemetryManagerTestAccess::set_last_send_time(tm, three_hours_ago);
    TelemetryManagerTestAccess::set_backoff(tm, 2);

    tm.try_send();

    REQUIRE(TelemetryManagerTestAccess::last_send_time(tm) > three_hours_ago);
}

TEST_CASE_METHOD(TelemetryTestFixture, "Send window: a healthy sender still waits the full day",
                 "[telemetry][send][1476]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.record_session();
    REQUIRE(tm.queue_size() > 0);

    // Backoff 1 means the last send succeeded, so the 24h cadence applies and
    // three hours is not yet due. Without this the shorter retry spacing could
    // widen to every send and quietly become an hourly upload.
    // steady_clock counts from boot, so a stamp older than the box is a
    // negative time point and try_send() reads it as never sent. Age the stamp
    // three hours, or just inside uptime, whichever is shorter: both sit
    // inside the 24 h cadence this case is about.
    const auto now = std::chrono::steady_clock::now();
    const auto age = std::min<std::chrono::steady_clock::duration>(
        std::chrono::hours{3}, now.time_since_epoch() - std::chrono::seconds{1});
    REQUIRE(age.count() > 0);
    const auto earlier = now - age;
    TelemetryManagerTestAccess::set_last_send_time(tm, earlier);
    TelemetryManagerTestAccess::set_backoff(tm, 1);

    tm.try_send();

    REQUIRE(TelemetryManagerTestAccess::last_send_time(tm) == earlier);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Send window: the gate reads the elapsed time, not the clock's sign",
                 "[telemetry][send][1476]") {
    // steady_clock's epoch is boot, so on a machine up less than the stamp's
    // age a perfectly ordinary "sent a while ago" time point is negative.
    // Deciding "never sent" from that sign would let the gate pass on every
    // try_send() a freshly booted device makes, which is the opposite of the
    // spacing the window exists to keep. Half a send interval is under the
    // healthy cadence on any uptime, and is negative on a young clock, so this
    // exercises the sentinel wherever it is exercisable.
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.record_session();
    REQUIRE(tm.queue_size() > 0);

    const auto half_a_window =
        std::chrono::steady_clock::now() - (TelemetryManager::kSendInterval / 2);
    TelemetryManagerTestAccess::set_last_send_time(tm, half_a_window);
    TelemetryManagerTestAccess::set_backoff(tm, 1);

    tm.try_send();

    REQUIRE(TelemetryManagerTestAccess::last_send_time(tm) == half_a_window);
}

// ============================================================================
// Device ID consistency across events [telemetry][hash]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Device ID: consistent across session and print outcome events",
                 "[telemetry][hash]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session();
    tm.record_print_outcome("completed", 600, 5, 300.0f, "PLA", 200, 60);

    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 2);

    // Both events should use the same anonymized device ID
    std::string id1 = snapshot[0]["device_id"];
    std::string id2 = snapshot[1]["device_id"];
    REQUIRE(id1 == id2);

    // And the device ID should be a hash (64 hex chars), not a UUID
    REQUIRE(id1.size() == 64);
    std::regex hex_regex("^[0-9a-f]{64}$");
    REQUIRE(std::regex_match(id1, hex_regex));
}

// ============================================================================
// Transmission [telemetry][transmission]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Transmission: try_send leaves the queue alone with nothing to do",
                 "[telemetry][transmission]") {
    auto& tm = TelemetryManager::instance();

    SECTION("telemetry disabled") {
        tm.set_enabled(true);
        tm.record_session();
        tm.set_enabled(false);
        tm.try_send();
        REQUIRE(tm.queue_size() == 1);
    }
    SECTION("an empty queue") {
        tm.set_enabled(true);
        tm.try_send();
        REQUIRE(tm.queue_size() == 0);
    }
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Transmission: build_batch copies up to kMaxBatchSize events",
                 "[telemetry][transmission]") {
    auto& tm = TelemetryManager::instance();
    REQUIRE(tm.build_batch().is_array());
    REQUIRE(tm.build_batch().empty());

    tm.set_enabled(true);
    tm.record_session();
    tm.record_print_outcome("completed", 3600, 10, 2500.0f, "PLA", 215, 60);
    auto batch = tm.build_batch();
    REQUIRE(batch.size() == 2);
    REQUIRE(tm.queue_size() == 2); // building a batch leaves the queue intact
    for (const auto& event : batch) {
        CHECK(event.contains("schema_version"));
        CHECK(event.contains("device_id"));
        CHECK(event.contains("timestamp"));
    }
    CHECK(batch[0]["event"] == "session");
    CHECK(batch[1]["event"] == "print_outcome");

    while (tm.queue_size() < TelemetryManager::kMaxBatchSize + 10) {
        tm.record_session();
    }
    CHECK(tm.build_batch().size() == TelemetryManager::kMaxBatchSize);
}

TEST_CASE("Transmission: endpoint URL is HTTPS", "[telemetry][transmission]") {
    // Device telemetry must never leave over plaintext.
    const std::string url(TelemetryManager::kEndpointUrl);
    REQUIRE(url.find("https://") == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture, "Transmission: remove_sent_events drops from the front",
                 "[telemetry][transmission]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.record_session();
    tm.record_session();
    tm.record_print_outcome("completed", 600, 5, 300.0f, "PLA", 200, 60);
    tm.record_session();
    tm.record_session();
    REQUIRE(tm.queue_size() == 5);

    tm.remove_sent_events(0);
    REQUIRE(tm.queue_size() == 5);

    tm.remove_sent_events(3);
    REQUIRE(tm.queue_size() == 2);
    auto snapshot = tm.get_queue_snapshot();
    CHECK(snapshot[0]["event"] == "session");
    CHECK(snapshot[1]["event"] == "session");

    // More than the queue holds clears it
    tm.remove_sent_events(100);
    CHECK(tm.queue_size() == 0);
}

// ============================================================================
// Auto-send Scheduler [telemetry][scheduler]
// ============================================================================

/**
 * @brief TelemetryTestFixture plus a live LVGL, for the auto-send timers
 *
 * start_auto_send() returns early unless telemetry is enabled, and the timers
 * it then creates need LVGL running.
 *
 * The LVGL base is constructed first and destroyed last, so the composed
 * telemetry fixture's init/shutdown always runs against a live LVGL.
 */
class TelemetrySchedulerFixture : public LVGLTestFixture {
  public:
    ~TelemetrySchedulerFixture() override {
        TelemetryManager::instance().stop_auto_send();
    }

    /// Count the LVGL timers this TelemetryManager owns.
    ///
    /// Every telemetry timer passes `this` as its lv_timer user_data
    /// (auto-send, snapshot, frame-perf, settings-debounce),
    /// so keying on that ignores whatever else the suite has left armed and
    /// keeps the count independent of how many timers start_auto_send()
    /// happens to create.
    static int telemetry_timer_count() {
        return helix::test::armed_timer_count(&TelemetryManager::instance());
    }

  protected:
    [[nodiscard]] fs::path temp_dir() const {
        return telemetry_.temp_dir();
    }

  private:
    TelemetryTestFixture telemetry_;
};

TEST_CASE_METHOD(TelemetrySchedulerFixture,
                 "Scheduler: start_auto_send arms timers only when telemetry is enabled",
                 "[telemetry][scheduler]") {
    auto& tm = TelemetryManager::instance();
    REQUIRE(telemetry_timer_count() == 0);
    tm.stop_auto_send(); // a stop before any start is harmless
    REQUIRE(telemetry_timer_count() == 0);

    // Disabled: the !is_enabled() guard must arm nothing. Sending telemetry
    // from a user who opted out is the failure this pins.
    tm.set_enabled(false);
    tm.start_auto_send();
    REQUIRE(telemetry_timer_count() == 0);

    // Enabled: timers appear. (set_enabled(true) can arm them itself once
    // discovery is complete, which the start_auto_send() above just latched.)
    tm.set_enabled(true);
    tm.start_auto_send();
    const int armed = telemetry_timer_count();
    REQUIRE(armed > 0);

    // Idempotent: the `if (auto_send_timer_)` early return must not arm a
    // duplicate that stop_auto_send() would then leak.
    tm.start_auto_send();
    REQUIRE(telemetry_timer_count() == armed);

    tm.stop_auto_send();
    REQUIRE(telemetry_timer_count() == 0);

    // A second stop must see null pointers, not freed timers.
    tm.stop_auto_send();
    REQUIRE(telemetry_timer_count() == 0);
}

TEST_CASE_METHOD(TelemetrySchedulerFixture, "Scheduler: shutdown stops auto-send",
                 "[telemetry][scheduler]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.start_auto_send();
    REQUIRE(telemetry_timer_count() > 0);

    tm.shutdown();
    REQUIRE(telemetry_timer_count() == 0);

    // Re-init for fixture cleanup
    tm.init(temp_dir().string());
}

// ============================================================================
// Update Failed Event [telemetry][update]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Update failed event: envelope and the fields each failure carries",
                 "[telemetry][update]") {
    auto& tm = TelemetryManager::instance();

    SECTION("not recorded while telemetry is disabled") {
        tm.set_enabled(false);
        tm.record_update_failure("download_failed", "0.14.0", "pi");
        REQUIRE(tm.queue_size() == 0);
    }

    struct Row {
        const char* reason;
        const char* platform;
        int http_code; // -1: omitted
        int file_size;
        int exit_code;
    };
    const Row rows[] = {
        {"download_failed", "ad5m", -1, -1, -1},
        {"corrupt_download", "pi", 200, 1048576, -1},
        {"install_failed", "ad5m", -1, -1, 127},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.reason) {
            tm.set_enabled(true);
            tm.record_update_failure(r.reason, "0.14.0", r.platform, r.http_code, r.file_size,
                                     r.exit_code);
            REQUIRE(tm.queue_size() == 1);
            const auto event = tm.get_queue_snapshot()[0];

            CHECK(event["schema_version"] == TelemetryManager::kSchemaVersion);
            CHECK(event["event"] == "update_failed");
            CHECK(event.contains("device_id"));
            CHECK(event.contains("timestamp"));
            // version is the target; from_version and app_version the running build
            CHECK(event["from_version"] == HELIX_VERSION);
            CHECK(event["app_version"] == HELIX_VERSION);
            CHECK(event["reason"] == r.reason);
            CHECK(event["version"] == "0.14.0");
            CHECK(event["platform"] == r.platform);
            const std::pair<const char*, int> optional[] = {
                {"http_code", r.http_code}, {"file_size", r.file_size}, {"exit_code", r.exit_code}};
            for (const auto& [key, value] : optional) {
                INFO("field: " << key);
                if (value < 0) {
                    CHECK_FALSE(event.contains(key));
                } else {
                    CHECK(event[key] == value);
                }
            }
        }
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "Update failed event: carries the failure detail",
                 "[telemetry][update][1813]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    TelemetryManager::UpdateFailureDetail download;
    download.transfer_error = "tls_cert";
    download.transfer_code = 20;
    download.host = "releases.helixscreen.org";
    tm.record_update_failure("download_failed", "1.0.6", "k1", -1, -1, -1, download);

    TelemetryManager::UpdateFailureDetail install;
    install.install_detail = "[ERROR] Cannot write <path>";
    tm.record_update_failure("install_failed", "1.0.6", "k1", -1, -1, 1, install);

    tm.record_update_failure("download_failed", "1.0.6", "k1");

    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 3);
    CHECK(snapshot[0]["transfer_error"] == "tls_cert");
    CHECK(snapshot[0]["transfer_code"] == 20);
    CHECK(snapshot[0]["host"] == "releases.helixscreen.org");
    CHECK_FALSE(snapshot[0].contains("install_detail"));

    CHECK(snapshot[1]["install_detail"] == "[ERROR] Cannot write <path>");
    CHECK(snapshot[1]["exit_code"] == 1);
    CHECK_FALSE(snapshot[1].contains("transfer_error"));
    CHECK_FALSE(snapshot[1].contains("host"));

    for (const char* field : {"transfer_error", "transfer_code", "host", "install_detail"})
        CHECK_FALSE(snapshot[2].contains(field));
}

// ============================================================================
// Update Success Event [telemetry][update]
// ============================================================================

namespace {

/// The flag file the installer leaves for the next boot after an update.
const std::string kUpdateFlag = json{
    {"version", "0.14.0"},
    {"from_version", "0.13.4"},
    {"platform", "pi"},
    {"timestamp",
     "2026-02-26T12:00:00Z"}}.dump();

} // namespace

// check_previous_update() reports the update named by update_success.json and
// removes the file in every case, so a stale flag can never report twice.
TEST_CASE_METHOD(TelemetryTestFixture,
                 "Update success: the flag file is reported once, then removed",
                 "[telemetry][update]") {
    struct Row {
        const char* name;
        bool enabled;
        const char* flag; // nullptr: no flag file
        bool reported;
    };
    const Row rows[] = {
        {"a valid flag is reported", true, kUpdateFlag.c_str(), true},
        {"no flag file is a no-op", true, nullptr, false},
        {"telemetry off discards it", false, kUpdateFlag.c_str(), false},
        {"a malformed flag is discarded", true, "not valid json {{{{", false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto& tm = TelemetryManager::instance();
            tm.set_enabled(r.enabled);
            if (r.flag) {
                write_file("update_success.json", r.flag);
            }

            tm.check_previous_update();

            CHECK_FALSE(fs::exists(temp_dir() / "update_success.json"));
            if (!r.reported) {
                CHECK(tm.queue_size() == 0);
                continue;
            }
            REQUIRE(tm.queue_size() == 1);
            const auto event = tm.get_queue_snapshot()[0];
            CHECK(event["schema_version"] == TelemetryManager::kSchemaVersion);
            CHECK(event["event"] == "update_success");
            CHECK(event["version"] == "0.14.0");
            CHECK(event["from_version"] == "0.13.4");
            CHECK(event["platform"] == "pi");
            CHECK(event.contains("device_id"));
            CHECK(event.contains("timestamp"));
        }
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "Write update success flag: creates valid JSON file",
                 "[telemetry][update]") {
    TelemetryManager::write_update_success_flag(temp_dir().string(), "0.14.0", "0.13.4", "pi");

    REQUIRE(fs::exists(temp_dir() / "update_success.json"));
    auto content = read_file("update_success.json");
    auto flag = json::parse(content);

    REQUIRE(flag["version"] == "0.14.0");
    REQUIRE(flag["from_version"] == "0.13.4");
    REQUIRE(flag["platform"] == "pi");
    REQUIRE(flag.contains("timestamp"));
}

// ============================================================================
// Post-Update Crash Suppression [telemetry][update][crash]
// ============================================================================

// A crash.txt beside update_success.json is the expected restart that ends an
// update, not a real crash: no event, both files left for their owners
// (Application rotates crash.txt via consume_crash_file, check_previous_update
// consumes the flag), and had_update_restart() tells Application which it was.
TEST_CASE_METHOD(TelemetryTestFixture,
                 "Post-update crash: an update restart is not reported as a crash",
                 "[telemetry][update][crash]") {
    struct Row {
        const char* name;
        bool update_flag;
        bool crash_file;
        bool crash_event;
        bool update_restart;
    };
    const Row rows[] = {
        {"crash beside an update flag", true, true, false, true},
        {"crash with no update flag", false, true, true, false},
        {"update flag with no crash (clean update)", true, false, false, false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto& tm = TelemetryManager::instance();
            tm.set_enabled(true);
            REQUIRE_FALSE(tm.had_update_restart());
            if (r.update_flag) {
                write_file("update_success.json", kUpdateFlag);
            }
            if (r.crash_file) {
                write_file("crash.txt", "signal:6\nname:SIGABRT\nversion:0.13.4\n");
            }

            tm.check_previous_crash();

            CHECK(tm.had_update_restart() == r.update_restart);
            CHECK(tm.queue_size() == (r.crash_event ? 1u : 0u));
            if (r.crash_event) {
                CHECK(tm.get_queue_snapshot()[0]["event"] == "crash");
            }
            if (r.update_flag && r.crash_file) {
                CHECK(fs::exists(temp_dir() / "crash.txt"));
                CHECK(fs::exists(temp_dir() / "update_success.json"));
            }
        }
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "Crash event: app_board is the resolved board",
                 "[telemetry][crash]") {
    helix::test::ScopedBoard board(helix::board::Board::Creator5Pro);
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    write_file("crash.txt", "signal:11\nname:SIGSEGV\nversion:0.14.0\n");

    tm.check_previous_crash();

    REQUIRE(tm.queue_size() == 1);
    auto event = tm.get_queue_snapshot()[0];
    CHECK(event["app_board"] == "creator5-pro");
    CHECK(event["app_platform"] == helix::platform::current_key());
}

TEST_CASE_METHOD(
    TelemetryTestFixture,
    "Crash event: crash_frame is the first in-binary frame's offset from the load base",
    "[telemetry][crash][crash_frame]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    const std::string head = "signal:11\nname:SIGSEGV\nversion:0.14.0\nload_base:0x55500000\n";
    auto frame_of = [&](const std::string& rest) {
        tm.clear_queue();
        write_file("crash.txt", head + rest);
        tm.check_previous_crash();
        REQUIRE(tm.queue_size() == 1);
        const auto event = tm.get_queue_snapshot()[0];
        REQUIRE(event.contains("crash_frame"));
        return event["crash_frame"].get<std::string>();
    };

    // A libc frame first: the first frame inside the binary's text range is the one sent.
    CHECK(frame_of("text_start:0x55501000\ntext_end:0x55600000\n"
                   "bt:0x7f0000001234\nbt:0x55512ab0\nbt:0x55513000\n") == "0x12ab0");
    // Without a text range, the binary's executable mapping bounds it; a library's does not.
    CHECK(frame_of(
              "bt:0x7f0000001234\nbt:0x55500400\n"
              "map:7f0000000000-7f0000100000 r-xp 00000000 00:00 0 /usr/lib/libc.so.6\n"
              "map:55500000-55600000 r-xp 00000000 00:00 0 /opt/helixscreen/bin/helix-screen\n") ==
          "0x400");
    // No frame inside the binary, or no way to tell where it is: empty.
    CHECK(frame_of("text_start:0x55501000\ntext_end:0x55600000\nbt:0x7f0000001234\n") == "");
    CHECK(frame_of("bt:0x55512ab0\n") == "");
}

// ============================================================================
// Bundle-Consent Crash Reporting [telemetry][crash][consent]
//
// When a user explicitly consents to send a crash *bundle* (the crash report
// modal's "Send" action), that consent also covers a lightweight telemetry
// crash event — even if the telemetry opt-in is OFF. This keeps fleet-wide
// crash rates visible. enqueue_crash_event_unconditional() implements the
// opt-in bypass; the modal calls it after a successful bundle upload.
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Bundle consent: a consented bundle reports its crash exactly once",
                 "[telemetry][crash][consent]") {
    struct Row {
        const char* name;
        bool enabled;
        bool crash_file;
        bool update_flag;
        bool enqueued;
        size_t queued;
    };
    const Row rows[] = {
        // Consent bypasses the opt-in that discarded the crash at boot
        {"telemetry off", false, true, false, true, 1},
        // The boot path already queued it; consent adds no second copy
        {"telemetry on", true, true, false, false, 1},
        {"no crash file", false, false, false, false, 0},
        {"an update restart, even with consent", false, true, true, false, 0},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto& tm = TelemetryManager::instance();
            tm.set_enabled(r.enabled);
            if (r.update_flag) {
                write_file("update_success.json", "{\"version\":\"0.14.0\"}");
            }
            if (r.crash_file) {
                write_file("crash.txt", "signal:11\nname:SIGSEGV\nversion:0.14.0\n");
                if (!r.update_flag) {
                    tm.check_previous_crash();
                    REQUIRE(tm.queue_size() == (r.enabled ? 1u : 0u));
                }
            }

            CHECK(tm.enqueue_crash_event_unconditional() == r.enqueued);
            REQUIRE(tm.queue_size() == r.queued);
            if (r.queued > 0) {
                CHECK(tm.get_queue_snapshot()[0]["event"] == "crash");
                CHECK(tm.get_queue_snapshot()[0]["signal_name"] == "SIGSEGV");
            }
        }
    }
}

// ============================================================================
// Memory Snapshot Event [telemetry][memory]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "record_memory_snapshot creates valid event",
                 "[telemetry][memory]") {
    TelemetryManager::instance().set_enabled(true);
    TelemetryManager::instance().record_memory_snapshot("session_start");

    REQUIRE(TelemetryManager::instance().queue_size() == 1);

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    auto& event = snapshot[0];

    CHECK(event["event"] == "memory_snapshot");
    CHECK(event["schema_version"] == TelemetryManager::kSchemaVersion);
    CHECK(event.contains("device_id"));
    CHECK(event.contains("timestamp"));
    CHECK(event["trigger"] == "session_start");
    CHECK(event.contains("uptime_sec"));
    CHECK(event.contains("rss_kb"));
    CHECK(event.contains("vm_size_kb"));
    CHECK(event.contains("vm_data_kb"));
    CHECK(event.contains("vm_swap_kb"));
    CHECK(event.contains("vm_peak_kb"));
    CHECK(event.contains("vm_hwm_kb"));

    // uptime should be non-negative
    CHECK(event["uptime_sec"].get<int>() >= 0);
}

// ============================================================================
// Hardware Profile Event [telemetry][hardware]
// ============================================================================

TEST_CASE("classify_moonraker_locality distinguishes local, remote and unknown",
          "[telemetry][hardware]") {
    using TM = TelemetryManager;

    SECTION("a loopback websocket URL is local") {
        CHECK(TM::classify_moonraker_locality("ws://localhost:7125/websocket") == true);
        CHECK(TM::classify_moonraker_locality("ws://127.0.0.1:7125/websocket") == true);
        CHECK(TM::classify_moonraker_locality("ws://[::1]:7125/websocket") == true);
    }

    SECTION("a routable host is remote") {
        CHECK(TM::classify_moonraker_locality("ws://192.168.1.100:7125/websocket") == false);
        CHECK(TM::classify_moonraker_locality("ws://printer.local:7125/websocket") == false);
        CHECK(TM::classify_moonraker_locality("wss://klipper.lan/websocket") == false);
    }

    SECTION("no URL is unknown, not remote") {
        // The mock client never records a URL, and a client that has not
        // connected yet has none either. Reporting those as "remote" would
        // invent data; the field must be omitted so the aggregate can tell
        // "not measured" apart from a real answer.
        CHECK_FALSE(TM::classify_moonraker_locality("").has_value());
    }
}

namespace {

/// Record a hardware_profile with `websocket_url` in place and return the event.
///
/// Uses the shared PrinterState rather than a fresh one: a default-constructed
/// PrinterState whose init_subjects() never ran corrupts memory on destruction
/// (see the DEFERRED note in test_helix_macro_manager.cpp).
json hardware_profile_with_url(const std::string& websocket_url) {
    helix::test::FakeMoonrakerClient client;
    client.connect(websocket_url.c_str(), {}, {});
    MoonrakerAPI api(client, get_printer_state());
    ScopedMoonrakerApi installed(&api);

    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.clear_queue();
    tm.record_hardware_profile();

    for (const auto& event : tm.get_queue_snapshot()) {
        if (event.value("event", "") == "hardware_profile") {
            return event;
        }
    }
    return json();
}

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture,
                 "hardware_profile reports Moonraker topology from the websocket URL",
                 "[telemetry][hardware]") {
    SECTION("a loopback URL is recorded as local") {
        auto event = hardware_profile_with_url("ws://localhost:7125/websocket");
        REQUIRE(event.contains("moonraker_is_local"));
        CHECK(event["moonraker_is_local"] == true);
    }

    SECTION("a routable URL is recorded as remote") {
        auto event = hardware_profile_with_url("ws://192.168.1.50:7125/websocket");
        REQUIRE(event.contains("moonraker_is_local"));
        CHECK(event["moonraker_is_local"] == false);
    }

    SECTION("an API with no URL yet omits the field") {
        // The API is present and consulted here -- only the URL is missing. The
        // field has to be absent rather than present-and-false, so the
        // aggregate can tell "not measured" from a measured "remote".
        auto event = hardware_profile_with_url("");
        REQUIRE_FALSE(event.is_null());
        CHECK_FALSE(event.contains("moonraker_is_local"));
    }
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "hardware_profile omits moonraker_is_local when there is no Moonraker API",
                 "[telemetry][hardware]") {
    // Distinct from the empty-URL case above: here get_moonraker_api() itself
    // returns null, which is the state before the client has been wired up.
    REQUIRE(get_moonraker_api() == nullptr);

    TelemetryManager::instance().set_enabled(true);
    TelemetryManager::instance().clear_queue();
    TelemetryManager::instance().record_hardware_profile();

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    REQUIRE_FALSE(snapshot.empty());

    for (const auto& event : snapshot) {
        if (event.value("event", "") == "hardware_profile") {
            CHECK_FALSE(event.contains("moonraker_is_local"));
        }
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "record_hardware_profile creates valid event",
                 "[telemetry][hardware]") {
    TelemetryManager::instance().set_enabled(true);
    TelemetryManager::instance().record_hardware_profile();

    REQUIRE(TelemetryManager::instance().queue_size() == 1);

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    auto& event = snapshot[0];

    CHECK(event["event"] == "hardware_profile");
    CHECK(event["schema_version"] == TelemetryManager::kSchemaVersion);
    CHECK(event.contains("device_id"));
    CHECK(event.contains("timestamp"));
    // Hardware profile may have empty sections in test mode (no printer connected)
    // but the event itself should be valid
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "session and hardware_profile extruder counts use the strict extruder grammar",
                 "[telemetry][extruder_count][1502]") {
    // Both events count tools, and a tool count is exactly the question
    // is_extruder_name() answers: an extruder-prefixed heater that is not a
    // numbered extruder (extruder_mixing, extruder_stepper) is not a tool and
    // must not inflate the count.
    MoonrakerClientMock client;
    client.set_heaters({"extruder", "extruder1", "extruder2", "extruder_mixing", "extruder_stepper",
                        "heater_bed"});
    ScopedMoonrakerClient installed(&client);

    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.clear_queue();
    tm.record_session();
    tm.record_hardware_profile();

    bool saw_session = false;
    bool saw_hw_profile = false;
    for (const auto& event : tm.get_queue_snapshot()) {
        if (event.value("event", "") == "session") {
            saw_session = true;
            CHECK(event.at("printer").at("extruder_count") == 3);
        } else if (event.value("event", "") == "hardware_profile") {
            saw_hw_profile = true;
            CHECK(event.at("extruders").at("count") == 3);
        }
    }
    REQUIRE(saw_session);
    REQUIRE(saw_hw_profile);
}

// ============================================================================
// Settings Snapshot Event [telemetry][settings]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "record_settings_snapshot creates valid event",
                 "[telemetry][settings]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.clear_queue();
    tm.record_settings_snapshot();

    // Find our settings_snapshot event in the queue. Background threads (e.g., event loop
    // health timer) may enqueue error_encountered events between clear and snapshot.
    auto snapshot = tm.get_queue_snapshot();
    auto it = std::find_if(snapshot.begin(), snapshot.end(), [](const json& e) {
        return e.value("event", "") == "settings_snapshot";
    });
    REQUIRE(it != snapshot.end());

    auto& event = *it;

    CHECK(event["event"] == "settings_snapshot");
    CHECK(event["schema_version"] == TelemetryManager::kSchemaVersion);
    CHECK(event.contains("device_id"));
    CHECK(event.contains("timestamp"));
    // Settings should have at least theme and locale
    CHECK(event.contains("theme"));
    CHECK(event.contains("locale"));
}

TEST_CASE_METHOD(TelemetryTestFixture, "record_settings_snapshot carries the adoption flags",
                 "[telemetry][settings]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.clear_queue();
    tm.record_settings_snapshot();

    auto snapshot = tm.get_queue_snapshot();
    auto it = std::find_if(snapshot.begin(), snapshot.end(), [](const json& e) {
        return e.value("event", "") == "settings_snapshot";
    });
    REQUIRE(it != snapshot.end());

    for (const char* flag : {"spoolman_configured", "theme_changed", "multi_printer"}) {
        INFO("flag: " << flag);
        REQUIRE(it->contains(flag));
        CHECK(it->at(flag).is_boolean());
    }
}

namespace {
json settings_snapshot_now() {
    auto& tm = TelemetryManager::instance();
    tm.clear_queue();
    tm.record_settings_snapshot();
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == "settings_snapshot") {
            return e;
        }
    }
    return json::object();
}
} // namespace

namespace {
/// theme_manager_apply_theme() is a no-op until the theme runtime has a
/// display, so a theme test brings up LVGL and the theme itself.
class TelemetryThemeFixture : public LVGLUITestFixture {
  protected:
    TelemetryTestFixture telemetry_;
};
} // namespace

TEST_CASE_METHOD(TelemetryThemeFixture, "settings_snapshot theme_changed follows the active theme",
                 "[telemetry][settings]") {
    TelemetryManager::instance().set_enabled(true);

    const helix::ThemeData saved_theme = theme_manager_get_active_theme();
    const bool saved_dark = theme_manager_is_dark_mode();

    helix::ThemeData fallback = helix::get_builtin_fallback_theme();
    theme_manager_apply_theme(fallback, saved_dark);
    REQUIRE(theme_manager_get_active_theme().filename == fallback.filename);
    auto event = settings_snapshot_now();
    REQUIRE(event.contains("theme_changed"));
    CHECK(event["theme_changed"] == false);

    helix::ThemeData onedark = helix::load_theme_from_file("onedark");
    REQUIRE(onedark.is_valid());
    theme_manager_apply_theme(onedark, saved_dark);
    REQUIRE(theme_manager_get_active_theme().filename == onedark.filename);
    event = settings_snapshot_now();
    REQUIRE(event.contains("theme_changed"));
    CHECK(event["theme_changed"] == true);

    theme_manager_apply_theme(saved_theme, saved_dark);
}

TEST_CASE_METHOD(TelemetryTestFixture, "settings_snapshot multi_printer follows the printer count",
                 "[telemetry][settings]") {
    TelemetryManager::instance().set_enabled(true);
    auto* cfg = helix::Config::get_instance();
    auto& data = helix::ConfigTestAccess::data(*cfg);
    const json saved_printers = data.contains("printers") ? data["printers"] : json();

    data["printers"] = json::object({{"one", json::object()}});
    auto event = settings_snapshot_now();
    REQUIRE(event.contains("multi_printer"));
    CHECK(event["multi_printer"] == false);

    data["printers"]["two"] = json::object();
    event = settings_snapshot_now();
    REQUIRE(event.contains("multi_printer"));
    CHECK(event["multi_printer"] == true);

    if (saved_printers.is_null()) {
        data.erase("printers");
    } else {
        data["printers"] = saved_printers;
    }
}

TEST_CASE_METHOD(TelemetryTestFixture, "settings_snapshot spoolman_configured follows availability",
                 "[telemetry][settings]") {
    lv_init_safe();
    TelemetryManager::instance().set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);
    auto& queue = helix::ui::UpdateQueue::instance();

    state.capabilities_state().set_spoolman_available(true);
    queue.drain_until_empty();
    auto event = settings_snapshot_now();
    REQUIRE(event.contains("spoolman_configured"));
    CHECK(event["spoolman_configured"] == true);

    state.capabilities_state().set_spoolman_available(false);
    queue.drain_until_empty();
    event = settings_snapshot_now();
    REQUIRE(event.contains("spoolman_configured"));
    CHECK(event["spoolman_configured"] == false);
}

// ============================================================================
// Overlay ids [telemetry][overlay_id]
// ============================================================================

TEST_CASE("overlay_telemetry_id: object name, then lifecycle name, then 'unnamed'",
          "[telemetry][overlay_id]") {
    struct Row {
        const char* object_name;
        const char* lifecycle_name;
        const char* expected;
    };
    const Row rows[] = {
        {"fan_control_overlay", "Fan Control", "fan_control_overlay"},
        {"fan_control_overlay", nullptr, "fan_control_overlay"},
        {nullptr, "Fan Control", "Fan Control"},
        {"", "Fan Control", "Fan Control"},
        {"numeric_keypad_panel_#", nullptr, "numeric_keypad_panel"},
        {"", nullptr, "unnamed"},
        {nullptr, nullptr, "unnamed"},
        {nullptr, "", "unnamed"},
    };
    for (const Row& r : rows) {
        INFO("object: " << (r.object_name ? r.object_name : "(null)")
                        << " lifecycle: " << (r.lifecycle_name ? r.lifecycle_name : "(null)"));
        CHECK(helix::overlay_telemetry_id(r.object_name, r.lifecycle_name) == r.expected);
    }
}
// ============================================================================
// Panel Usage Event [telemetry][panel_usage]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "record_panel_usage creates valid event",
                 "[telemetry][panel_usage]") {
    TelemetryManager::instance().set_enabled(true);

    // Simulate panel navigation
    TelemetryManager::instance().notify_panel_changed("home");
    TelemetryManager::instance().notify_panel_changed("controls");
    TelemetryManager::instance().notify_panel_changed("settings");
    TelemetryManager::instance().notify_overlay_opened("temp_graph");
    TelemetryManager::instance().notify_overlay_opened("wifi_settings");
    TelemetryManager::instance().notify_overlay_opened("temp_graph");

    TelemetryManager::instance().record_panel_usage();

    REQUIRE(TelemetryManager::instance().queue_size() == 1);

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    auto& event = snapshot[0];

    CHECK(event["event"] == "panel_usage");
    CHECK(event.contains("session_duration_sec"));
    CHECK(event.contains("panel_time_sec"));
    CHECK(event.contains("panel_visits"));
    CHECK(event["overlay_open_count"] == 3);

    // Check panel visits are tracked
    auto& visits = event["panel_visits"];
    CHECK(visits["home"] == 1);
    CHECK(visits["controls"] == 1);
    CHECK(visits["settings"] == 1);

    // Check per-overlay visits are tracked
    REQUIRE(event.contains("overlay_visits"));
    auto& overlay_visits = event["overlay_visits"];
    CHECK(overlay_visits["temp_graph"] == 2);
    CHECK(overlay_visits["wifi_settings"] == 1);
}

// ============================================================================
// Connection Stability Event [telemetry][connection]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "record_connection_stability creates valid event",
                 "[telemetry][connection]") {
    TelemetryManager::instance().set_enabled(true);

    // Simulate connection lifecycle
    TelemetryManager::instance().notify_connection_state_changed(2); // connected
    TelemetryManager::instance().notify_connection_state_changed(0); // disconnected
    TelemetryManager::instance().notify_connection_state_changed(2); // reconnected
    TelemetryManager::instance().notify_klippy_state_changed(3);     // klippy error

    TelemetryManager::instance().record_connection_stability();

    REQUIRE(TelemetryManager::instance().queue_size() == 1);

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    auto& event = snapshot[0];

    CHECK(event["event"] == "connection_stability");
    CHECK(event.contains("session_duration_sec"));
    CHECK(event["connect_count"] == 2);
    CHECK(event["disconnect_count"] == 1);
    CHECK(event.contains("total_connected_sec"));
    CHECK(event.contains("total_disconnected_sec"));
    CHECK(event.contains("longest_disconnect_sec"));
    CHECK(event["klippy_error_count"] == 1);
    CHECK(event["klippy_shutdown_count"] == 0);
}

// ============================================================================
// Print Start Context Event [telemetry][print_start]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "record_print_start_context creates valid event",
                 "[telemetry][print_start]") {
    TelemetryManager::instance().set_enabled(true);
    TelemetryManager::instance().record_print_start_context("local", true, 5 * 1024 * 1024, 7200,
                                                            "PrusaSlicer", 1, false);

    REQUIRE(TelemetryManager::instance().queue_size() == 1);

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    auto& event = snapshot[0];

    CHECK(event["event"] == "print_start_context");
    CHECK(event["source"] == "local");
    CHECK(event["has_thumbnail"] == true);
    CHECK(event["file_size_bucket"] == "1-10MB");
    CHECK(event["estimated_duration_bucket"] == "1-4hr");
    CHECK(event["slicer"] == "PrusaSlicer");
    CHECK(event["tool_count_used"] == 1);
    CHECK(event["ams_active"] == false);
}

TEST_CASE_METHOD(TelemetryTestFixture, "print_start_context file size bucketing",
                 "[telemetry][print_start]") {
    TelemetryManager::instance().set_enabled(true);

    // Test various file size buckets
    TelemetryManager::instance().record_print_start_context("local", false, 500 * 1024, 300, "Cura",
                                                            1, false); // <1MB, <30min

    auto snapshot = TelemetryManager::instance().get_queue_snapshot();
    auto& event = snapshot[0];
    CHECK(event["file_size_bucket"] == "<1MB");
    CHECK(event["estimated_duration_bucket"] == "<30min");
}

// ============================================================================
// Error Encountered Event [telemetry][error]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "record_error records one event per category",
                 "[telemetry][error]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_error("moonraker_api", "timeout", "get_printer_objects");
    REQUIRE(tm.queue_size() == 1);
    const auto event = tm.get_queue_snapshot()[0];
    CHECK(event["event"] == "error_encountered");
    CHECK(event["category"] == "moonraker_api");
    CHECK(event["code"] == "timeout");
    CHECK(event["context"] == "get_printer_objects");
    CHECK(event.contains("uptime_sec"));

    // A second error in the same category is rate-limited; another category is not
    tm.record_error("moonraker_api", "timeout", "ctx2");
    CHECK(tm.queue_size() == 1);
    tm.record_error("websocket", "connection_refused", "reconnect");
    CHECK(tm.queue_size() == 2);

    // Any identifier-shaped category: digits and underscores, up to 32 characters
    tm.record_error("a_1", "code", "ctx");
    tm.record_error(std::string(32, 'x'), "code", "ctx");
    CHECK(tm.queue_size() == 4);
}
// ============================================================================
// New Events Disabled Behavior [telemetry][disabled]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "new events are no-op when disabled",
                 "[telemetry][disabled]") {
    // Telemetry disabled by default
    CHECK_FALSE(TelemetryManager::instance().is_enabled());

    TelemetryManager::instance().record_memory_snapshot("session_start");
    TelemetryManager::instance().record_hardware_profile();
    TelemetryManager::instance().record_settings_snapshot();
    TelemetryManager::instance().record_panel_usage();
    TelemetryManager::instance().record_connection_stability();
    TelemetryManager::instance().record_print_start_context("local", true, 1000, 60, "Slicer", 1,
                                                            false);
    TelemetryManager::instance().record_error("moonraker_api", "timeout", "get_objects");

    CHECK(TelemetryManager::instance().queue_size() == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture, "record_error rejects categories outside [a-z0-9_]{1,32}",
                 "[telemetry][error]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    for (const std::string& bad :
         {std::string(""), std::string("Bad Category"), std::string("UPPER"),
          std::string("dash-ed"), std::string("dot.ted"), std::string("slash/ed"),
          std::string(33, 'x'), std::string("caf\xc3\xa9"), std::string("new\nline")}) {
        INFO("category: " << bad);
        tm.record_error(bad, "code", "ctx");
        CHECK(tm.queue_size() == 0);
    }

    // The rejects above did not consume any category's rate-limit slot.
    tm.record_error("moonraker_api", "timeout", "ctx");
    CHECK(tm.queue_size() == 1);
}

// ============================================================================
// PII Absence Tests for New Event Types [telemetry][pii]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "New events do not leak PII", "[telemetry]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // Record each new event type
    tm.record_memory_snapshot("session_start");
    tm.record_hardware_profile();
    tm.record_settings_snapshot();
    tm.record_print_start_context("local", true, 5000000, 3600, "PrusaSlicer", 1, false);
    tm.record_error("moonraker_api", "timeout", "get_printer_objects");

    // Panel usage requires panel navigation first
    tm.notify_panel_changed("home");
    tm.record_panel_usage();

    // Connection stability requires connection state changes first
    tm.notify_connection_state_changed(2);
    tm.record_connection_stability();

    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 7);

    // Get the test machine's hostname for checking
    char hostname_buf[256] = {};
    gethostname(hostname_buf, sizeof(hostname_buf));
    std::string machine_hostname(hostname_buf);

    // IP address regex pattern
    std::regex ip_regex("\\d+\\.\\d+\\.\\d+\\.\\d+");

    for (size_t i = 0; i < snapshot.size(); i++) {
        auto& event = snapshot[i];
        std::string event_str = event.dump();
        std::string event_type = event.value("event", "unknown");

        INFO("Checking event: " << event_type << " (index " << i << ")");

        // Must NOT contain the hostname of the test machine, matched as a whole
        // token: a hostname like "vm" is also a substring of field names such as
        // "vm_size_kb", and a key is not a leak. A hostname leaking as a value,
        // a path segment or a URL host is still surrounded by non-word bytes.
        if (!machine_hostname.empty()) {
            std::string escaped;
            for (char c : machine_hostname) {
                if (!std::isalnum(static_cast<unsigned char>(c))) {
                    escaped += '\\';
                }
                escaped += c;
            }
            std::regex host_regex("(^|[^A-Za-z0-9_])" + escaped + "($|[^A-Za-z0-9_])");
            REQUIRE_FALSE(std::regex_search(event_str, host_regex));
        }

        // Must NOT contain IP address patterns
        REQUIRE_FALSE(std::regex_search(event_str, ip_regex));

        // Must NOT contain serial number references
        REQUIRE(event_str.find("\"serial\"") == std::string::npos);

        // Must NOT contain file paths
        REQUIRE(event_str.find("/home/") == std::string::npos);
        REQUIRE(event_str.find("/tmp/") == std::string::npos);

        // Must NOT contain username-like fields
        REQUIRE(event_str.find("\"root\"") == std::string::npos);
        REQUIRE(event_str.find("\"username\"") == std::string::npos);
    }
}

// ============================================================================
// Frame Time Sampling [telemetry][frame]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Frame time: the snapshot counts frames and drops over 33ms",
                 "[telemetry][frame]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_panel_changed("temperature");
    tm.record_frame_time(10000); // ok
    tm.record_frame_time(35000); // dropped
    tm.record_frame_time(50000); // dropped

    tm.record_performance_snapshot();
    REQUIRE(tm.queue_size() == 1);
    const auto event = tm.get_queue_snapshot()[0];
    CHECK(event["event"] == "performance_snapshot");
    CHECK(event.contains("frame_time_p50_ms"));
    CHECK(event.contains("frame_time_p95_ms"));
    CHECK(event.contains("frame_time_p99_ms"));
    CHECK(event["dropped_frame_count"] == 2);
    CHECK(event["total_frame_count"] == 3);
    CHECK_FALSE(event.contains("task_handler_max_ms"));
}

TEST_CASE_METHOD(TelemetryTestFixture, "Frame time: total shares the dropped count's window",
                 "[telemetry][frame]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // Older than the ring: all dropped, and overwritten by the second batch.
    tm.notify_panel_changed("status");
    const size_t ring = TelemetryManager::kFrameRingSize;
    for (size_t i = 0; i < ring; ++i) {
        tm.record_frame_time(40000);
    }
    // The ring's retained window: a quarter dropped.
    for (size_t i = 0; i < ring; ++i) {
        tm.record_frame_time(i % 4 == 0 ? 40000 : 8000);
    }

    tm.record_performance_snapshot();
    auto event = tm.get_queue_snapshot()[0];
    CHECK(event["total_frame_count"] == static_cast<int64_t>(ring));
    CHECK(event["dropped_frame_count"] == static_cast<int64_t>(ring / 4));
}

TEST_CASE_METHOD(TelemetryTestFixture, "Frame time: worst panel is identified by p95",
                 "[telemetry][frame]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_panel_changed("status");
    for (int i = 0; i < 20; ++i) {
        tm.record_frame_time(8000);
    }

    tm.notify_panel_changed("temperature");
    for (int i = 0; i < 20; ++i) {
        tm.record_frame_time(25000);
    }

    tm.record_performance_snapshot();
    auto snapshot = tm.get_queue_snapshot();
    auto event = snapshot[0];
    REQUIRE(event["worst_panel"] == "temperature");
}

// Frames under 500us are idle loop passes, not renders: they are not recorded,
// and a window of nothing else produces no snapshot at all.
TEST_CASE_METHOD(TelemetryTestFixture, "Frame time: idle frames under 500us are not counted",
                 "[telemetry][frame]") {
    struct Row {
        const char* name;
        std::vector<uint32_t> frames_us;
        int expected_total; // 0: no event
    };
    const Row rows[] = {
        {"idle frames beside a render", {100, 300, 8000}, 1},
        {"the 500us boundary counts", {499, 500, 501}, 2},
        {"only idle frames", {100, 200}, 0},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto& tm = TelemetryManager::instance();
            tm.set_enabled(true);
            tm.notify_panel_changed("status");
            for (auto us : r.frames_us) {
                tm.record_frame_time(us);
            }

            tm.record_performance_snapshot();
            if (r.expected_total == 0) {
                CHECK(tm.queue_size() == 0);
            } else {
                REQUIRE(tm.queue_size() == 1);
                CHECK(tm.get_queue_snapshot()[0]["total_frame_count"] == r.expected_total);
            }
        }
    }
}

// ============================================================================
// Periodic Snapshots [telemetry][snapshot]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Snapshot: panel_usage carries snapshot_seq and is_shutdown",
                 "[telemetry][snapshot]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("status");

    SECTION("a direct record is not a shutdown snapshot") {
        tm.record_panel_usage();
        REQUIRE(tm.queue_size() == 1);
        const auto event = tm.get_queue_snapshot()[0];
        CHECK(event["event"] == "panel_usage");
        CHECK(event.contains("snapshot_seq"));
        CHECK(event["is_shutdown"] == false);
    }

    SECTION("snapshot_seq increments on each periodic fire") {
        tm.fire_periodic_snapshot();
        tm.fire_periodic_snapshot();
        // Each fire produces panel_usage + connection_stability + performance_snapshot
        REQUIRE(tm.queue_size() >= 4);
        std::vector<int> seqs;
        for (const auto& ev : tm.get_queue_snapshot()) {
            if (ev.value("event", "") == "panel_usage") {
                seqs.push_back(ev.value("snapshot_seq", -1));
            }
        }
        CHECK(seqs == std::vector<int>{0, 1});
    }
}

// ============================================================================
// Delta snapshots [telemetry][snapshot][delta]
// ============================================================================

namespace {

using namespace std::chrono_literals;

/// Queued events named @p kind, oldest first.
std::vector<json> queued_events(const TelemetryManager& tm, const std::string& kind) {
    std::vector<json> out;
    for (const auto& e : tm.get_queue_snapshot()) {
        if (e.value("event", "") == kind) {
            out.push_back(e);
        }
    }
    return out;
}

int sum_field(const std::vector<json>& events, const char* field) {
    int total = 0;
    for (const auto& e : events) {
        total += e.value(field, 0);
    }
    return total;
}

int sum_map_entry(const std::vector<json>& events, const char* map, const std::string& key) {
    int total = 0;
    for (const auto& e : events) {
        if (e.contains(map) && e[map].contains(key)) {
            total += e[map][key].get<int>();
        }
    }
    return total;
}

const char* kAccumulatorFile = "telemetry_snapshot.json";

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture, "Snapshot deltas: three windows sum to the true totals",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_connection_state_changed(2); // t=0 connected
    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.notify_panel_changed("controls"); // t=1h
    tm.notify_overlay_opened("temp_graph");
    tm.notify_widget_interaction("led:2");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.fire_periodic_snapshot(); // t=2h, seq 0

    TelemetryManagerTestAccess::advance_clock(tm, 30min);
    tm.notify_connection_state_changed(0); // t=2h30 outage starts
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.notify_connection_state_changed(2); // t=2h40 outage ends
    tm.notify_panel_changed("home");
    tm.notify_overlay_opened("temp_graph");
    tm.fire_periodic_snapshot(); // t=2h40, seq 1

    TelemetryManagerTestAccess::advance_clock(tm, 2h);
    tm.notify_klippy_state_changed(3);
    tm.fire_periodic_snapshot(); // t=4h40, seq 2

    auto panels = queued_events(tm, "panel_usage");
    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(panels.size() == 3);
    REQUIRE(conns.size() == 3);

    // Each window covers its own span and nothing before it.
    const int window_sec[] = {7200, 2400, 7200};
    for (int i = 0; i < 3; ++i) {
        INFO("window " << i);
        CHECK(panels[i]["snapshot_seq"] == i);
        CHECK(conns[i]["snapshot_seq"] == i);
        CHECK(panels[i]["session_duration_sec"] == window_sec[i]);
        CHECK(conns[i]["session_duration_sec"] == window_sec[i]);
    }

    CHECK(sum_field(panels, "session_duration_sec") == 16800);
    CHECK(sum_map_entry(panels, "panel_time_sec", "home") == 3600 + 7200);
    CHECK(sum_map_entry(panels, "panel_time_sec", "controls") == 6000);
    CHECK(sum_map_entry(panels, "panel_visits", "home") == 2);
    CHECK(sum_map_entry(panels, "panel_visits", "controls") == 1);
    CHECK(sum_map_entry(panels, "overlay_visits", "temp_graph") == 2);
    CHECK(sum_field(panels, "overlay_open_count") == 2);
    CHECK(sum_map_entry(panels, "widget_interactions", "led") == 1);

    CHECK(sum_field(conns, "connect_count") == 2);
    CHECK(sum_field(conns, "disconnect_count") == 1);
    CHECK(sum_field(conns, "total_connected_sec") == 16800 - 600);
    CHECK(sum_field(conns, "total_disconnected_sec") == 600);
    CHECK(sum_field(conns, "klippy_error_count") == 1);
    CHECK(conns[1]["longest_disconnect_sec"] == 600);
    CHECK(conns[2]["longest_disconnect_sec"] == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a window's sub-second remainder carries into the next",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_connection_state_changed(2);
    tm.notify_panel_changed("home");

    for (int i = 0; i < 4; ++i) {
        TelemetryManagerTestAccess::advance_clock(tm, 1500ms);
        tm.fire_periodic_snapshot();
    }

    auto panels = queued_events(tm, "panel_usage");
    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(panels.size() == 4);
    REQUIRE(conns.size() == 4);
    CHECK(sum_field(panels, "session_duration_sec") == 6);
    CHECK(sum_map_entry(panels, "panel_time_sec", "home") == 6);
    CHECK(sum_field(conns, "session_duration_sec") == 6);
    CHECK(sum_field(conns, "total_connected_sec") == 6);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: an outage spanning a snapshot is measured whole, once",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_connection_state_changed(2);
    TelemetryManagerTestAccess::advance_clock(tm, 3h + 50min);
    tm.notify_connection_state_changed(0); // t=3h50
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.fire_periodic_snapshot(); // t=4h, outage open
    TelemetryManagerTestAccess::advance_clock(tm, 20min);
    tm.notify_connection_state_changed(2); // t=4h20, outage closes after 1800s
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.fire_periodic_snapshot();

    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(conns.size() == 2);

    CHECK(conns[0]["longest_disconnect_sec"].get<int>() >= 600);
    CHECK(conns[0]["total_disconnected_sec"] == 600);
    CHECK(conns[1]["longest_disconnect_sec"] == 1800);
    CHECK(conns[1]["total_disconnected_sec"] == 1200);
    CHECK(sum_field(conns, "disconnect_count") == 1);
    CHECK(sum_field(conns, "total_disconnected_sec") == 1800);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a recovered window keeps the platform, board and version of "
                 "the boot that produced it",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);

    const auto accumulator = [](const char* boot, bool with_identity) {
        json state = {{"boot_id", boot},
                      {"snapshot_seq", 3},
                      {"app_version", "1.1.0"},
                      {"persisted_at", "2026-11-01T00:00:00Z"},
                      {"panel_usage", {{"session_duration_sec", 60}}}};
        if (with_identity) {
            state["app_platform"] = "ad5m";
            state["app_board"] = "ad5m";
        }
        return state.dump();
    };
    const auto recovered_panel = [&](TelemetryManager& m, const char* boot) {
        for (const auto& e : queued_events(m, "panel_usage")) {
            if (e["boot_id"] == boot)
                return e;
        }
        return json::object();
    };

    write_file(kAccumulatorFile, accumulator("oldboot0", true));
    tm.init(temp_dir().string());
    json event = recovered_panel(tm, "oldboot0");
    REQUIRE(event.contains("event"));
    CHECK(event["app_version"] == "1.1.0");
    CHECK(event["app_platform"] == "ad5m");
    CHECK(event["app_board"] == "ad5m");
    CHECK(event["boot_id"] != TelemetryManagerTestAccess::boot_id(tm));

    // A file from a build that recorded no platform is not stamped as the current binary.
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    write_file(kAccumulatorFile, accumulator("oldboot1", false));
    tm.init(temp_dir().string());
    event = recovered_panel(tm, "oldboot1");
    REQUIRE(event.contains("event"));
    CHECK(event["app_platform"] == "unknown");
    CHECK(event["app_board"] == "unknown");
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: an unclean exit's persisted window is sent under its own boot",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);

    tm.notify_connection_state_changed(2);
    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 4h);
    tm.fire_periodic_snapshot(); // seq 0 covers [0, 4h]

    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.notify_panel_changed("controls");
    tm.notify_overlay_opened("temp_graph");
    TelemetryManagerTestAccess::advance_clock(tm, 30min);
    TelemetryManagerTestAccess::fire_auto_send_tick(tm); // persists [4h, 4h40]

    // Activity after the last persist dies with the power.
    TelemetryManagerTestAccess::advance_clock(tm, 20min);
    tm.notify_panel_changed("home");

    const std::string old_boot = TelemetryManagerTestAccess::boot_id(tm);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    tm.init(temp_dir().string());
    REQUIRE(tm.is_enabled());
    const std::string new_boot = TelemetryManagerTestAccess::boot_id(tm);
    REQUIRE(new_boot != old_boot);

    std::vector<json> recovered_panels;
    for (const auto& e : queued_events(tm, "panel_usage")) {
        if (e["boot_id"] == old_boot && e["snapshot_seq"] == 1) {
            recovered_panels.push_back(e);
        }
    }
    REQUIRE(recovered_panels.size() == 1);
    const auto& panel = recovered_panels[0];
    CHECK(panel["session_duration_sec"] == 2400);
    CHECK(panel["panel_visits"] == json{{"controls", 1}});
    CHECK(panel["panel_time_sec"] == json{{"home", 600}, {"controls", 1800}});
    CHECK(panel["overlay_visits"] == json{{"temp_graph", 1}});
    CHECK(panel["overlay_open_count"] == 1);
    CHECK(panel["is_shutdown"] == false);
    CHECK(panel["schema_version"] == 3);
    CHECK(panel["app_version"] == HELIX_VERSION);

    std::vector<json> recovered_conns;
    for (const auto& e : queued_events(tm, "connection_stability")) {
        if (e["boot_id"] == old_boot && e["snapshot_seq"] == 1) {
            recovered_conns.push_back(e);
        }
    }
    REQUIRE(recovered_conns.size() == 1);
    CHECK(recovered_conns[0]["session_duration_sec"] == 2400);
    CHECK(recovered_conns[0]["total_connected_sec"] == 2400);
    CHECK(recovered_conns[0]["connect_count"] == 0);

    // Recovered once: the file is gone, so a second boot has nothing to resend,
    // and the deltas are already in the saved queue in case one follows.
    CHECK_FALSE(fs::exists(temp_dir() / kAccumulatorFile));
    int saved_recovered = 0;
    for (const auto& e : json::parse(read_file("telemetry_queue.json"))) {
        if (e.value("boot_id", "") == old_boot && e.value("snapshot_seq", -1) == 1) {
            ++saved_recovered;
        }
    }
    CHECK(saved_recovered == 2);

    // The new boot's first delta starts from zero at seq 0.
    tm.clear_queue();
    tm.notify_panel_changed("status");
    TelemetryManagerTestAccess::advance_clock(tm, 5min);
    tm.fire_periodic_snapshot();
    auto fresh = queued_events(tm, "panel_usage");
    REQUIRE(fresh.size() == 1);
    CHECK(fresh[0]["boot_id"] == new_boot);
    CHECK(fresh[0]["snapshot_seq"] == 0);
    CHECK(fresh[0]["panel_visits"] == json{{"status", 1}});
    CHECK(fresh[0]["session_duration_sec"] == 300);
}

namespace {

/// A screensaver usage source attached to the manager for the life of the object.
class ScopedSaverUsage {
  public:
    explicit ScopedSaverUsage(TelemetryManager& tm) : tm_(tm) {
        tm_.set_screensaver_usage(&usage);
    }
    ~ScopedSaverUsage() {
        tm_.set_screensaver_usage(nullptr);
    }
    ScopedSaverUsage(const ScopedSaverUsage&) = delete;
    ScopedSaverUsage& operator=(const ScopedSaverUsage&) = delete;

    helix::SaverUsage usage;

  private:
    TelemetryManager& tm_;
};

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture, "shutdown sends the screensaver window it holds",
                 "[telemetry][screensaver_usage]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    ScopedSaverUsage source(tm);
    const auto t0 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("aqua", t0);
    source.usage.end(helix::SaverRunEnd::TOUCH, 3, t0 + 45s);
    TelemetryManagerTestAccess::advance_clock(tm, 60s);

    tm.shutdown();

    auto events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 1);
    CHECK(events[0]["is_shutdown"] == true);
    CHECK(events[0]["saver_shown_sec"] == json{{"aqua", 45}});
    tm.init(temp_dir().string());
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "record_screensaver_usage sends the window's runs per saver and starts a new one",
                 "[telemetry][screensaver_usage]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    ScopedSaverUsage source(tm);
    const auto t0 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("maze", t0);
    source.usage.end(helix::SaverRunEnd::TOO_HEAVY, 4, t0 + 20s);
    source.usage.begin("pipes", t0 + 20s);
    source.usage.end(helix::SaverRunEnd::TOUCH, 1, t0 + 80s);
    source.usage.begin("pipes", t0 + 100s);
    TelemetryManagerTestAccess::advance_clock(tm, 130s);

    tm.record_screensaver_usage();

    auto events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 1);
    const json& e = events[0];
    CHECK(e["schema_version"] == 3);
    CHECK(e["snapshot_seq"] == 0);
    CHECK(e["is_shutdown"] == false);
    CHECK(e.contains("boot_id"));
    CHECK(e["saver_shown_sec"] == json{{"maze", 20}, {"pipes", 90}});
    CHECK(e["saver_starts"] == json{{"maze", 1}, {"pipes", 2}});
    CHECK(e["saver_woke_by_touch"] == json{{"pipes", 1}});
    CHECK(e["saver_stopped_other"] == json::object());
    CHECK(e["saver_too_heavy"] == json{{"maze", 1}});
    CHECK(e["saver_settled_levels"] == json{{"maze:4", 1}, {"pipes:1", 1}});

    // The open run carries on into the next window, counted from the reset.
    TelemetryManagerTestAccess::advance_clock(tm, 10s);
    source.usage.end(helix::SaverRunEnd::OTHER, 0, TelemetryManagerTestAccess::now(tm));
    tm.record_screensaver_usage();
    events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 2);
    CHECK(events[1]["saver_shown_sec"] == json{{"pipes", 10}});
    CHECK(events[1]["saver_starts"] == json::object());
    CHECK(events[1]["saver_stopped_other"] == json{{"pipes", 1}});
    CHECK(events[1]["saver_settled_levels"] == json{{"pipes:0", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "record_screensaver_usage sends nothing for a window with no saver activity",
                 "[telemetry][screensaver_usage]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    SECTION("no source attached") {
        tm.record_screensaver_usage();
        CHECK(queued_events(tm, "screensaver_usage").empty());
    }
    SECTION("a source with nothing in its window") {
        ScopedSaverUsage source(tm);
        tm.record_screensaver_usage();
        CHECK(queued_events(tm, "screensaver_usage").empty());
    }
}

TEST_CASE_METHOD(
    TelemetryTestFixture,
    "record_screensaver_usage sends nothing while telemetry is off and keeps the window",
    "[telemetry][screensaver_usage]") {
    auto& tm = TelemetryManager::instance();
    ScopedSaverUsage source(tm);
    const auto t0 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("maze", t0);
    source.usage.end(helix::SaverRunEnd::TOUCH, 0, t0 + 5s);

    tm.record_screensaver_usage();
    CHECK(tm.get_queue_snapshot().empty());

    tm.set_enabled(true);
    tm.record_screensaver_usage();
    const auto events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 1);
    CHECK(events[0]["saver_woke_by_touch"] == json{{"maze", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "screensaver_usage rides the periodic snapshot and an unclean exit's recovery",
                 "[telemetry][screensaver_usage][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    ScopedSaverUsage source(tm);
    const auto t0 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("fireflies", t0);
    source.usage.end(helix::SaverRunEnd::TOUCH, 2, t0 + 30s);
    TelemetryManagerTestAccess::advance_clock(tm, 4h);
    tm.fire_periodic_snapshot();
    auto events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 1);
    CHECK(events[0]["snapshot_seq"] == 0);
    CHECK(events[0]["saver_shown_sec"] == json{{"fireflies", 30}});

    // Persisted by the hourly tick, then lost with the power and sent on the next boot.
    const auto t1 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("aqua", t1);
    source.usage.end(helix::SaverRunEnd::OTHER, 1, t1 + 45s);
    TelemetryManagerTestAccess::advance_clock(tm, 1min);
    TelemetryManagerTestAccess::fire_auto_send_tick(tm);
    const std::string old_boot = TelemetryManagerTestAccess::boot_id(tm);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    tm.init(temp_dir().string());

    std::vector<json> recovered;
    for (const auto& e : queued_events(tm, "screensaver_usage")) {
        if (e["boot_id"] == old_boot && e["snapshot_seq"] == 1) {
            recovered.push_back(e);
        }
    }
    REQUIRE(recovered.size() == 1);
    CHECK(recovered[0]["saver_shown_sec"] == json{{"aqua", 45}});
    CHECK(recovered[0]["saver_stopped_other"] == json{{"aqua", 1}});
    CHECK(recovered[0]["saver_settled_levels"] == json{{"aqua:1", 1}});
}

#if HELIX_ENABLE_SCREENSAVER
TEST_CASE_METHOD(TelemetryTestFixture,
                 "settings_snapshot names the configured screensaver by its stable name",
                 "[telemetry][settings][screensaver_usage]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& display = DisplaySettingsManager::instance();
    const int saved = display.get_screensaver_type();

    auto snapshot_type = [&]() {
        tm.clear_queue();
        tm.record_settings_snapshot();
        const auto events = queued_events(tm, "settings_snapshot");
        REQUIRE(events.size() == 1);
        return events[0]["screensaver_type"];
    };

    display.set_screensaver_type(static_cast<int>(ScreensaverType::MAZE_3D));
    CHECK(snapshot_type() == "maze");
    display.set_screensaver_type(static_cast<int>(ScreensaverType::OFF));
    CHECK(snapshot_type() == "off");

    display.set_screensaver_type(saved);
}
#endif

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a window already in the saved queue is not recovered twice",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);

    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    TelemetryManagerTestAccess::fire_auto_send_tick(tm); // accumulator: seq 0, [0, 1h]
    const std::string pre_snapshot = read_file(kAccumulatorFile);
    REQUIRE_FALSE(pre_snapshot.empty());

    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.fire_periodic_snapshot(); // seq 0 queued and saved

    // Power lost after the queue save, before the accumulator file was rewritten.
    write_file(kAccumulatorFile, pre_snapshot);
    const std::string old_boot = TelemetryManagerTestAccess::boot_id(tm);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    tm.init(temp_dir().string());

    int old_seq0 = 0;
    for (const auto& e : queued_events(tm, "panel_usage")) {
        if (e["boot_id"] == old_boot && e["snapshot_seq"] == 0) {
            ++old_seq0;
        }
    }
    CHECK(old_seq0 == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: the accumulator file holds only the unsent window",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);

    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.fire_periodic_snapshot();
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.notify_panel_changed("controls");
    TelemetryManagerTestAccess::fire_auto_send_tick(tm);

    REQUIRE(fs::exists(temp_dir() / kAccumulatorFile));
    auto state = json::parse(read_file(kAccumulatorFile));
    CHECK(state["boot_id"] == TelemetryManagerTestAccess::boot_id(tm));
    CHECK(state["snapshot_seq"] == 1);
    CHECK(state["app_version"] == HELIX_VERSION);
    REQUIRE(state.contains("panel_usage"));
    CHECK(state["panel_usage"]["session_duration_sec"] == 600);
    CHECK(state["panel_usage"]["panel_visits"] == json{{"controls", 1}});
    CHECK(state["panel_usage"]["panel_time_sec"] == json{{"home", 600}});
    REQUIRE(state.contains("connection_stability"));
    CHECK(state["connection_stability"]["session_duration_sec"] == 600);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a cumulative file without a boot id is discarded",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    write_file(kAccumulatorFile,
               R"({"snapshot_seq":5,"panel_visits":{"home":900},"connect_count":40})");

    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    tm.init(temp_dir().string());
    REQUIRE(tm.is_enabled());

    CHECK(queued_events(tm, "panel_usage").empty());
    CHECK_FALSE(fs::exists(temp_dir() / kAccumulatorFile));

    tm.fire_periodic_snapshot();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["snapshot_seq"] == 0);
    CHECK_FALSE(panels[0]["panel_visits"].contains("home"));
    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(conns.size() == 1);
    CHECK(conns[0]["connect_count"] == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: fire_periodic_snapshot leaves the new events in the queue file",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("home");

    tm.fire_periodic_snapshot();

    REQUIRE(fs::exists(temp_dir() / "telemetry_queue.json"));
    auto saved = json::parse(read_file("telemetry_queue.json"));
    REQUIRE(saved.is_array());
    std::set<std::string> kinds;
    for (const auto& e : saved) {
        if (e.value("boot_id", "") == TelemetryManagerTestAccess::boot_id(tm) &&
            e.value("snapshot_seq", -1) == 0) {
            kinds.insert(e.value("event", ""));
        }
    }
    CHECK(kinds.count("panel_usage") == 1);
    CHECK(kinds.count("connection_stability") == 1);
}

namespace {

void fill_queue_with_sessions(TelemetryManager& tm, size_t until) {
    while (tm.queue_size() < until) {
        tm.record_session();
    }
}

/// A full queue whose only panel_usage row sits at index 0.
void fill_queue_behind_panel_row(TelemetryManager& tm, const std::string& panel) {
    tm.notify_panel_changed(panel);
    tm.record_panel_usage();
    REQUIRE(tm.queue_size() == 1);
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
}

/// One real try_send(), past the interval gate, run to its end.
void send_now(TelemetryManager& tm) {
    TelemetryManagerTestAccess::set_backoff(tm, 1);
    TelemetryManagerTestAccess::set_last_send_time(tm, std::chrono::steady_clock::now() - 24h * 30);
    const auto before = TelemetryManagerTestAccess::last_send_time(tm);
    tm.try_send();
    TelemetryManagerTestAccess::join_send_thread(tm);
    REQUIRE(TelemetryManagerTestAccess::last_send_time(tm) != before);
}

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: at capacity a delta merges into the queued one of its kind",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session(); // the oldest event, and the one a drop-oldest would take
    tm.notify_connection_state_changed(2);
    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.fire_periodic_snapshot(); // seq 0
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);

    tm.notify_panel_changed("controls");
    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.fire_periodic_snapshot(); // seq 1, merges

    CHECK(tm.queue_size() == TelemetryManager::kMaxQueueSize);
    CHECK(tm.get_queue_snapshot()[0]["event"] == "session");

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["snapshot_seq"] == 1);
    CHECK(panels[0]["session_duration_sec"] == 7200);
    CHECK(panels[0]["panel_visits"]["home"] == 2);
    CHECK(panels[0]["panel_visits"]["controls"] == 1);
    CHECK(panels[0]["panel_time_sec"]["home"] == 7200);

    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(conns.size() == 1);
    CHECK(conns[0]["snapshot_seq"] == 1);
    CHECK(conns[0]["session_duration_sec"] == 7200);
    CHECK(conns[0]["connect_count"] == 1);
    CHECK(conns[0]["total_connected_sec"] == 7200);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: at capacity a non-delta evicts the oldest non-delta, never a delta",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    fill_queue_behind_panel_row(tm, "home");

    tm.record_print_outcome("completed", 600, 10, 1500.0f, "PLA", 210, 60);

    auto queue = tm.get_queue_snapshot();
    REQUIRE(queue.size() == TelemetryManager::kMaxQueueSize);
    CHECK(queue[0]["event"] == "panel_usage");
    CHECK(queue.back()["event"] == "print_outcome");
    CHECK(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a merge never touches the batch a send has in flight",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    fill_queue_behind_panel_row(tm, "home");
    TelemetryManagerTestAccess::set_in_flight(tm, TelemetryManager::kMaxBatchSize);

    tm.notify_panel_changed("controls");
    tm.record_panel_usage();

    auto queue = tm.get_queue_snapshot();
    REQUIRE(queue.size() == TelemetryManager::kMaxQueueSize);
    REQUIRE(queue[0]["event"] == "panel_usage");
    CHECK(queue[0]["panel_visits"] == json{{"home", 1}});
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[1]["panel_visits"] == json{{"controls", 1}});

    // remove_sent_events() ends the send, after which the newest one merges.
    tm.remove_sent_events(TelemetryManager::kMaxBatchSize);
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
    tm.notify_panel_changed("home");
    tm.record_panel_usage();
    panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["panel_visits"]["controls"] == 1);
    CHECK(panels[0]["panel_visits"]["home"] == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: a merge never touches a row a failed send attempted",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    fill_queue_behind_panel_row(tm, "home");
    TelemetryManagerTestAccess::fail_send(tm);

    tm.notify_panel_changed("controls");
    tm.record_panel_usage();

    REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}});
    CHECK(panels[1]["panel_visits"] == json{{"controls", 1}});

    // Only the attempted prefix is excluded: the unattempted row still merges.
    tm.notify_panel_changed("status");
    tm.record_panel_usage();
    panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}});
    CHECK(panels[1]["panel_visits"] == json{{"controls", 1}, {"status", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a row that may already be delivered is never merged into",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    fill_queue_behind_panel_row(tm, "home");
    SECTION("rows loaded from disk, as a new process would") {
        tm.save_queue();
        tm.load_queue();
    }
    SECTION("rows a send's claim marked attempted") {
        send_now(tm);
    }

    tm.notify_panel_changed("controls");
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}});
    CHECK(panels[1]["panel_visits"] == json{{"controls", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: deltas from different boots are never merged",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);

    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    TelemetryManagerTestAccess::fire_auto_send_tick(tm); // persists the home window
    const std::string old_boot = TelemetryManagerTestAccess::boot_id(tm);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    tm.init(temp_dir().string());
    REQUIRE(queued_events(tm, "panel_usage").size() == 1); // the recovered delta

    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
    tm.notify_panel_changed("status");
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.fire_periodic_snapshot();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["boot_id"] == old_boot);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}});
    CHECK(panels[1]["boot_id"] == TelemetryManagerTestAccess::boot_id(tm));
    CHECK(panels[1]["panel_visits"] == json{{"status", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a merge keeps the longest outage and one-sided map keys",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session();
    tm.notify_connection_state_changed(2);
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.notify_connection_state_changed(0);
    TelemetryManagerTestAccess::advance_clock(tm, 10min); // a 600s outage
    tm.notify_connection_state_changed(2);
    tm.notify_widget_interaction("led");
    tm.fire_periodic_snapshot(); // seq 0
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);

    tm.notify_connection_state_changed(0);
    TelemetryManagerTestAccess::advance_clock(tm, 5min); // a 300s outage
    tm.notify_connection_state_changed(2);
    tm.notify_widget_interaction("fan");
    tm.fire_periodic_snapshot(); // seq 1, merges

    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(conns.size() == 1);
    CHECK(conns[0]["longest_disconnect_sec"] == 600);
    CHECK(conns[0]["disconnect_count"] == 2);
    CHECK(conns[0]["total_disconnected_sec"] == 900);

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["widget_interactions"] == json{{"fan", 1}, {"led", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture, "Queue: a finished send releases its batch for eviction",
                 "[telemetry][queue]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.record_print_outcome("completed", 600, 5, 300.0f, "PLA", 200, 60);
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
    REQUIRE(tm.get_queue_snapshot()[0]["event"] == "print_outcome");

    send_now(tm);

    // Nothing is in flight any more, so the oldest row is the one evicted.
    tm.record_session();
    REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);
    CHECK(queued_events(tm, "print_outcome").empty());
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a confirmed removal ends the claim on the rows that remain",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    fill_queue_with_sessions(tm, TelemetryManager::kMaxBatchSize);
    tm.notify_panel_changed("home");
    tm.record_panel_usage(); // first row after the claimed batch
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);

    TelemetryManagerTestAccess::claim_batch(tm);
    tm.remove_sent_events(TelemetryManager::kMaxBatchSize);
    REQUIRE(tm.get_queue_snapshot()[0]["event"] == "panel_usage");
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);

    tm.notify_panel_changed("controls");
    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}, {"controls", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a purge or a new boot forgets which rows a send attempted",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    fill_queue_behind_panel_row(tm, "status");
    TelemetryManagerTestAccess::fail_send(tm);
    SECTION("a purge") {
        tm.clear_queue();
    }
    SECTION("a new boot after an unclean exit") {
        TelemetryManagerTestAccess::set_in_flight(tm, TelemetryManager::kMaxBatchSize);
        TelemetryManagerTestAccess::simulate_unclean_exit(tm);
        tm.init(temp_dir().string()); // nothing was saved, so nothing is loaded
        REQUIRE(tm.queue_size() == 0);
    }

    fill_queue_behind_panel_row(tm, "home");
    tm.notify_panel_changed("controls");
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}, {"controls", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a new boot reports none of the last boot's widget taps",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("home");
    tm.notify_widget_interaction("led");

    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    tm.init(temp_dir().string());
    tm.notify_panel_changed("controls");
    tm.notify_widget_interaction("fan");
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["widget_interactions"] == json{{"fan", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: an outage the first notification opens is measured from it",
                 "[telemetry][snapshot][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_connection_state_changed(0); // first notification: already disconnected
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.record_connection_stability(); // the outage is still open

    TelemetryManagerTestAccess::advance_clock(tm, 5min);
    tm.notify_connection_state_changed(2); // closes after 900s
    tm.record_connection_stability();

    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(conns.size() == 2);
    CHECK(conns[0]["longest_disconnect_sec"] == 600);
    CHECK(conns[1]["longest_disconnect_sec"] == 900);
}

TEST_CASE_METHOD(TelemetrySchedulerFixture,
                 "Scheduler: the auto-send timer persists the unsent window",
                 "[telemetry][scheduler][snapshot]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.start_auto_send();
    REQUIRE_FALSE(fs::exists(temp_dir() / kAccumulatorFile));

    lv_tick_inc(TelemetryManager::kInitialSendDelayMs);
    lv_timer_handler();

    CHECK(fs::exists(temp_dir() / kAccumulatorFile));
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Crash event: a crash file without a version reports app_version unknown",
                 "[telemetry][crash]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    write_file("crash.txt", "signal:7\nname:SIGBUS\n");

    tm.check_previous_crash();

    REQUIRE(tm.queue_size() == 1);
    auto event = tm.get_queue_snapshot()[0];
    REQUIRE(event["event"] == "crash");
    CHECK(event["app_version"] == "unknown");
}

// ============================================================================
// Settings Changes [telemetry][settings]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "Settings changes: pending changes flush as one event",
                 "[telemetry][settings]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.flush_settings_changes(); // nothing pending: no event
    REQUIRE(tm.queue_size() == 0);

    tm.notify_setting_changed("theme", "dark", "light");
    tm.notify_setting_changed("brightness", "80", "60");
    tm.flush_settings_changes();

    REQUIRE(tm.queue_size() == 1);
    const auto event = tm.get_queue_snapshot()[0];
    CHECK(event["event"] == "settings_changes");
    REQUIRE(event["changes"].size() == 2);
    CHECK(event["changes"][0]["setting"] == "theme");
    CHECK(event["changes"][0]["old_value"] == "dark");
    CHECK(event["changes"][0]["new_value"] == "light");
}

// ============================================================================
// Per-Panel Breakdown [telemetry][frame]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Frame time: snapshot includes per-panel breakdown in panels object",
                 "[telemetry][frame]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_panel_changed("print_select_panel");
    for (int i = 0; i < 20; ++i) {
        tm.record_frame_time(15000); // 15ms
    }
    // Add one jank frame
    tm.record_frame_time(45000); // 45ms - over budget

    tm.notify_panel_changed("settings_panel");
    for (int i = 0; i < 10; ++i) {
        tm.record_frame_time(5000); // 5ms - fast
    }

    tm.record_performance_snapshot();
    auto snapshot = tm.get_queue_snapshot();
    auto event = snapshot[0];

    // Top-level fields still present (backward compat)
    REQUIRE(event.contains("worst_panel"));
    REQUIRE(event.contains("worst_panel_p95_ms"));

    // New panels object
    REQUIRE(event.contains("panels"));
    auto& panels = event["panels"];
    REQUIRE(panels.contains("print_select_panel"));
    REQUIRE(panels.contains("settings_panel"));

    // print_select_panel had the jank
    auto& ps = panels["print_select_panel"];
    REQUIRE(ps.contains("p50_ms"));
    REQUIRE(ps.contains("p95_ms"));
    REQUIRE(ps.contains("p99_ms"));
    REQUIRE(ps.contains("max_ms"));
    REQUIRE(ps.contains("frames"));
    REQUIRE(ps.contains("over_budget_pct"));
    REQUIRE(ps["frames"] == 21);
    REQUIRE(ps["max_ms"] == 45);
    CHECK(ps["over_budget_pct"] > 0.0);

    // settings_panel was clean
    auto& sp = panels["settings_panel"];
    REQUIRE(sp["frames"] == 10);
    REQUIRE(sp["max_ms"] == 5);
    CHECK(sp["over_budget_pct"] == 0.0);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Frame time: panels with unknown panel_id are excluded from breakdown",
                 "[telemetry][frame]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // Record frames WITHOUT calling notify_panel_changed first.
    // current_panel_id_ is 0 but panel_names_ is empty, so pid >= panel_names_.size().
    tm.record_frame_time(8000);
    tm.record_frame_time(8000);

    tm.record_performance_snapshot();
    auto snapshot = tm.get_queue_snapshot();
    auto event = snapshot[0];

    // Top-level percentiles should still be computed from all frames
    REQUIRE(event["total_frame_count"] == 2);

    // But the panels object should be empty (no valid panel name)
    REQUIRE(event.contains("panels"));
    REQUIRE(event["panels"].empty());
}

// ============================================================================
// AsyncLifetime Skip Snapshot [telemetry][lifetime]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture, "AsyncLifetime snapshot: empty window is not enqueued",
                 "[telemetry][lifetime]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.clear_queue();
    // Drain whatever a prior test left in the counter store; take_snapshot()
    // releases every slot, so discarding the result is the reset.
    (void)helix::async_lifetime::take_snapshot();

    tm.record_async_lifetime_snapshot();

    // No callbacks were skipped — the event carries no signal, so it is
    // suppressed rather than burning an upload slot.
    REQUIRE(tm.queue_size() == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "AsyncLifetime snapshot: window carries the per-tag breakdown",
                 "[telemetry][lifetime]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.clear_queue();
    // Drain whatever a prior test left in the counter store; take_snapshot()
    // releases every slot, so discarding the result is the reset.
    (void)helix::async_lifetime::take_snapshot();

    helix::async_lifetime::note_skipped("HotProducer::cb");
    helix::async_lifetime::note_skipped("HotProducer::cb");
    helix::async_lifetime::note_skipped("QuietProducer::cb");

    tm.record_async_lifetime_snapshot();

    REQUIRE(tm.queue_size() == 1);
    auto event = tm.get_queue_snapshot()[0];
    REQUIRE(event["event"] == "async_lifetime_skips");
    REQUIRE(event["total_skips"] == 3);
    REQUIRE(event["other_count"] == 0);
    REQUIRE(event["tags"].size() == 2);
    // Sorted descending: the hot producer leads. Identifying *which* owner is
    // dying with pending work is the entire point of the event.
    REQUIRE(event["tags"][0]["tag"] == "HotProducer::cb");
    REQUIRE(event["tags"][0]["count"] == 2);
    REQUIRE(event["tags"][1]["tag"] == "QuietProducer::cb");
    REQUIRE(event["tags"][1]["count"] == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "AsyncLifetime snapshot: counters drain even while telemetry is disabled",
                 "[telemetry][lifetime]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(false);
    tm.clear_queue();
    // Drain whatever a prior test left in the counter store; take_snapshot()
    // releases every slot, so discarding the result is the reset.
    (void)helix::async_lifetime::take_snapshot();

    helix::async_lifetime::note_skipped("WhileDisabled::cb");
    tm.record_async_lifetime_snapshot();
    REQUIRE(tm.queue_size() == 0);

    // Opting in must not inherit the disabled span's counts. If the drain were
    // gated behind the enabled check, this first post-opt-in event would report
    // a whole-session total mislabeled as one window.
    tm.set_enabled(true);
    tm.clear_queue();

    helix::async_lifetime::note_skipped("AfterOptIn::cb");
    tm.record_async_lifetime_snapshot();

    REQUIRE(tm.queue_size() == 1);
    auto event = tm.get_queue_snapshot()[0];
    REQUIRE(event["total_skips"] == 1);
    REQUIRE(event["tags"].size() == 1);
    REQUIRE(event["tags"][0]["tag"] == "AfterOptIn::cb");
}

// ============================================================================
// Event envelope [telemetry][envelope]
// ============================================================================

namespace {

constexpr const char* kEnvelopeKeys[] = {"schema_version", "app_version", "app_platform",
                                         "app_board", "boot_id"};

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture, "Envelope: every event carries all five envelope keys",
                 "[telemetry][envelope]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    auto events = record_one_of_every_event(tm, *this);

    // A builder dropping out of the sweep would otherwise pass vacuously.
    for (const char* name :
         {"session", "print_outcome", "update_failed", "update_success", "memory_snapshot",
          "memory_warning", "hardware_profile", "settings_snapshot", "panel_usage",
          "connection_stability", "screensaver_usage", "performance_snapshot", "settings_changes",
          "async_lifetime_skips", "print_start_context", "error_encountered", "crash"}) {
        INFO("event: " << name);
        REQUIRE(events.count(name) == 1);
    }

    for (const auto& [name, event] : events) {
        for (const char* key : kEnvelopeKeys) {
            INFO("event: " << name << ", key: " << key);
            REQUIRE(event.contains(key));
            if (std::string(key) == "schema_version") {
                CHECK(event[key] == 3);
            } else {
                REQUIRE(event[key].is_string());
                CHECK_FALSE(event[key].get<std::string>().empty());
            }
        }
        CHECK(event["app_version"] == (name == "crash" ? json("0.14.0") : json(HELIX_VERSION)));
        CHECK(event["app_platform"] == helix::platform::current_key());
        CHECK(event["app_board"] == helix::board::current_info().key);
    }
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Envelope: boot_id is 16 hex, stable within a boot, new per init",
                 "[telemetry][envelope]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session();
    tm.record_error("moonraker_api", "timeout", "ctx");
    auto queue = tm.get_queue_snapshot();
    REQUIRE(queue.size() == 2);
    const auto boot_id = queue[0]["boot_id"].get<std::string>();
    REQUIRE(boot_id.size() == 16);
    CHECK(std::all_of(boot_id.begin(), boot_id.end(),
                      [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
    CHECK(queue[1]["boot_id"] == boot_id);

    tm.shutdown();
    tm.init(temp_dir().string());
    tm.set_enabled(true);
    tm.clear_queue();
    tm.record_session();
    CHECK(tm.get_queue_snapshot()[0]["boot_id"] != boot_id);
}

TEST_CASE("Telemetry hardware profile names the filament system by its slug",
          "[telemetry][ams][indx]") {
    auto& tm = TelemetryManager::instance();
    helix::PrinterDiscovery indx;
    indx.parse_objects(nlohmann::json::array({"indx", "save_variables", "extruder"}));
    CHECK(TelemetryManagerTestAccess::hw_ams_section(tm, indx)["type"] == "indx");

    helix::PrinterDiscovery mmu;
    mmu.parse_objects(nlohmann::json::array({"mmu", "extruder"}));
    CHECK(TelemetryManagerTestAccess::hw_ams_section(tm, mmu)["type"] == "happy_hare");

    helix::PrinterDiscovery none;
    none.parse_objects(nlohmann::json::array({"extruder"}));
    CHECK(TelemetryManagerTestAccess::hw_ams_section(tm, none)["type"] == "unknown");
}

// ============================================================================
// Device identity location [telemetry][identity] (#2085)
// ============================================================================

namespace {

/// A config dir and an identity dir beside it, as on a device: config/ inside
/// the install root, the identity in the state root next to it.
struct IdentityDirs {
    fs::path install;
    fs::path config;
    fs::path state;

    explicit IdentityDirs(const fs::path& base)
        : install(base / "helixscreen"), config(install / "config"),
          state(base / "helixscreen-state") {
        fs::create_directories(config);
    }
};

std::string read_text(const fs::path& p) {
    std::ifstream in(p);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_text(const fs::path& p, const std::string& text) {
    std::ofstream(p) << text;
}

void reinit(TelemetryManager& tm, const IdentityDirs& d) {
    tm.shutdown();
    tm.init(d.config.string(), d.state.string());
}

} // namespace

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Identity: written to the identity dir, never the config dir",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);

    reinit(tm, d);

    REQUIRE(fs::exists(d.state / "telemetry_device.json"));
    CHECK_FALSE(fs::exists(d.config / "telemetry_device.json"));
    CHECK(tm.get_device_id_path() == (d.state / "telemetry_device.json").string());
    CHECK(read_text(d.state / "telemetry_device.json").find("\"salt\"") != std::string::npos);
    // The debug bundle reads the same file.
    CHECK_FALSE(helix::DebugBundleCollector::collect_device_id(tm.get_device_id_path()).empty());
}

TEST_CASE_METHOD(TelemetryTestFixture, "Identity: survives a simulated rmtree of the install root",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);

    reinit(tm, d);
    const std::string before = read_text(d.state / "telemetry_device.json");
    REQUIRE_FALSE(before.empty());

    // What a Moonraker type:web update does to the install root.
    tm.shutdown();
    fs::remove_all(d.install);
    fs::create_directories(d.config);
    tm.init(d.config.string(), d.state.string());

    CHECK(read_text(d.state / "telemetry_device.json") == before);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Identity: one left in the config dir moves once, and a second start is a no-op",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);
    const std::string old_identity = R"({"uuid": "old-uuid", "salt": "old-salt"})";
    write_text(d.config / "telemetry_device.json", old_identity);

    reinit(tm, d);
    REQUIRE(fs::exists(d.state / "telemetry_device.json"));
    CHECK(read_text(d.state / "telemetry_device.json") == old_identity);
    CHECK_FALSE(fs::exists(d.config / "telemetry_device.json"));

    const auto mtime = fs::last_write_time(d.state / "telemetry_device.json");
    reinit(tm, d);
    CHECK(read_text(d.state / "telemetry_device.json") == old_identity);
    CHECK((fs::last_write_time(d.state / "telemetry_device.json") == mtime));
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Identity: one already in the identity dir is never replaced",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);
    fs::create_directories(d.state);
    const std::string kept = R"({"uuid": "state-uuid", "salt": "state-salt"})";
    const std::string other = R"({"uuid": "config-uuid", "salt": "config-salt"})";
    write_text(d.state / "telemetry_device.json", kept);
    write_text(d.config / "telemetry_device.json", other);

    reinit(tm, d);

    CHECK(read_text(d.state / "telemetry_device.json") == kept);
    // A different identity is left where it was rather than deleted.
    CHECK(read_text(d.config / "telemetry_device.json") == other);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Identity: an unreadable one in the identity dir gives way to the config dir's",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);
    fs::create_directories(d.state);
    const std::string damaged = "{\"uuid\": ";
    const std::string good = R"({"uuid": "config-uuid", "salt": "config-salt"})";
    write_text(d.state / "telemetry_device.json", damaged);
    write_text(d.config / "telemetry_device.json", good);

    reinit(tm, d);

    CHECK(read_text(d.state / "telemetry_device.json") == good);
    CHECK_FALSE(fs::exists(d.config / "telemetry_device.json"));
    // The unreadable file is set aside, not deleted.
    int set_aside = 0;
    for (const auto& entry : fs::directory_iterator(d.state)) {
        if (entry.path().filename().string().rfind("telemetry_device.json.unreadable-", 0) == 0) {
            ++set_aside;
            CHECK(read_text(entry.path()) == damaged);
        }
    }
    CHECK(set_aside == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Identity: a duplicate left in the config dir by an interrupted move is removed",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);
    fs::create_directories(d.state);
    const std::string same = R"({"uuid": "u", "salt": "s"})";
    write_text(d.state / "telemetry_device.json", same);
    write_text(d.config / "telemetry_device.json", same);

    reinit(tm, d);

    CHECK(read_text(d.state / "telemetry_device.json") == same);
    CHECK_FALSE(fs::exists(d.config / "telemetry_device.json"));
}

TEST_CASE_METHOD(TelemetryTestFixture, "Identity: no identity dir keeps the file in the config dir",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);

    tm.shutdown();
    tm.init(d.config.string());

    CHECK(fs::exists(d.config / "telemetry_device.json"));
    CHECK_FALSE(fs::exists(d.state));
}

// ============================================================================
// calibration_outcome [telemetry][calibration_outcome]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "calibration_outcome carries the step's type and fixed tokens, never free text",
                 "[telemetry][calibration_outcome]") {
    using namespace helix::telemetry;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.record_calibration_outcome("input_shaper", CalibrationOutcome::Failed,
                                  FailureClass::Accelerometer, 400);
    tm.record_calibration_outcome("Bed mesh: 0.2 mm", CalibrationOutcome::Completed,
                                  FailureClass::NotFailed, 10);
    auto events = events_named(tm, "calibration_outcome");
    REQUIRE(events.size() == 1);
    CHECK(events[0]["type"] == "input_shaper");
    CHECK(events[0]["outcome"] == "failed");
    CHECK(events[0]["failure_class"] == "accelerometer");
    CHECK(events[0]["duration_bucket"] == "5-15min");
}

// ============================================================================
// hardware_profile macros section [telemetry][hw_macros]
// ============================================================================

TEST_CASE("hardware_profile macro flags report what discovery matched", "[telemetry][hw_macros]") {
    auto section_for = [](std::vector<std::string> objects) {
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json(objects));
        return TelemetryManagerTestAccess::hw_macros_section(hw);
    };

    SECTION("a macro discovery recognizes is reported") {
        auto m = section_for({"gcode_macro BED_SOAK", "gcode_macro INTRO_LINE"});
        CHECK(m["has_heat_soak"] == true);
        CHECK(m["has_purge_line"] == true);
        CHECK(m["has_nozzle_clean"] == false);
    }

    SECTION("an in-place purge counts as a purge") {
        auto m = section_for({"gcode_macro PURGE_FILAMENT"});
        CHECK(m["has_purge_line"] == true);
    }

    SECTION("a macro discovery does not recognize is not reported") {
        auto m = section_for({"gcode_macro MY_CUSTOM_MACRO", "gcode_macro PRINT_START"});
        CHECK(m["has_heat_soak"] == false);
        CHECK(m["has_purge_line"] == false);
        CHECK(m["has_print_start"] == true);
    }
}

// ============================================================================
// Screen time, modal opens and feature actions [telemetry][panel_usage]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Screen time: each second goes to the top overlay, the bare panel or idle",
                 "[telemetry][panel_usage][screen_time]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 10min);
    tm.notify_top_overlay_changed("camera_fullscreen");
    TelemetryManagerTestAccess::advance_clock(tm, 20min);
    tm.notify_screen_idle(true);
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.notify_screen_idle(false);
    TelemetryManagerTestAccess::advance_clock(tm, 5min);
    tm.notify_top_overlay_changed("");
    tm.notify_panel_changed("controls");
    TelemetryManagerTestAccess::advance_clock(tm, 7min);
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    const json& e = panels[0];
    CHECK(e["panel_active_sec"] == json{{"home", 600}, {"controls", 420}});
    CHECK(e["overlay_time_sec"] == json{{"camera_fullscreen", 1500}});
    CHECK(e["screen_idle_sec"] == 3600);
    // The wall-clock panel series is unchanged: home kept running under the overlay.
    CHECK(e["panel_time_sec"]["home"] == 600 + 1200 + 3600 + 300);
    CHECK(e["session_duration_sec"] == 600 + 420 + 1500 + 3600);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Screen time: an open overlay splits across windows without losing a second",
                 "[telemetry][panel_usage][screen_time]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_panel_changed("home");
    tm.notify_top_overlay_changed("first_layer_coach");
    TelemetryManagerTestAccess::advance_clock(tm, 1500ms);
    tm.record_panel_usage();
    TelemetryManagerTestAccess::advance_clock(tm, 2500ms);
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["overlay_time_sec"] == json{{"first_layer_coach", 1}});
    CHECK(panels[1]["overlay_time_sec"] == json{{"first_layer_coach", 3}});
    CHECK(panels[1]["panel_active_sec"].empty());
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Modal opens and feature actions are counted per window, then cleared",
                 "[telemetry][panel_usage][feature_actions]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    using helix::usage::Action;

    tm.notify_panel_changed("home");
    tm.notify_modal_opened("job_queue_modal");
    tm.notify_modal_opened("job_queue_modal");
    helix::usage::count(Action::CoachRunStarted);
    helix::usage::count(Action::MacroRunHome);
    helix::usage::count(Action::MacroRunHome);
    tm.record_panel_usage();

    // A use counted after the report stays for the next one.
    helix::usage::count(Action::MacroRunHome);
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["modal_opens"] == json{{"job_queue_modal", 2}});
    CHECK(panels[0]["feature_actions"] == json{{"coach_run_started", 1}, {"macro_run_home", 2}});
    CHECK(panels[1]["modal_opens"].empty());
    CHECK(panels[1]["feature_actions"] == json{{"macro_run_home", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Screen, dialog and widget ids that are not built-in identifiers are not sent",
                 "[telemetry][panel_usage][feature_actions]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.notify_panel_changed("home");
    tm.notify_overlay_opened("My Plugin/Screen");
    tm.notify_top_overlay_changed("Spool Of Ann");
    tm.notify_modal_opened("someones_dialog\nname");
    tm.notify_widget_interaction("my_weather_plugin_tile");
    tm.notify_widget_interaction("temperature");
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["overlay_visits"] == json{{"other", 1}});
    CHECK(panels[0]["modal_opens"] == json{{"other", 1}});
    CHECK(panels[0]["widget_interactions"] == json{{"other", 1}, {"temperature", 1}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a recovered window drops feature actions not on the list",
                 "[telemetry][snapshot][delta][feature_actions]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);

    json state = {{"boot_id", "oldboot1"},
                  {"snapshot_seq", 2},
                  {"app_version", "1.2.0"},
                  {"persisted_at", "2026-12-01T00:00:00Z"},
                  {"panel_usage",
                   {{"session_duration_sec", 60},
                    {"feature_actions", {{"coach_run_started", 2}, {"my_file.gcode", 1}}},
                    {"overlay_time_sec", {{"camera_fullscreen", 30}, {"Kitchen Cam", 5}}}}}};
    write_file(kAccumulatorFile, state.dump());
    tm.init(temp_dir().string());

    json recovered;
    for (const auto& e : queued_events(tm, "panel_usage")) {
        if (e["boot_id"] == "oldboot1") {
            recovered = e;
        }
    }
    REQUIRE(recovered.contains("feature_actions"));
    CHECK(recovered["feature_actions"] == json{{"coach_run_started", 2}});
    CHECK(recovered["overlay_time_sec"] == json{{"camera_fullscreen", 30}});
}

namespace {
/// A real dialog needs LVGL and the XML components.
class TelemetryModalFixture : public LVGLUITestFixture {
  protected:
    TelemetryTestFixture telemetry_;
};

/// A view whose root is named by someone else's text and that fixes its id.
struct FixedIdLifecycle : IPanelLifecycle {
    void on_activate() override {}
    void on_deactivate(DeactivateReason) override {}
    const char* get_name() const override {
        return "fixed-id-view";
    }
    const char* telemetry_id() const override {
        return "plugin_overlay";
    }
};
} // namespace

TEST_CASE_METHOD(TelemetryModalFixture, "Opening a real modal counts it under its component name",
                 "[telemetry][panel_usage][feature_actions]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("home");

    REQUIRE(Modal::show_owned(std::make_unique<SpaghettiDetectionModal>(), test_screen()));
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    Modal::hide(dialog);
    process_lvgl(50);

    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["modal_opens"] == json{{"spaghetti_detection_modal", 1}});
}

TEST_CASE_METHOD(TelemetryModalFixture,
                 "An overlay whose view fixes a telemetry id never reports its root name",
                 "[telemetry][panel_usage]") {
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_set_name(root, "acme_weather_panel");
    FixedIdLifecycle fixed;
    CHECK(NavigationManager::overlay_usage_id(root, &fixed) == "plugin_overlay");
    CHECK(NavigationManager::overlay_usage_id(root, nullptr) == "acme_weather_panel");
    lv_obj_delete(root);
}

// ============================================================================
// Usage history: first use and last run dates [telemetry][usage_history]
// ============================================================================

TEST_CASE("Usage history dates: a day string round-trips; a date that is not one is refused",
          "[telemetry][usage_history]") {
    using helix::telemetry::day_string;
    using helix::telemetry::parse_day;
    CHECK(day_string(0) == "1970-01-01");
    CHECK(day_string(TelemetryTestFixture::kFixtureDay) == "2026-12-08");
    CHECK(parse_day("2026-12-08") == TelemetryTestFixture::kFixtureDay);
    CHECK(parse_day("2024-02-29") == helix::telemetry::utc_day(1709164800));
    CHECK_FALSE(parse_day("2023-02-29"));
    CHECK_FALSE(parse_day("2026-13-01"));
    CHECK_FALSE(parse_day("2026-12-8"));
    CHECK_FALSE(parse_day("today"));
    CHECK(helix::telemetry::utc_day(86399) == 0);
    CHECK(helix::telemetry::utc_day(86400) == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Feature discovery: a first use reports whole days since the history began, once",
                 "[telemetry][panel_usage][usage_history]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    using helix::usage::Action;

    tm.record_panel_usage();
    TelemetryManagerTestAccess::set_today(tm, kFixtureDay + 3);
    helix::usage::count(Action::CoachRunStarted);
    tm.record_panel_usage();
    helix::usage::count(Action::CoachRunStarted);
    helix::usage::count(Action::MacroRunHome);
    TelemetryManagerTestAccess::set_today(tm, kFixtureDay + 5);
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 3);
    CHECK(panels[0]["feature_first_use_days"].empty());
    CHECK(panels[1]["feature_first_use_days"] == json{{"coach_run_started", 3}});
    CHECK(panels[2]["feature_first_use_days"] == json{{"macro_run_home", 5}});
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Usage history: kept across a restart; turning telemetry off or Clear All "
                 "Events deletes it",
                 "[telemetry][usage_history]") {
    auto& tm = TelemetryManager::instance();
    const auto file = temp_dir() / helix::telemetry::kUsageHistoryFile;
    tm.set_enabled(true);
    helix::usage::count(helix::usage::Action::CoachRunStarted);
    tm.record_panel_usage();
    REQUIRE(std::filesystem::exists(file));

    // A restart remembers the first use: it is not reported again.
    tm.shutdown();
    tm.init(temp_dir().string());
    tm.set_enabled(true);
    tm.clear_queue();
    helix::usage::count(helix::usage::Action::CoachRunStarted);
    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["feature_first_use_days"].empty());

    SECTION("turning telemetry off") {
        tm.set_enabled(false);
        CHECK_FALSE(std::filesystem::exists(file));
    }
    SECTION("an off setting asserted again keeps a file it never wrote") {
        tm.set_enabled(false);
        write_file(helix::telemetry::kUsageHistoryFile, R"({"wizard":{"furthest_step":"wifi"}})");
        tm.set_enabled(false);
        CHECK(std::filesystem::exists(file));
    }
    SECTION("Clear All Events") {
        tm.clear_all_data();
        CHECK_FALSE(std::filesystem::exists(file));
        CHECK(tm.get_queue_snapshot().empty());
    }
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome: a cancel says whether it stopped on the first layer, when the "
                 "layer is known",
                 "[telemetry][print_outcome][usage_history]") {
    lv_init_safe();
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    auto& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto* job = state.print_state().get_print_state_enum_subject();
    auto* layer = state.print_state().get_print_layer_current_subject();
    auto set_job = [&](PrintJobState s) { lv_subject_set_int(job, static_cast<int>(s)); };
    auto run_job = [&](std::initializer_list<int> layers, PrintJobState end) {
        set_job(PrintJobState::STANDBY);
        lv_subject_set_int(layer, 0);
        set_job(PrintJobState::PRINTING);
        for (int l : layers) {
            lv_subject_set_int(layer, l);
        }
        set_job(end);
        return last_print_outcome(tm);
    };
    {
        auto guards = tm.init_print_outcome_observer();
        set_job(PrintJobState::STANDBY);

        CHECK(run_job({1}, PrintJobState::CANCELLED)["cancelled_first_layer"] == true);
        // A cancel macro that resets the layer still read as the layer reached.
        CHECK(run_job({1, 2, 3, 0}, PrintJobState::CANCELLED)["cancelled_first_layer"] == false);
        CHECK_FALSE(run_job({}, PrintJobState::CANCELLED).contains("cancelled_first_layer"));
        CHECK_FALSE(run_job({1}, PrintJobState::COMPLETE).contains("cancelled_first_layer"));
    }
    PrinterStateTestAccess::reset(state);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Print outcome: days since the last coach, PA tower and calibration run, "
                 "capped at 31",
                 "[telemetry][print_outcome][usage_history]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    using helix::usage::Action;
    auto outcome = [&]() {
        tm.record_print_outcome("success", 60, 0, 0.0f, "PLA", 200, 60, {});
        return last_print_outcome(tm);
    };

    auto never = outcome();
    CHECK(never["days_since_coach"] == 31);
    CHECK(never["days_since_pa_tower"] == 31);
    CHECK(never["days_since_calibration"] == 31);

    // Counted but not yet reported: it ran today.
    helix::usage::count(Action::CoachRunStarted);
    CHECK(outcome()["days_since_coach"] == 0);

    helix::usage::count(Action::CalibrationRunStarted);
    tm.record_panel_usage();
    TelemetryManagerTestAccess::set_today(tm, kFixtureDay + 4);
    auto later = outcome();
    CHECK(later["days_since_coach"] == 4);
    CHECK(later["days_since_calibration"] == 4);
    CHECK(later["days_since_pa_tower"] == 31);

    TelemetryManagerTestAccess::set_today(tm, kFixtureDay + 40);
    CHECK(outcome()["days_since_coach"] == 31);
}

// ============================================================================
// Setup wizard funnel [telemetry][wizard_run]
// ============================================================================

namespace {

/// Sets /wizard_completed for one test and puts the old value back.
struct ScopedWizardCompleted {
    explicit ScopedWizardCompleted(bool v)
        : saved(helix::Config::get_instance()->get<bool>("/wizard_completed", false)) {
        helix::Config::get_instance()->set<bool>("/wizard_completed", v);
    }
    ~ScopedWizardCompleted() {
        helix::Config::get_instance()->set<bool>("/wizard_completed", saved);
    }
    bool saved;
};

} // namespace

TEST_CASE("Wizard steps are named in telemetry in snake_case", "[telemetry][wizard_run]") {
    using helix::wizard::StepId;
    CHECK(helix::wizard::telemetry_key(StepId::TouchCalibration) == "touch_calibration");
    CHECK(helix::wizard::telemetry_key(StepId::AmsIdentify) == "ams_identify");
    CHECK(helix::wizard::telemetry_key(StepId::Wifi) == "wifi");
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Wizard funnel: a run that opts in reports how far it got and how long it took",
                 "[telemetry][wizard_run]") {
    auto& tm = TelemetryManager::instance();
    // Both clocks move together here; a wall clock that jumps is its own case.
    int64_t last = 0;
    auto at = [&](int64_t sec) {
        TelemetryManagerTestAccess::advance_clock(tm, std::chrono::seconds(sec - last));
        TelemetryManagerTestAccess::set_wall_time(tm, sec);
        last = sec;
    };

    at(1000);
    tm.notify_wizard_step("touch_calibration", 0);
    at(1030);
    tm.notify_wizard_step("wifi", 4);
    at(1060);
    tm.notify_wizard_step("connection", 5);
    // Back is no step further.
    at(1070);
    tm.notify_wizard_step("wifi", 4);
    tm.set_enabled(true);
    at(1300);
    tm.notify_wizard_finished();

    auto runs = queued_events(tm, "wizard_run");
    REQUIRE(runs.size() == 1);
    CHECK(runs[0]["furthest_step"] == "connection");
    CHECK(runs[0]["abandoned_step"] == "");
    CHECK(runs[0]["completed"] == true);
    CHECK(runs[0]["duration_sec"] == 300);
    CHECK(runs[0]["attempt"] == 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Wizard funnel: a run abandoned before consent reports once a later run opts in",
                 "[telemetry][wizard_run]") {
    ScopedWizardCompleted not_done(false);
    auto& tm = TelemetryManager::instance();
    // Both clocks move together here; a wall clock that jumps is its own case.
    int64_t last = 0;
    auto at = [&](int64_t sec) {
        TelemetryManagerTestAccess::advance_clock(tm, std::chrono::seconds(sec - last));
        TelemetryManagerTestAccess::set_wall_time(tm, sec);
        last = sec;
    };

    at(100);
    tm.notify_wizard_step("language", 1);
    at(160);
    tm.notify_wizard_step("wifi", 4);
    // The app restarts mid-wizard.
    tm.shutdown();
    tm.init(temp_dir().string());
    CHECK(queued_events(tm, "wizard_run").empty());

    at(500);
    tm.notify_wizard_step("language", 1);
    tm.set_enabled(true);
    at(600);
    tm.notify_wizard_step("telemetry", 14);
    at(700);
    tm.notify_wizard_finished();

    auto runs = queued_events(tm, "wizard_run");
    REQUIRE(runs.size() == 2);
    CHECK(runs[0]["completed"] == false);
    CHECK(runs[0]["furthest_step"] == "wifi");
    CHECK(runs[0]["abandoned_step"] == "wifi");
    CHECK(runs[0]["duration_sec"] == 60);
    CHECK(runs[0]["attempt"] == 1);
    CHECK(runs[1]["completed"] == true);
    CHECK(runs[1]["furthest_step"] == "telemetry");
    CHECK(runs[1]["duration_sec"] == 200);
    CHECK(runs[1]["attempt"] == 2);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Wizard funnel: a run that ends without opting in leaves nothing behind",
                 "[telemetry][wizard_run]") {
    auto& tm = TelemetryManager::instance();
    const auto file = temp_dir() / helix::telemetry::kUsageHistoryFile;
    tm.notify_wizard_step("language", 1);
    REQUIRE(std::filesystem::exists(file));
    tm.notify_wizard_finished();
    CHECK_FALSE(std::filesystem::exists(file));
    tm.set_enabled(true);
    CHECK(queued_events(tm, "wizard_run").empty());
}

// ============================================================================
// Bounces: a pop-up the user closed within 3 s [telemetry][panel_usage][bounce]
// ============================================================================

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Bounces: only a close the user made within 3 s of the open counts",
                 "[telemetry][panel_usage][bounce]") {
    using namespace std::chrono_literals;
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("home");

    tm.notify_overlay_opened("camera_fullscreen");
    TelemetryManagerTestAccess::advance_clock(tm, 2900ms);
    tm.notify_overlay_closed("camera_fullscreen", true);
    tm.notify_overlay_opened("camera_fullscreen");
    TelemetryManagerTestAccess::advance_clock(tm, 3000ms);
    tm.notify_overlay_closed("camera_fullscreen", true);
    // The app closing it is no bounce, however soon.
    tm.notify_overlay_opened("camera_fullscreen");
    tm.notify_overlay_closed("camera_fullscreen", false);

    tm.notify_modal_opened("job_queue_modal");
    tm.notify_modal_closed("job_queue_modal", true);
    tm.notify_modal_opened("job_queue_modal");
    tm.notify_modal_closed("job_queue_modal", false);
    // A close with no open on record is ignored.
    tm.notify_modal_closed("never_opened_modal", true);

    tm.record_panel_usage();
    tm.notify_overlay_opened("camera_fullscreen");
    tm.notify_overlay_closed("camera_fullscreen", true);
    tm.record_panel_usage();

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 2);
    CHECK(panels[0]["overlay_bounces"] == json{{"camera_fullscreen", 1}});
    CHECK(panels[0]["modal_bounces"] == json{{"job_queue_modal", 1}});
    CHECK(panels[1]["overlay_bounces"] == json{{"camera_fullscreen", 1}});
    CHECK(panels[1]["modal_bounces"].empty());
}

TEST_CASE_METHOD(TelemetryModalFixture,
                 "Bounces: a backdrop tap on a modal is the user's close; hiding it in code is not",
                 "[telemetry][panel_usage][bounce]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("home");
    auto& stack = ModalStack::instance();

    REQUIRE(Modal::show_owned(std::make_unique<SpaghettiDetectionModal>(), test_screen()));
    lv_obj_t* dialog = stack.top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_send_event(stack.backdrop_for(dialog), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    REQUIRE(stack.top_dialog() == nullptr);

    REQUIRE(Modal::show_owned(std::make_unique<SpaghettiDetectionModal>(), test_screen()));
    Modal::hide(stack.top_dialog());
    process_lvgl(50);

    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["modal_opens"] == json{{"spaghetti_detection_modal", 2}});
    CHECK(panels[0]["modal_bounces"] == json{{"spaghetti_detection_modal", 1}});
}

TEST_CASE_METHOD(TelemetryModalFixture,
                 "Bounces: the header back button marks the next pop as the user's",
                 "[telemetry][panel_usage][bounce]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.notify_panel_changed("home");
    auto& nav = NavigationManager::instance();
    auto& settings = DisplaySettingsManager::instance();
    const bool animations_were_enabled = settings.get_animations_enabled();
    settings.set_animations_enabled(false);

    lv_obj_t* home = lv_obj_create(test_screen());
    lv_obj_t* panels_by_id[kUiPanelCount] = {nullptr};
    panels_by_id[static_cast<int>(PanelId::Home)] = home;
    nav.set_panels(panels_by_id);
    NavigationManagerTestAccess::set_panel_stack(nav, {home});
    lv_obj_t* root = lv_obj_create(test_screen());
    lv_obj_set_name(root, "acme_overlay");
    nav.register_overlay_instance(root, nullptr);
    lv_obj_t* header = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "header_bar", nullptr));
    REQUIRE(header != nullptr);
    lv_obj_t* back = lv_obj_find_by_name(header, "back_button");
    REQUIRE(back != nullptr);

    auto open_and_close = [&](bool by_back_button) {
        nav.push_overlay(root);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(nav.is_panel_on_top(root));
        if (by_back_button) {
            // The header's own back callback asks for the pop in this click.
            lv_obj_send_event(back, LV_EVENT_CLICKED, nullptr);
        } else {
            nav.go_back();
        }
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(50);
    };
    open_and_close(true);
    open_and_close(false);
    lv_obj_delete(header);
    nav.unregister_overlay_instance(root);
    settings.set_animations_enabled(animations_were_enabled);

    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["overlay_visits"] == json{{"acme_overlay", 2}});
    CHECK(panels[0]["overlay_bounces"] == json{{"acme_overlay", 1}});
    CHECK_FALSE(NavigationManagerTestAccess::user_back_marked(nav));
}
