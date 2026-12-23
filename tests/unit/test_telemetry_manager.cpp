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
#include "../test_helpers/scoped_mock_ams.h"
#include "../test_helpers/scoped_moonraker_api.h"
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
#include "wizard_step.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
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

// Double-hash Anonymization [telemetry][hash]

TEST_CASE("sha256_hex matches the FIPS 180-4 test vectors", "[telemetry][hash]") {
    REQUIRE(helix::sha256_hex("") ==
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    REQUIRE(helix::sha256_hex("abc") ==
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    REQUIRE(helix::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
}

// Event Queue [telemetry][queue]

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

// Queue File Round-Trip (Persistence) [telemetry][persistence]

// Queue size, drain capacity and retry spacing [telemetry][send][1476]

// Transmission [telemetry][transmission]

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

// Settings Snapshot Event [telemetry][settings]

// Overlay ids [telemetry][overlay_id]

// Error Encountered Event [telemetry][error]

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

// Per-Panel Breakdown [telemetry][frame]

// AsyncLifetime Skip Snapshot [telemetry][lifetime]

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

// Usage history: first use and last run dates [telemetry][usage_history]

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
