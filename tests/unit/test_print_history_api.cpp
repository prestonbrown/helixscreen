// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_history_api.cpp
 * @brief Unit tests for Print History API
 *
 * Tests the Moonraker history API implementation:
 * - get_history_list() returns mock jobs with correct structure
 * - get_history_totals() returns aggregate statistics
 * - delete_history_job() removes job from history
 */

#include "../../include/display_settings_manager.h"
#include "../../include/locale_formats.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/print_history_data.h"
#include "../../include/print_history_parse.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Test Fixture

class PrintHistoryTestFixture : public LVGLTestFixture {
  public:
    PrintHistoryTestFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24, 1000.0) {
        printer_state_.init_subjects(false);
        client_.connect("ws://mock/websocket", []() {}, []() {});
        api_ = std::make_unique<MoonrakerAPI>(client_, printer_state_);
    }

    ~PrintHistoryTestFixture() {
        client_.disconnect();
        api_.reset();
    }

  protected:
    MoonrakerClientMock client_;
    PrinterState printer_state_;
    std::unique_ptr<MoonrakerAPI> api_;
};

// get_history_list Tests

// get_history_list() releases the response DOM as soon as the jobs are built,
// because that document is the largest the app parses (714 KB / ~3.9 MB of heap
// for 500 jobs on a printer with real history). Everything read out of the
// response must therefore be read BEFORE the release — this pins that ordering,
// so moving the release earlier fails here instead of silently zeroing the
// count or truncating the jobs.
TEST_CASE_METHOD(PrintHistoryTestFixture, "get_history_list reads the response before releasing it",
                 "[history][api]") {
    std::atomic<bool> success_called{false};
    std::vector<PrintHistoryJob> captured_jobs;
    uint64_t captured_total = 0;

    api_->history().get_history_list(
        50, 0, 0.0, 0.0,
        [&](const std::vector<PrintHistoryJob>& jobs, uint64_t total) {
            captured_jobs = jobs;
            captured_total = total;
            success_called.store(true);
        },
        [&](const MoonrakerError&) {});

    for (int i = 0; i < 50 && !success_called.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(success_called.load());
    REQUIRE(captured_jobs.size() > 1);

    // The count comes straight off the DOM; releasing before reading it zeroes it.
    CHECK(captured_total > 0);
    CHECK(captured_total >= captured_jobs.size());

    // EVERY job must be fully populated, not just the first — a release that
    // landed mid-loop would leave later entries blank while the early ones pass.
    for (const auto& job : captured_jobs) {
        CHECK_FALSE(job.job_id.empty());
        CHECK_FALSE(job.filename.empty());
        CHECK(job.start_time > 0.0);
        // Derived display strings are built per job during the same walk.
        CHECK_FALSE(job.filament_str.empty());
    }
}

// get_history_totals Tests

// delete_history_job Tests

// PrintHistoryJob Parsing Tests

// A QIDI Q2 Moonraker copies slicer settings into metadata as JSON strings
// (prestonbrown/helixscreen#1713). This row is verbatim from a Q2.
TEST_CASE("Parse Q2 history row with string metadata", "[history][parsing][json_coercion]") {
    auto job_json = nlohmann::json::parse(R"({
        "job_id": "000002",
        "filename": "Foo (PETG).gcode.3mf",
        "status": "interrupted",
        "start_time": 1758000000.5,
        "end_time": null,
        "print_duration": 0.0,
        "total_duration": 0.8278,
        "filament_used": 0.0,
        "metadata": {
            "size": 51671,
            "layer_height": "0.2",
            "thumbnails": [
                {"width": 300, "height": 300, "size": 0,
                 "relative_path": ".thumbs/Foo-300x300.png"}
            ]
        },
        "exists": true
    })");

    PrintHistoryJob job = parse_history_job(job_json);

    CHECK(job.status == PrintJobStatus::ERROR);
    CHECK(job.end_time == 0.0);
    CHECK(job.total_duration == Catch::Approx(0.8278));
    CHECK(job.layer_height == Catch::Approx(0.2));
    CHECK(job.size_bytes == 51671);
    REQUIRE(job.thumbnails.size() == 1);
    CHECK(job.thumbnails[0].relative_path == ".thumbs/Foo-300x300.png");
}

