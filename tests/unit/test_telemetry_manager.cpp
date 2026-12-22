// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_telemetry_manager.cpp
 * @brief Unit tests for TelemetryManager - Anonymous device telemetry
 *
 * Tests UUID v4 generation, SHA-256 double-hash anonymization,
 * event queue management, session/print outcome event schemas,
 * enable/disable toggle, and queue persistence.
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

// UUID v4 Generation [telemetry][uuid]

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

// Double-hash Anonymization [telemetry][hash]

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

// Event Queue [telemetry][queue]

TEST_CASE_METHOD(TelemetryTestFixture,
                 "A mock printer records nothing, and the user's choice is still saved",
                 "[telemetry][queue][transmission]") {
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

    rc->test_mode = true;
    rc->use_real_moonraker = false;
    tm.set_enabled(true);
    tm.record_session();
    CHECK_FALSE(tm.is_enabled());
    CHECK(tm.queue_size() == 0);
    CHECK(cfg->get<bool>("/telemetry_enabled", false));

    // The next start loads that opt-in as inactive too.
    tm.shutdown();
    tm.init(temp_dir().string());
    tm.record_session();
    CHECK_FALSE(tm.is_enabled());
    CHECK(tm.queue_size() == 0);
    CHECK(cfg->get<bool>("/telemetry_enabled", false));

    // --test against a real Moonraker reports that real printer.
    rc->use_real_moonraker = true;
    tm.shutdown();
    tm.init(temp_dir().string());
    CHECK(tm.is_enabled());
    tm.set_enabled(true);
    tm.record_session();
    CHECK(tm.queue_size() == 1);

    // try_send() leaves the queue alone when off or empty.
    tm.set_enabled(false);
    tm.try_send();
    CHECK(tm.queue_size() == 1);
    tm.clear_queue();
    tm.set_enabled(true);
    tm.try_send();
    CHECK(tm.queue_size() == 0);
}

// Session Event Schema [telemetry][session]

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

// Print Outcome Event Schema [telemetry][print_outcome]

TEST_CASE_METHOD(TelemetryTestFixture, "Print outcome event: carries the job's figures, no file",
                 "[telemetry][print_outcome]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.record_print_outcome("success", 600, 5, 3100.0f, "ABS;PLA", 200, 60);
    auto snapshot = tm.get_queue_snapshot();
    REQUIRE(snapshot.size() == 1);
    CHECK(snapshot[0]["event"] == "print_outcome");
    for (const char* leak : {"filename", "file", "filepath", "gcode", "gcode_file", "path"}) {
        INFO("field: " << leak);
        CHECK_FALSE(snapshot[0].contains(leak));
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

/// The shared PrinterState, reset around one case, with telemetry on.
class PrintOutcomeFixture : public TelemetryTestFixture {
  protected:
    PrintOutcomeFixture() {
        lv_init_safe();
        tm.set_enabled(true);
        PrinterStateTestAccess::reset(state);
        state.init_subjects(false);
    }
    ~PrintOutcomeFixture() {
        PrinterStateTestAccess::reset(state);
    }

    void set_job(PrintJobState s) {
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(s));
    }

    TelemetryManager& tm = TelemetryManager::instance();
    PrinterState& state = get_printer_state();
};

} // namespace

TEST_CASE_METHOD(PrintOutcomeFixture,
                 "Print outcome observer reports the highest targets of the job, not the "
                 "cooled-down ones at its end",
                 "[telemetry][print_outcome]") {
    auto* nozzle = state.temperature_state().get_active_extruder_target_subject();
    auto* bed = state.temperature_state().get_bed_target_subject();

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
}

TEST_CASE_METHOD(PrintOutcomeFixture,
                 "Print outcome observer asks for metadata only when the job names a file",
                 "[telemetry][print_outcome]") {
    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api(client, state);
    ScopedMoonrakerApi installed(&api);

    auto start_job = [&](const char* name) {
        set_job(PrintJobState::STANDBY);
        lv_subject_set_string(state.print_state().get_print_filename_subject(), name);
        set_job(PrintJobState::PRINTING);
    };
    {
        auto guards = tm.init_print_outcome_observer();
        set_job(PrintJobState::STANDBY);

        // Kalico's PRINT_PA_TOWER: a job with no file behind it.
        start_job("PA tower");
        CHECK(client.rpc_count("server.files.metadata") == 0);

        start_job("PA tower v2.gcode");
        CHECK(client.rpc_count("server.files.metadata") == 1);
    }
}

TEST_CASE_METHOD(PrintOutcomeFixture,
                 "Print outcome observer says how far the job got, who canceled it and why "
                 "it failed",
                 "[telemetry][print_outcome]") {
    auto* progress = state.print_state().get_print_progress_subject();
    auto* message = state.print_state().get_print_message_subject();
    lv_subject_set_int(state.network_state().get_klippy_state_subject(),
                       static_cast<int>(KlippyState::READY));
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
}

