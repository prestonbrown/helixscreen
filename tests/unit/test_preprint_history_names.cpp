// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_preprint_history_names.cpp
 * @brief The on-disk shape of a prediction-history entry's "phases" object,
 * and how a new entry joins the stored history.
 *
 * Phases are stored by name. A name is stable across a phase being inserted in
 * the middle of the enum; an ordinal is not, and a stored ordinal read back
 * under a renumbered enum attributes a measured duration to the wrong phase.
 *
 * The loader has to survive documents it does not fully understand: a config
 * written by a newer build names phases this build has never heard of, and
 * dropping the whole entry over one such key would throw away the history a
 * user's ETA is built from.
 */

#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "preprint_predictor.h"
#include "print_start_phase.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;
using namespace helix;

namespace {

/// Points Config::get_instance() at a Config this test owns, so the history
/// document under test cannot leak into another test's singleton.
class HistoryConfigFixture {
  protected:
    Config config;
    Config* saved_instance_ = nullptr;
    std::string temp_dir;

    void seed_entries(const json& entries) {
        ConfigTestAccess::data(config) = json{{"config_version", helix::kCurrentConfigVersion},
                                              {"active_printer_id", "voron"},
                                              {"print_start_history", {{"entries", entries}}}};
    }

  public:
    HistoryConfigFixture() {
        temp_dir =
            (fs::temp_directory_path() / ("helix_history_names_" + std::to_string(::getpid())))
                .string();
        fs::remove_all(temp_dir);
        fs::create_directories(temp_dir);
        ConfigTestAccess::path(config) = temp_dir + "/settings.json";
        saved_instance_ = ConfigTestAccess::instance_ref();
        ConfigTestAccess::instance_ref() = &config;
    }
    ~HistoryConfigFixture() {
        ConfigTestAccess::instance_ref() = saved_instance_;
        fs::remove_all(temp_dir);
    }
};

int phase_key(PrintStartPhase phase) {
    return static_cast<int>(phase);
}

} // namespace

TEST_CASE_METHOD(HistoryConfigFixture, "Preprint history: named phases load onto their enum values",
                 "[print][predictor][history]") {
    seed_entries(json::array({json{
        {"total", 300},
        {"timestamp", 1700000000},
        {"temp_bucket", 1},
        {"phases",
         {{"HOMING", 31}, {"SOAKING", 240}, {"QGL", 62}, {"BED_MESH", 93}, {"PURGING", 16}}}}}));

    const auto entries = PreprintPredictor::load_entries_from_config();
    REQUIRE(entries.size() == 1);

    const auto& durations = entries[0].phase_durations;
    CHECK(durations.at(phase_key(PrintStartPhase::HOMING)) == 31);
    CHECK(durations.at(phase_key(PrintStartPhase::SOAKING)) == 240);
    CHECK(durations.at(phase_key(PrintStartPhase::QGL)) == 62);
    CHECK(durations.at(phase_key(PrintStartPhase::BED_MESH)) == 93);
    CHECK(durations.at(phase_key(PrintStartPhase::PURGING)) == 16);
    CHECK(entries[0].total_seconds == 300);
}

TEST_CASE_METHOD(HistoryConfigFixture,
                 "Preprint history: a phase key this build cannot name is skipped",
                 "[print][predictor][history]") {
    // A newer build's phase name, and the ordinal an unmigrated document holds:
    // reading "5" as a phase index would misattribute the time. The known phases
    // beside either one are real measurements.
    for (const char* key : {"FUTURE_PHASE", "5"}) {
        CAPTURE(key);
        seed_entries(json::array({json{{"total", 120},
                                       {"timestamp", 1700000000},
                                       {"temp_bucket", 1},
                                       {"phases", {{key, 62}, {"BED_MESH", 40}}}}}));

        const auto entries = PreprintPredictor::load_entries_from_config();
        REQUIRE(entries.size() == 1);
        CHECK(entries[0].total_seconds == 120);
        CHECK(entries[0].phase_durations.size() == 1);
        CHECK(entries[0].phase_durations.at(phase_key(PrintStartPhase::BED_MESH)) == 40);
    }
}