TEST_CASE("History numeric fields accept JSON strings", "[history][parsing][json_coercion]") {
    auto job_json = nlohmann::json::parse(R"({
        "job_id": "000003",
        "status": "completed",
        "start_time": "1758000000.5",
        "end_time": "1758003600.5",
        "print_duration": "3500.25",
        "total_duration": "3600.5",
        "filament_used": "1234.5",
        "metadata": {
            "layer_count": "42",
            "layer_height": "0.2",
            "first_layer_extr_temp": "220",
            "first_layer_bed_temp": "60",
            "size": "711288",
            "modified": "1757990000.25"
        }
    })");

    PrintHistoryJob job = parse_history_job(job_json);

    CHECK(job.start_time == Catch::Approx(1758000000.5));
    CHECK(job.end_time == Catch::Approx(1758003600.5));
    CHECK(job.print_duration == Catch::Approx(3500.25));
    CHECK(job.total_duration == Catch::Approx(3600.5));
    CHECK(job.filament_used == Catch::Approx(1234.5));
    CHECK(job.layer_count == 42);
    CHECK(job.layer_height == Catch::Approx(0.2));
    CHECK(job.nozzle_temp == Catch::Approx(220.0));
    CHECK(job.bed_temp == Catch::Approx(60.0));
    CHECK(job.size_bytes == 711288);
    CHECK(job.modified == Catch::Approx(1757990000.25));
}

TEST_CASE("parse_history_job reads the object height", "[history][parsing]") {
    auto job_json = nlohmann::json::parse(
        R"({"job_id": "000010", "status": "completed", "metadata": {"object_height": 12.5}})");
    CHECK(parse_history_job(job_json).object_height == Catch::Approx(12.5));

    auto missing = nlohmann::json::parse(
        R"({"job_id": "000011", "status": "completed", "metadata": {"layer_height": 0.2}})");
    CHECK(parse_history_job(missing).object_height == 0.0);
}

TEST_CASE("History numeric fields default on null, missing, negative and garbage",
          "[history][parsing][json_coercion]") {
    auto job_json = nlohmann::json::parse(R"({
        "job_id": "000004",
        "status": "completed",
        "start_time": null,
        "print_duration": "garbage",
        "metadata": {
            "layer_count": "-1",
            "layer_height": null,
            "first_layer_extr_temp": "hot",
            "size": "-1",
            "modified": null
        }
    })");

    PrintHistoryJob job = parse_history_job(job_json);

    CHECK(job.start_time == 0.0);
    CHECK(job.end_time == 0.0);
    CHECK(job.print_duration == 0.0);
    CHECK(job.layer_count == 0);
    CHECK(job.layer_height == 0.0);
    CHECK(job.nozzle_temp == 0.0);
    CHECK(job.bed_temp == 0.0);
    CHECK(job.size_bytes == 0);
    CHECK(job.modified == 0.0);

    SECTION("a negative or out-of-range layer count does not wrap") {
        job_json["metadata"]["layer_count"] = -1;
        CHECK(parse_history_job(job_json).layer_count == 0);
        job_json["metadata"]["layer_count"] = 5000000000LL;
        CHECK(parse_history_job(job_json).layer_count == 0);
    }
}

TEST_CASE("Parse completed job correctly", "[history][parsing]") {
    auto job_json = nlohmann::json::parse(R"({
        "job_id": "000313",
        "filename": "Body744_ASA_1h40m.gcode",
        "status": "completed",
        "start_time": 1760570869.4063392,
        "end_time": 1760576647.4602716,
        "print_duration": 5481.505679905,
        "total_duration": 5778.059486547,
        "filament_used": 6170.388689999407,
        "exists": true,
        "metadata": {
            "slicer": "OrcaSlicer",
            "layer_count": 47,
            "layer_height": 0.2,
            "first_layer_extr_temp": 260.0,
            "first_layer_bed_temp": 90.0,
            "filament_type": "ASA;ASA;ASA;ASA"
        }
    })");

    PrintHistoryJob job = parse_history_job(job_json);

    REQUIRE(job.job_id == "000313");
    REQUIRE(job.filename == "Body744_ASA_1h40m.gcode");
    REQUIRE(job.status == PrintJobStatus::COMPLETED);
    REQUIRE(job.print_duration > 5400.0);
    REQUIRE(job.filament_used > 6000.0);
    REQUIRE(job.layer_count == 47);
    REQUIRE(job.layer_height == 0.2);
    REQUIRE(job.nozzle_temp == 260.0);
    REQUIRE(job.bed_temp == 90.0);
    REQUIRE(job.filament_type == "ASA;ASA;ASA;ASA");
    REQUIRE(job.exists == true);
}

// Real Voron Printer Data Tests