TEST_CASE_METHOD(PrintOutcomeFixture,
                 "Print outcome falls back to the loaded lane's material when the file names "
                 "none",
                 "[telemetry][print_outcome]") {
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
}

TEST_CASE_METHOD(PrintOutcomeFixture,
                 "Print outcome observer registered mid-job keeps nothing from the job before it",
                 "[telemetry][print_outcome]") {
    auto* progress = state.print_state().get_print_progress_subject();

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
}

TEST_CASE_METHOD(PrintOutcomeFixture,
                 "Print outcome never sends a material type only the user defined",
                 "[telemetry][print_outcome]") {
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
}

// filament_op [telemetry][filament_op]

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

    auto succeed = [&]() {
        tm.record_filament_op("ace", FilamentOp::Load, FilamentOpOutcome::Succeeded,
                              FilamentOpError::NoError, 20, false);
    };
    auto pooled_sent = [&]() {
        tm.flush_filament_ops();
        return events_named(tm, "filament_op").size();
    };
    // The periodic snapshot queues the pool.
    tm.clear_queue();
    succeed();
    tm.fire_periodic_snapshot();
    events = events_named(tm, "filament_op");
    REQUIRE(events.size() == 1);
    CHECK(events[0]["count"] == 1);
    // Shutdown queues the pool before saving the queue.
    tm.clear_queue();
    succeed();
    tm.shutdown();
    tm.init(temp_dir().string());
    CHECK(events_named(tm, "filament_op").size() == 1);
    // Turning telemetry off, or clearing the queue, drops what was pooled.
    tm.set_enabled(true);
    tm.clear_queue();
    succeed();
    tm.set_enabled(false);
    tm.set_enabled(true);
    CHECK(pooled_sent() == 0);
    succeed();
    tm.clear_queue();
    CHECK(pooled_sent() == 0);

    // A new session forgets the last one's failures: inside the repeat interval,
    // but the first failure of this session.
    auto unload_jam = [&]() {
        tm.record_filament_op("ercf", FilamentOp::Unload, FilamentOpOutcome::Failed,
                              FilamentOpError::Jam, 20, false);
    };
    unload_jam();
    REQUIRE(events_named(tm, "filament_op").size() == 1);
    tm.shutdown();
    tm.init(temp_dir().string());
    tm.set_enabled(true);
    tm.clear_queue();
    unload_jam();
    CHECK(events_named(tm, "filament_op").size() == 1);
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

// Enable/Disable Toggle [telemetry][toggle]

TEST_CASE_METHOD(TelemetryTestFixture, "Toggle: recording follows the enabled flag",
                 "[telemetry][toggle][disabled]") {
    auto& tm = TelemetryManager::instance();
    REQUIRE_FALSE(tm.is_enabled()); // the fixture's default

    tm.record_session();
    tm.record_print_outcome("completed", 3600, 10, 2500.0f, "PLA", 215, 60);
    tm.record_memory_snapshot("session_start");
    tm.record_hardware_profile();
    tm.record_settings_snapshot();
    tm.record_panel_usage();
    tm.record_connection_stability();
    tm.record_print_start_context("local", true, 1000, 60, "Slicer", 1, false);
    tm.record_error("moonraker_api", "timeout", "get_objects");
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

// Queue File Round-Trip (Persistence) [telemetry][persistence]

TEST_CASE_METHOD(TelemetryTestFixture, "Persistence: the queue file round-trips the queue",
                 "[telemetry][persistence]") {
    auto& tm = TelemetryManager::instance();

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

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Persistence: a bad, empty or missing queue file loads as an empty queue",
                 "[telemetry][persistence]") {
    struct Row {
        const char* name;
        const char* contents; // nullptr: no file
    };
    const Row rows[] = {
        {"saved empty", "[]"}, {"corrupt", "{{not valid json at all!!!"}, {"missing", nullptr}};
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    for (const Row& row : rows) {
        INFO(row.name);
        tm.record_session();
        REQUIRE(tm.queue_size() > 0);
        if (row.contents) {
            write_file("telemetry_queue.json", row.contents);
        } else {
            tm.shutdown();
            fs::remove(temp_dir() / "telemetry_queue.json");
            tm.init(temp_dir().string());
        }
        tm.load_queue();
        CHECK(tm.queue_size() == 0);
        CHECK(tm.get_queue_snapshot().is_array());
    }
}

// Queue size, drain capacity and retry spacing [telemetry][send][1476]

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Send window: retries back off to a seven-day ceiling, a healthy sender daily",
                 "[telemetry][send][1476]") {
    using TM = TelemetryManager;
    CHECK(TM::next_attempt_delay(1) == TM::kSendInterval);
    CHECK(TM::next_attempt_delay(2) < TM::kSendInterval);
    CHECK(TM::next_attempt_delay(2) < TM::next_attempt_delay(4));
    CHECK(TM::next_attempt_delay(4) < TM::next_attempt_delay(64));
    // A printer that never reaches the endpoint must not try MORE often than a
    // healthy one: each attempt is a thread, a DNS lookup and a 30s timeout.
    CHECK(TM::next_attempt_delay(TM::kMaxBackoffMultiplier) == std::chrono::hours{24 * 7});
    CHECK(TM::next_attempt_delay(100000) <= std::chrono::hours{24 * 7});

    // try_send() consults that delay: it stamps last_send_time_ when it passes
    // the gate and leaves it when it skips.
    auto& tm = TM::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.record_session();
    REQUIRE(tm.queue_size() > 0); // an empty queue returns before the gate

    struct Row {
        int backoff;
        bool due;
    };
    // Three hours after the last attempt: due after a failure, not after a success.
    for (const Row row : {Row{2, true}, {1, false}}) {
        CAPTURE(row.backoff);
        // steady_clock counts from boot, and a stamp older than the box reads as
        // never sent, so the waiting row ages its stamp no further than uptime.
        const auto now = std::chrono::steady_clock::now();
        std::chrono::steady_clock::duration age = std::chrono::hours{3};
        if (!row.due) {
            age = std::min(age, now.time_since_epoch() - std::chrono::seconds{1});
        }
        const auto earlier = now - age;
        TelemetryManagerTestAccess::set_last_send_time(tm, earlier);
        TelemetryManagerTestAccess::set_backoff(tm, row.backoff);

        tm.try_send();

        CHECK((TelemetryManagerTestAccess::last_send_time(tm) > earlier) == row.due);
    }
}