TEST_CASE("Preprint history: entries serialize with phase names as keys",
          "[print][predictor][history]") {
    PreprintEntry entry;
    entry.total_seconds = 300;
    entry.timestamp = 1700000000;
    entry.temp_bucket = 2;
    entry.window = PreprintWindow::HostPreStart;
    entry.phase_durations = {
        {phase_key(PrintStartPhase::HOMING), 31},
        {phase_key(PrintStartPhase::SOAKING), 240},
        {phase_key(PrintStartPhase::QGL), 62},
        {phase_key(PrintStartPhase::PURGING), 16},
    };

    const json out = PreprintPredictor::entries_to_json({entry});
    REQUIRE(out.is_array());
    REQUIRE(out.size() == 1);

    const json phases = out[0]["phases"];
    INFO("serialized phases: " << phases.dump());
    CHECK(phases.value("HOMING", -1) == 31);
    CHECK(phases.value("SOAKING", -1) == 240);
    CHECK(phases.value("QGL", -1) == 62);
    CHECK(phases.value("PURGING", -1) == 16);

    // A number as a key is the format this replaces; seeing one back means a
    // caller wrote an ordinal that the next enum insertion would re-point.
    for (auto it = phases.begin(); it != phases.end(); ++it) {
        CAPTURE(it.key());
        CHECK(it.key().find_first_of("0123456789") == std::string::npos);
    }

    CHECK(out[0]["total"] == 300);
    CHECK(out[0]["timestamp"] == 1700000000);
    CHECK(out[0]["temp_bucket"] == 2);
    CHECK(out[0]["window"] == static_cast<int>(PreprintWindow::HostPreStart));
}

namespace {

json stored_entry(int total, int64_t timestamp, int bucket, int window) {
    json e{{"total", total}, {"timestamp", timestamp}, {"phases", {{"HOMING", 20}}}};
    if (bucket > 0) {
        e["temp_bucket"] = bucket;
    }
    if (window > 0) {
        e["window"] = window;
    }
    return e;
}

PreprintEntry new_entry(int total, int bucket, PreprintWindow window) {
    PreprintEntry e;
    e.total_seconds = total;
    e.timestamp = 1800000000;
    e.phase_durations[phase_key(PrintStartPhase::HOMING)] = 25;
    e.temp_bucket = bucket;
    e.window = window;
    return e;
}

int count_total(const std::vector<PreprintEntry>& entries, int total) {
    return static_cast<int>(std::count_if(entries.begin(), entries.end(), [total](const auto& e) {
        return e.total_seconds == total;
    }));
}

} // namespace

TEST_CASE_METHOD(HistoryConfigFixture,
                 "Preprint history: appending keeps the other window and legacy entries once",
                 "[print][predictor][history]") {
    const int printer_edge = static_cast<int>(PreprintWindow::PrinterEdge);
    seed_entries(json::array({stored_entry(90, 1700000000, 0, 0),
                              stored_entry(100, 1700000001, 1, printer_edge),
                              stored_entry(101, 1700000002, 1, printer_edge)}));

    PreprintPredictor::append_to_config(new_entry(500, 1, PreprintWindow::HostPreStart));
    PreprintPredictor::append_to_config(new_entry(210, 1, PreprintWindow::PrinterEdge));

    const auto entries = PreprintPredictor::load_entries_from_config();
    REQUIRE(entries.size() == 5);
    for (int total : {90, 100, 101, 500, 210}) {
        CAPTURE(total);
        CHECK(count_total(entries, total) == 1);
    }
}

TEST_CASE_METHOD(HistoryConfigFixture,
                 "Preprint history: a population is trimmed to its newest MAX_ENTRIES",
                 "[print][predictor][history]") {
    const int host = static_cast<int>(PreprintWindow::HostPreStart);
    json seeded = json::array({stored_entry(7, 1600000000, 2, host)});
    for (int i = 0; i < PreprintPredictor::MAX_ENTRIES; ++i) {
        seeded.push_back(stored_entry(300 + i, 1700000000 + i, 1, host));
    }
    seed_entries(seeded);

    PreprintPredictor::append_to_config(new_entry(999, 1, PreprintWindow::HostPreStart));

    const auto entries = PreprintPredictor::load_entries_from_config();
    CHECK(entries.size() == static_cast<size_t>(PreprintPredictor::MAX_ENTRIES) + 1);
    CHECK(count_total(entries, 300) == 0);
    CHECK(count_total(entries, 999) == 1);
    CHECK(count_total(entries, 7) == 1);
}