// Exact JSON response from curl to real Voron printer
static const char* kRealVoronHistory5Jobs = R"({
    "result": {
        "count": 5,
        "jobs": [
            {
                "job_id": "000313",
                "user": "_TRUSTED_USER_",
                "filename": "Body744_ASA_1h40m.gcode",
                "status": "completed",
                "start_time": 1760570869.4063392,
                "end_time": 1760576647.4602716,
                "print_duration": 5481.505679905,
                "total_duration": 5778.059486547,
                "filament_used": 6170.388689999407,
                "metadata": {
                    "slicer": "OrcaSlicer",
                    "slicer_version": "2.3.1",
                    "layer_count": 47,
                    "layer_height": 0.2,
                    "first_layer_extr_temp": 260.0,
                    "first_layer_bed_temp": 90.0,
                    "filament_type": "ASA;ASA;ASA;ASA",
                    "mmu_print": 1
                },
                "auxiliary_data": [
                    {"provider": "spoolman", "name": "spool_ids", "value": [5, null], "units": null}
                ],
                "exists": true
            },
            {
                "job_id": "000312",
                "status": "cancelled",
                "filename": "Body744_ASA_1h40m.gcode",
                "print_duration": 293.3458584309999,
                "filament_used": 285.66931999999963,
                "exists": true
            },
            {
                "job_id": "000311",
                "filename": "Belt_bracket_v6recovered_ASA_5h0m.gcode",
                "status": "klippy_shutdown",
                "print_duration": 0.0,
                "filament_used": 0.0,
                "metadata": {
                    "layer_count": 60,
                    "filament_type": "ASA;ASA;ASA;PLA"
                },
                "exists": true
            },
            {
                "job_id": "000310",
                "status": "klippy_shutdown",
                "filename": "lead screw cleaner handle remix.gcode",
                "print_duration": 0.0,
                "filament_used": 0.0,
                "exists": true
            },
            {
                "job_id": "00030F",
                "status": "completed",
                "filename": "Belt_bracket_v6recovered_ASA_5h0m.gcode",
                "print_duration": 17420.564048016007,
                "filament_used": 63183.214590007825,
                "auxiliary_data": [
                    {"provider": "spoolman", "name": "spool_ids", "value": [127, null, 86], "units": null}
                ],
                "exists": true
            }
        ]
    }
})";

// Status String Parsing Tests (production parse_job_status function)

TEST_CASE("Parse all Moonraker status strings", "[history][parsing]") {
    const std::pair<const char*, PrintJobStatus> rows[] = {
        {"completed", PrintJobStatus::COMPLETED},
        {"cancelled", PrintJobStatus::CANCELLED},
        {"error", PrintJobStatus::ERROR},
        {"klippy_shutdown", PrintJobStatus::ERROR},
        {"klippy_disconnect", PrintJobStatus::ERROR},
        {"server_exit", PrintJobStatus::ERROR},
        {"interrupted", PrintJobStatus::ERROR},
        {"in_progress", PrintJobStatus::IN_PROGRESS},
        {"printing", PrintJobStatus::IN_PROGRESS},
        {"", PrintJobStatus::UNKNOWN},
        {"paused", PrintJobStatus::UNKNOWN},
        {"COMPLETED", PrintJobStatus::UNKNOWN}, // case-sensitive
    };
    for (const auto& [word, status] : rows) {
        CAPTURE(word);
        CHECK(parse_job_status(word) == status);
    }
}

// Threading

// parse_history_job runs on the WebSocket thread while the language and time
// format change on the main thread: under TSan this reports any setting,
// subject or locale state the parser reads.
TEST_CASE_METHOD(LVGLTestFixture,
                 "parse_history_job on a background thread races no settings change",
                 "[history][threading]") {
    auto& display = DisplaySettingsManager::instance();
    const TimeFormat saved_format = display.get_time_format();
    const nlohmann::json job_json = {
        {"job_id", "0001"}, {"start_time", 1733063400.0}, {"filament_used", 1234.0}};

    std::atomic<bool> done{false};
    std::atomic<int> complete{0};
    std::thread worker([&]() {
        for (int i = 0; i < 400; ++i) {
            const PrintHistoryJob job = parse_history_job(job_json);
            complete += job.job_id == "0001" && job.filament_str == "1.2m";
        }
        done = true;
    });
    for (int i = 0; !done; ++i) {
        helix::locale::locale_set_language(i % 2 ? "fr" : "en");
        display.set_time_format(i % 2 ? TimeFormat::HOUR_24 : TimeFormat::HOUR_12);
    }
    worker.join();
    helix::locale::locale_set_language("en");
    display.set_time_format(saved_format);
    REQUIRE(complete == 400);
}