// Transmission [telemetry][transmission]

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

// Auto-send Scheduler [telemetry][scheduler]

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

// Update Failed Event [telemetry][update]

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Update failed event: envelope and the fields each failure carries",
                 "[telemetry][update][1813]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(false);
    tm.record_update_failure("download_failed", "0.14.0", "pi");
    REQUIRE(tm.queue_size() == 0);
    tm.set_enabled(true);

    struct Row {
        const char* reason;
        const char* platform;
        int http_code; // -1: omitted
        int file_size;
        int exit_code;
        const char* transfer_error; // nullptr: omitted, with its code
        int transfer_code;
        const char* host;
        const char* install_detail;
    };
    const char* host = "releases.helixscreen.org";
    const char* detail = "[ERROR] Cannot write <path>";
    const Row rows[] = {
        {"download_failed", "ad5m", -1, -1, -1, nullptr, 0, nullptr, nullptr},
        {"corrupt_download", "pi", 200, 1048576, -1, nullptr, 0, nullptr, nullptr},
        {"install_failed", "ad5m", -1, -1, 127, nullptr, 0, nullptr, nullptr},
        {"download_failed", "k1", -1, -1, -1, "tls_cert", 20, host, nullptr},
        {"install_failed", "k1", -1, -1, 1, nullptr, 0, nullptr, detail},
    };
    for (const Row& r : rows) {
        INFO(r.reason << " " << r.platform);
        tm.clear_queue();
        TelemetryManager::UpdateFailureDetail extra;
        if (r.transfer_error) {
            extra.transfer_error = r.transfer_error;
            extra.transfer_code = r.transfer_code;
            extra.host = r.host;
        }
        if (r.install_detail) {
            extra.install_detail = r.install_detail;
        }
        tm.record_update_failure(r.reason, "0.14.0", r.platform, r.http_code, r.file_size,
                                 r.exit_code, extra);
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
        const std::pair<const char*, int> numbers[] = {
            {"http_code", r.http_code}, {"file_size", r.file_size}, {"exit_code", r.exit_code}};
        for (const auto& [key, value] : numbers) {
            INFO("field: " << key);
            if (value < 0) {
                CHECK_FALSE(event.contains(key));
            } else {
                CHECK(event[key] == value);
            }
        }
        const std::pair<const char*, const char*> strings[] = {
            {"transfer_error", r.transfer_error},
            {"host", r.host},
            {"install_detail", r.install_detail}};
        for (const auto& [key, value] : strings) {
            INFO("field: " << key);
            if (value) {
                CHECK(event[key] == value);
            } else {
                CHECK_FALSE(event.contains(key));
            }
        }
        if (r.transfer_error) {
            CHECK(event["transfer_code"] == r.transfer_code);
        } else {
            CHECK_FALSE(event.contains("transfer_code"));
        }
    }
}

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
        const char* flag; // nullptr: no flag file, unless the writer makes it
        bool reported;
        bool by_writer = false;
    };
    const Row rows[] = {
        {"a flag the installer writes is reported", true, nullptr, true, true},
        {"no flag file is a no-op", true, nullptr, false},
        {"telemetry off discards it", false, kUpdateFlag.c_str(), false},
        {"a malformed flag is discarded", true, "not valid json {{{{", false},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.name) {
            auto& tm = TelemetryManager::instance();
            tm.set_enabled(r.enabled);
            if (r.by_writer) {
                TelemetryManager::write_update_success_flag(temp_dir().string(), "0.14.0", "0.13.4",
                                                            "pi");
                REQUIRE(fs::exists(temp_dir() / "update_success.json"));
            } else if (r.flag) {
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

// Post-Update Crash Suppression [telemetry][update][crash]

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

// Bundle-Consent Crash Reporting [telemetry][crash][consent]
//
// When a user explicitly consents to send a crash *bundle* (the crash report
// modal's "Send" action), that consent also covers a lightweight telemetry
// crash event — even if the telemetry opt-in is OFF. This keeps fleet-wide
// crash rates visible. enqueue_crash_event_unconditional() implements the
// opt-in bypass; the modal calls it after a successful bundle upload.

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

// Hardware Profile Event [telemetry][hardware]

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
    struct Row {
        const char* url;
        std::optional<bool> local; // no URL is unknown, not remote
    };
    const Row rows[] = {
        {"ws://localhost:7125/websocket", true},
        {"ws://127.0.0.1:7125/websocket", true},
        {"ws://[::1]:7125/websocket", true},
        {"ws://192.168.1.100:7125/websocket", false},
        {"ws://printer.local:7125/websocket", false},
        {"wss://klipper.lan/websocket", false},
        {"", std::nullopt},
    };
    for (const Row& row : rows) {
        INFO("url: " << row.url);
        CHECK(TelemetryManager::classify_moonraker_locality(row.url) == row.local);
        const auto event = hardware_profile_with_url(row.url);
        REQUIRE_FALSE(event.is_null());
        CHECK(event.contains("moonraker_is_local") == row.local.has_value());
        if (row.local) {
            CHECK(event["moonraker_is_local"] == *row.local);
        }
    }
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

// Settings Snapshot Event [telemetry][settings]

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

// Overlay ids [telemetry][overlay_id]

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
// Error Encountered Event [telemetry][error]

TEST_CASE_METHOD(TelemetryTestFixture, "record_error records one event per valid category",
                 "[telemetry][error]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    // A category outside [a-z0-9_]{1,32} is rejected.
    for (const std::string& bad :
         {std::string(""), std::string("Bad Category"), std::string("UPPER"),
          std::string("dash-ed"), std::string("dot.ted"), std::string("slash/ed"),
          std::string(33, 'x'), std::string("caf\xc3\xa9"), std::string("new\nline")}) {
        INFO("category: " << bad);
        tm.record_error(bad, "code", "ctx");
        CHECK(tm.queue_size() == 0);
    }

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
// PII Absence Tests for New Event Types [telemetry][pii]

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

// Frame Time Sampling [telemetry][frame]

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

// Frames under 500us are idle loop passes, not renders: they are not recorded,
// and a window of nothing else produces no snapshot at all.
TEST_CASE_METHOD(TelemetryTestFixture,
                 "Frame time: the snapshot counts rendered and dropped frames",
                 "[telemetry][frame]") {
    struct Row {
        const char* name;
        std::vector<uint32_t> frames_us;
        int total; // 0: no event
        int dropped;
    };
    const Row rows[] = {
        {"two frames over 33ms", {10000, 35000, 50000}, 3, 2},
        {"idle frames beside a render", {100, 300, 8000}, 1, 0},
        {"the 500us boundary counts", {499, 500, 501}, 2, 0},
        {"only idle frames", {100, 200}, 0, 0},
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
            if (r.total == 0) {
                CHECK(tm.queue_size() == 0);
                continue;
            }
            REQUIRE(tm.queue_size() == 1);
            const auto event = tm.get_queue_snapshot()[0];
            CHECK(event["event"] == "performance_snapshot");
            CHECK(event.contains("frame_time_p50_ms"));
            CHECK(event.contains("frame_time_p95_ms"));
            CHECK(event.contains("frame_time_p99_ms"));
            CHECK(event["total_frame_count"] == r.total);
            CHECK(event["dropped_frame_count"] == r.dropped);
            CHECK_FALSE(event.contains("task_handler_max_ms"));
        }
    }
}

// Delta snapshots [telemetry][snapshot][delta]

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

    // The outage opens on a live connection, or on the very first notification.
    const bool connected_first = GENERATE(true, false);
    CAPTURE(connected_first);
    if (connected_first) {
        tm.notify_connection_state_changed(2);
    }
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
    CHECK(conns[0]["longest_disconnect_sec"] == 600);
    CHECK(conns[0]["total_disconnected_sec"] == 600);
    CHECK(conns[1]["longest_disconnect_sec"] == 1800);
    CHECK(conns[1]["total_disconnected_sec"] == 1200);
    if (connected_first) {
        CHECK(sum_field(conns, "disconnect_count") == 1);
    }
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Snapshot deltas: a recovered window is sent as its own boot recorded it",
                 "[telemetry][snapshot][delta][feature_actions]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);

    // A cumulative file without a boot id is discarded.
    TelemetryManagerTestAccess::simulate_unclean_exit(tm);
    write_file(kAccumulatorFile,
               R"({"snapshot_seq":5,"panel_visits":{"home":900},"connect_count":40})");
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

    const auto recover = [&](const char* boot, bool with_identity) {
        json state = {{"boot_id", boot},
                      {"snapshot_seq", 3},
                      {"app_version", "1.1.0"},
                      {"persisted_at", "2026-11-01T00:00:00Z"},
                      {"panel_usage",
                       {{"session_duration_sec", 60},
                        {"feature_actions", {{"coach_run_started", 2}, {"my_file.gcode", 1}}},
                        {"overlay_time_sec", {{"camera_fullscreen", 30}, {"Kitchen Cam", 5}}}}}};
        if (with_identity) {
            state["app_platform"] = "ad5m";
            state["app_board"] = "ad5m";
        }
        TelemetryManagerTestAccess::simulate_unclean_exit(tm);
        write_file(kAccumulatorFile, state.dump());
        tm.init(temp_dir().string());
        for (const auto& e : queued_events(tm, "panel_usage")) {
            if (e["boot_id"] == boot) {
                return e;
            }
        }
        return json::object();
    };

    json event = recover("oldboot0", true);
    REQUIRE(event.contains("event"));
    CHECK(event["app_version"] == "1.1.0");
    CHECK(event["app_platform"] == "ad5m");
    CHECK(event["app_board"] == "ad5m");
    CHECK(event["boot_id"] != TelemetryManagerTestAccess::boot_id(tm));
    // Ids that are not on the built-in list never leave the device.
    CHECK(event["feature_actions"] == json{{"coach_run_started", 2}});
    CHECK(event["overlay_time_sec"] == json{{"camera_fullscreen", 30}});

    // A file that recorded no platform is not stamped as the current binary.
    event = recover("oldboot1", false);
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

TEST_CASE_METHOD(TelemetryTestFixture,
                 "screensaver_usage sends each window's runs per saver, and the last at shutdown",
                 "[telemetry][screensaver_usage]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);
    tm.record_screensaver_usage(); // no source attached
    ScopedSaverUsage source(tm);
    tm.record_screensaver_usage(); // nothing in the window
    CHECK(queued_events(tm, "screensaver_usage").empty());

    const auto t0 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("maze", t0);
    source.usage.end(helix::SaverRunEnd::TOO_HEAVY, 4, t0 + 20s);
    source.usage.begin("pipes", t0 + 20s);
    source.usage.end(helix::SaverRunEnd::TOUCH, 1, t0 + 80s);
    source.usage.begin("pipes", t0 + 100s);
    TelemetryManagerTestAccess::advance_clock(tm, 130s);

    // Off sends nothing and keeps the window.
    tm.set_enabled(false);
    tm.record_screensaver_usage();
    CHECK(queued_events(tm, "screensaver_usage").empty());
    tm.set_enabled(true);
    tm.record_screensaver_usage();

    auto events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 1);
    const json e = events[0];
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

    const auto t1 = TelemetryManagerTestAccess::now(tm);
    source.usage.begin("aqua", t1);
    source.usage.end(helix::SaverRunEnd::TOUCH, 3, t1 + 45s);
    TelemetryManagerTestAccess::advance_clock(tm, 60s);
    tm.shutdown();

    events = queued_events(tm, "screensaver_usage");
    REQUIRE(events.size() == 3);
    CHECK(events[2]["is_shutdown"] == true);
    CHECK(events[2]["saver_shown_sec"] == json{{"aqua", 45}});
    tm.init(temp_dir().string());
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

TEST_CASE_METHOD(
    TelemetryTestFixture,
    "Queue: at capacity deltas merge, sums and longest outage kept, and are not evicted",
    "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    tm.record_session(); // the oldest event, and the one a drop-oldest would take
    tm.notify_connection_state_changed(2);
    tm.notify_panel_changed("home");
    TelemetryManagerTestAccess::advance_clock(tm, 1h);
    tm.notify_connection_state_changed(0);
    TelemetryManagerTestAccess::advance_clock(tm, 10min); // a 600s outage
    tm.notify_connection_state_changed(2);
    tm.notify_widget_interaction("led");
    tm.fire_periodic_snapshot(); // seq 0
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);

    tm.notify_panel_changed("controls");
    tm.notify_panel_changed("home");
    tm.notify_connection_state_changed(0);
    TelemetryManagerTestAccess::advance_clock(tm, 5min); // a 300s outage
    tm.notify_connection_state_changed(2);
    TelemetryManagerTestAccess::advance_clock(tm, 55min);
    tm.notify_widget_interaction("fan");
    tm.fire_periodic_snapshot(); // seq 1, merges

    CHECK(tm.queue_size() == TelemetryManager::kMaxQueueSize);
    CHECK(tm.get_queue_snapshot()[0]["event"] == "session");

    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["snapshot_seq"] == 1);
    CHECK(panels[0]["session_duration_sec"] == 7800);
    CHECK(panels[0]["panel_visits"] == json{{"home", 2}, {"controls", 1}});
    CHECK(panels[0]["panel_time_sec"]["home"] == 7800);
    CHECK(panels[0]["widget_interactions"] == json{{"fan", 1}, {"led", 1}});

    auto conns = queued_events(tm, "connection_stability");
    REQUIRE(conns.size() == 1);
    CHECK(conns[0]["snapshot_seq"] == 1);
    CHECK(conns[0]["session_duration_sec"] == 7800);
    CHECK(conns[0]["connect_count"] == 3);
    CHECK(conns[0]["disconnect_count"] == 2);
    CHECK(conns[0]["total_connected_sec"] == 6900);
    CHECK(conns[0]["total_disconnected_sec"] == 900);
    CHECK(conns[0]["longest_disconnect_sec"] == 600);

    // A non-delta evicts the oldest non-delta, never a delta.
    const auto dropped = TelemetryManagerTestAccess::events_dropped_since_send(tm);
    tm.record_print_outcome("completed", 600, 10, 1500.0f, "PLA", 210, 60);
    const auto queue = tm.get_queue_snapshot();
    REQUIRE(queue.size() == TelemetryManager::kMaxQueueSize);
    CHECK(queue[0]["event"] == "panel_usage");
    CHECK(queue.back()["event"] == "print_outcome");
    CHECK(TelemetryManagerTestAccess::events_dropped_since_send(tm) == dropped + 1);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a row a send may have delivered, or another boot's, is never merged into",
                 "[telemetry][queue][delta]") {
    struct Row {
        const char* name;
        void (*make_unmergeable)(TelemetryManager&);
    };
    const Row rows[] = {
        {"in flight",
         [](TelemetryManager& m) {
             TelemetryManagerTestAccess::set_in_flight(m, TelemetryManager::kMaxBatchSize);
         }},
        {"attempted by a failed send",
         [](TelemetryManager& m) { TelemetryManagerTestAccess::fail_send(m); }},
        {"loaded from disk, as a new process would",
         [](TelemetryManager& m) {
             m.save_queue();
             m.load_queue();
         }},
        {"claimed by a send", [](TelemetryManager& m) { send_now(m); }},
        {"another boot's", nullptr},
    };
    for (const Row& row : rows) {
        DYNAMIC_SECTION(row.name) {
            auto& tm = TelemetryManager::instance();
            TelemetryManagerTestAccess::disable_network(tm);
            tm.set_enabled(true);
            if (row.make_unmergeable) {
                fill_queue_behind_panel_row(tm, "home");
                row.make_unmergeable(tm);
            } else {
                tm.notify_panel_changed("home");
                TelemetryManagerTestAccess::advance_clock(tm, 1h);
                TelemetryManagerTestAccess::fire_auto_send_tick(tm); // persists the home window
                TelemetryManagerTestAccess::simulate_unclean_exit(tm);
                tm.init(temp_dir().string());
                REQUIRE(queued_events(tm, "panel_usage").size() == 1); // the recovered delta
                fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
            }

            tm.notify_panel_changed("controls");
            tm.record_panel_usage();
            REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);
            auto panels = queued_events(tm, "panel_usage");
            REQUIRE(panels.size() == 2);
            CHECK(panels[0]["panel_visits"] == json{{"home", 1}});
            CHECK(panels[1]["panel_visits"] == json{{"controls", 1}});
            CHECK((panels[0]["boot_id"] == panels[1]["boot_id"]) ==
                  (row.make_unmergeable != nullptr));

            // Only the older row is excluded: the new one still merges.
            tm.notify_panel_changed("status");
            tm.record_panel_usage();
            panels = queued_events(tm, "panel_usage");
            REQUIRE(panels.size() == 2);
            CHECK(panels[0]["panel_visits"] == json{{"home", 1}});
            CHECK(panels[1]["panel_visits"] == json{{"controls", 1}, {"status", 1}});
        }
    }
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a full queue drops its oldest row, counted until a send or a purge",
                 "[telemetry][queue][send][1476]") {
    auto& tm = TelemetryManager::instance();
    TelemetryManagerTestAccess::disable_network(tm);
    tm.set_enabled(true);
    tm.record_print_outcome("completed", 600, 5, 300.0f, "PLA", 200, 60);
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);

    // A finished send releases its batch, so the oldest row is the one evicted.
    send_now(tm);
    tm.record_session();
    REQUIRE(tm.queue_size() == TelemetryManager::kMaxQueueSize);
    CHECK(queued_events(tm, "print_outcome").empty());
    CHECK(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 1);

    // A batch that lands starts a fresh window.
    tm.remove_sent_events(TelemetryManager::kMaxBatchSize);
    CHECK(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);

    // So does the opt-out purge.
    fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
    tm.record_session();
    REQUIRE(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 1);
    tm.clear_queue();
    CHECK(tm.queue_size() == 0);
    CHECK(TelemetryManagerTestAccess::events_dropped_since_send(tm) == 0);
}

