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

// PrintHistoryJob Parsing Tests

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