TEST_CASE_METHOD(TelemetryTestFixture,
                 "Queue: a confirmed removal, a purge or a new boot ends a send's claim on rows",
                 "[telemetry][queue][delta]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(true);

    SECTION("a confirmed removal, for the rows that remain") {
        fill_queue_with_sessions(tm, TelemetryManager::kMaxBatchSize);
        tm.notify_panel_changed("home");
        tm.record_panel_usage(); // first row after the claimed batch
        fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
        TelemetryManagerTestAccess::claim_batch(tm);
        tm.remove_sent_events(TelemetryManager::kMaxBatchSize);
        REQUIRE(tm.get_queue_snapshot()[0]["event"] == "panel_usage");
        fill_queue_with_sessions(tm, TelemetryManager::kMaxQueueSize);
    }
    SECTION("a purge") {
        fill_queue_behind_panel_row(tm, "status");
        TelemetryManagerTestAccess::fail_send(tm);
        tm.clear_queue();
        fill_queue_behind_panel_row(tm, "home");
    }
    SECTION("a new boot after an unclean exit") {
        fill_queue_behind_panel_row(tm, "status");
        TelemetryManagerTestAccess::fail_send(tm);
        TelemetryManagerTestAccess::set_in_flight(tm, TelemetryManager::kMaxBatchSize);
        TelemetryManagerTestAccess::simulate_unclean_exit(tm);
        tm.init(temp_dir().string()); // nothing was saved, so nothing is loaded
        REQUIRE(tm.queue_size() == 0);
        fill_queue_behind_panel_row(tm, "home");
    }

    tm.notify_panel_changed("controls");
    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["panel_visits"] == json{{"home", 1}, {"controls", 1}});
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

// Per-Panel Breakdown [telemetry][frame]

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

// AsyncLifetime Skip Snapshot [telemetry][lifetime]

TEST_CASE_METHOD(TelemetryTestFixture,
                 "AsyncLifetime snapshot: a window carries the per-tag breakdown",
                 "[telemetry][lifetime]") {
    auto& tm = TelemetryManager::instance();
    tm.set_enabled(false);
    // Drain whatever a prior test left in the counter store; take_snapshot()
    // releases every slot, so discarding the result is the reset.
    (void)helix::async_lifetime::take_snapshot();

    // Counters drain while telemetry is off, so opting in does not inherit them.
    helix::async_lifetime::note_skipped("WhileDisabled::cb");
    tm.record_async_lifetime_snapshot();
    REQUIRE(tm.queue_size() == 0);
    tm.set_enabled(true);
    tm.clear_queue();

    // An empty window carries no signal and is not queued.
    tm.record_async_lifetime_snapshot();
    REQUIRE(tm.queue_size() == 0);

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
    // Sorted descending: the hot producer leads.
    REQUIRE(event["tags"][0]["tag"] == "HotProducer::cb");
    REQUIRE(event["tags"][0]["count"] == 2);
    REQUIRE(event["tags"][1]["tag"] == "QuietProducer::cb");
    REQUIRE(event["tags"][1]["count"] == 1);
}

// Event envelope [telemetry][envelope]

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

// Device identity location [telemetry][identity] (#2085)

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
                 "Identity: kept in the identity dir, out of the install root's way",
                 "[telemetry][identity][2085]") {
    auto& tm = TelemetryManager::instance();
    const IdentityDirs d(temp_dir_);
    const fs::path kept = d.state / "telemetry_device.json";
    const fs::path legacy = d.config / "telemetry_device.json";

    reinit(tm, d);
    REQUIRE(fs::exists(kept));
    CHECK_FALSE(fs::exists(legacy));
    CHECK(tm.get_device_id_path() == kept.string());
    CHECK(read_text(kept).find("\"salt\"") != std::string::npos);
    // The debug bundle reads the same file.
    CHECK_FALSE(helix::DebugBundleCollector::collect_device_id(tm.get_device_id_path()).empty());

    // With no identity dir the file stays in the config dir.
    tm.shutdown();
    fs::remove_all(d.state);
    tm.init(d.config.string());
    CHECK(fs::exists(legacy));
    CHECK_FALSE(fs::exists(d.state));

    // One left in the config dir moves once, and a second start is a no-op.
    const std::string old_identity = R"({"uuid": "old-uuid", "salt": "old-salt"})";
    write_text(legacy, old_identity);
    reinit(tm, d);
    CHECK(read_text(kept) == old_identity);
    CHECK_FALSE(fs::exists(legacy));
    const auto mtime = fs::last_write_time(kept);
    reinit(tm, d);
    CHECK(read_text(kept) == old_identity);
    CHECK((fs::last_write_time(kept) == mtime));

    // A duplicate left by an interrupted move is removed.
    write_text(legacy, old_identity);
    reinit(tm, d);
    CHECK(read_text(kept) == old_identity);
    CHECK_FALSE(fs::exists(legacy));

    // What a Moonraker type:web update does to the install root.
    tm.shutdown();
    fs::remove_all(d.install);
    fs::create_directories(d.config);
    tm.init(d.config.string(), d.state.string());
    CHECK(read_text(kept) == old_identity);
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

// calibration_outcome [telemetry][calibration_outcome]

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

// hardware_profile macros section [telemetry][hw_macros]

// Screen time, modal opens and feature actions [telemetry][panel_usage]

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

namespace {
/// A real dialog needs LVGL and the XML components.
class TelemetryModalFixture : public LVGLUITestFixture {
  protected:
    TelemetryTestFixture telemetry_;
};

/// A view whose root is named by someone else's text and that fixes its id.
/// A dialog that stays up on a backdrop tap, as one does while it reports work in progress.
class StayUpModal : public Modal {
  public:
    const char* get_name() const override {
        return "StayUp";
    }
    const char* component_name() const override {
        return "modal_dialog";
    }
    using Modal::on_ok;

  protected:
    void on_backdrop_tap() override {}
};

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

// Usage history: first use and last run dates [telemetry][usage_history]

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

// Setup wizard funnel [telemetry][wizard_run]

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
    at(650);
    tm.notify_wizard_step("wifi", 4); // Back is no step further.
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
    CHECK(runs[1]["abandoned_step"] == "");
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

// Bounces: a pop-up the user closed within 3 s [telemetry][panel_usage][bounce]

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

    // A button press after a declined backdrop tap is no dismissal.
    StayUpModal stay_up;
    REQUIRE(stay_up.show(test_screen()));
    lv_obj_send_event(stay_up.backdrop(), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    REQUIRE(stay_up.is_visible());
    stay_up.on_ok();
    process_lvgl(50);
    REQUIRE_FALSE(stay_up.is_visible());

    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["modal_opens"] == json{{"spaghetti_detection_modal", 2}, {"modal_dialog", 1}});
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

    // A back press the callback declines leaves nothing for a later close.
    lv_xml_register_event_cb(nullptr, "test_back_declines", [](lv_event_t*) {});
    const char* attrs[] = {"back_button_callback", "test_back_declines", nullptr};
    lv_obj_t* declining = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "header_bar", attrs));
    REQUIRE(declining != nullptr);
    nav.push_overlay(root);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_obj_send_event(lv_obj_find_by_name(declining, "back_button"), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    nav.close_overlay(root);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(50);
    REQUIRE_FALSE(nav.is_panel_on_top(root));
    lv_obj_delete(declining);
    lv_obj_delete(header);
    nav.unregister_overlay_instance(root);
    settings.set_animations_enabled(animations_were_enabled);

    tm.record_panel_usage();
    auto panels = queued_events(tm, "panel_usage");
    REQUIRE(panels.size() == 1);
    CHECK(panels[0]["overlay_visits"] == json{{"acme_overlay", 3}});
    CHECK(panels[0]["overlay_bounces"] == json{{"acme_overlay", 1}});
    CHECK_FALSE(NavigationManagerTestAccess::user_back_marked(nav));
}
