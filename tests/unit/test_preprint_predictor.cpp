// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/preprint_config_scope.h"
#include "config.h"
#include "preprint_checklist.h"
#include "preprint_predictor.h"
#include "print_start_phase.h"
#include "printer_state.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("PreprintPredictor: single entry uses 100% weight", "[print][predictor]") {
    PreprintPredictor predictor;
    predictor.load_entries({{185, 1700000000, {{2, 25}, {3, 90}, {7, 30}, {9, 20}}}});

    REQUIRE(predictor.has_predictions());
    // predicted_total() returns wall-clock total_seconds (185), not phase sum.
    // The 20s gap vs phase sum (165) represents unmapped/heating time.
    REQUIRE(predictor.predicted_total() == 185);

    auto phases = predictor.predicted_phases();
    REQUIRE(phases[2] == 25);
    REQUIRE(phases[3] == 90);
    REQUIRE(phases[7] == 30);
    REQUIRE(phases[9] == 20);
}

TEST_CASE("PreprintPredictor: two entries favor newer entry", "[print][predictor]") {
    PreprintPredictor predictor;
    predictor.load_entries({
        {100, 1700000000, {{2, 20}}}, // older: lower weight
        {100, 1700000001, {{2, 30}}}, // newer: higher weight
    });

    auto phases = predictor.predicted_phases();
    // Exponential weighting: newer entry dominates
    // Prediction should be between 20 and 30, closer to 30
    REQUIRE(phases[2] > 24);
    REQUIRE(phases[2] <= 30);
}

TEST_CASE("PreprintPredictor: only the newest MAX_ENTRIES are kept", "[print][predictor]") {
    PreprintPredictor predictor;
    std::vector<PreprintEntry> entries;
    for (int i = 0; i < PreprintPredictor::MAX_ENTRIES + 5; i++) {
        entries.push_back({100, 1700000000 + i, {{2, 10 + i}}});
    }
    predictor.load_entries(entries);
    const auto expect = [&](int oldest, int newest) {
        const auto kept = predictor.get_entries();
        REQUIRE(kept.size() == static_cast<size_t>(PreprintPredictor::MAX_ENTRIES));
        CHECK(kept.front().phase_durations.at(2) == oldest);
        CHECK(kept.back().phase_durations.at(2) == newest);
    };
    expect(15, 24);

    predictor.add_entry({100, 1800000000, {{2, 99}}});
    expect(16, 99);
}

TEST_CASE("PreprintPredictor: load_entries replaces existing data", "[print][predictor]") {
    PreprintPredictor predictor;
    predictor.load_entries({{100, 1700000000, {{2, 50}}}});
    // predicted_total() returns wall-clock total_seconds, not phase sum
    REQUIRE(predictor.predicted_total() == 100);

    predictor.load_entries({{80, 1700000001, {{3, 30}}}});
    REQUIRE(predictor.predicted_total() == 80);

    auto phases = predictor.predicted_phases();
    REQUIRE(phases.count(2) == 0); // Old data gone
    REQUIRE(phases[3] == 30);
}

// The window is the printer's own print-start edge, or user commit, which puts a
// host-side pre-start block inside the measurement. The two differ by minutes, so
// they are never averaged together.
TEST_CASE("PreprintPredictor: history is filtered by temperature bucket and window",
          "[print][predictor]") {
    using W = PreprintWindow;
    struct Row {
        const char* name;
        int bucket;
        W window;
        int want_bucket; ///< 0 asks for every bucket
        W want_window;
        bool kept;
    };
    // An entry with no window predates commit arming, so it measured a printer edge.
    const Row rows[] = {
        {"same bucket", 200, W::Unknown, 200, W::Unknown, true},
        {"other bucket", 250, W::Unknown, 200, W::Unknown, false},
        {"no entry in the bucket", 200, W::Unknown, 225, W::Unknown, false},
        {"no bucket filter", 250, W::Unknown, 0, W::Unknown, true},
        {"legacy bucket matches any", 0, W::Unknown, 250, W::Unknown, true},
        {"host query, host entry", 1, W::HostPreStart, 1, W::HostPreStart, true},
        {"host query, edge entry", 1, W::PrinterEdge, 1, W::HostPreStart, false},
        {"edge query, edge entry", 1, W::PrinterEdge, 1, W::PrinterEdge, true},
        {"edge query, host entry", 1, W::HostPreStart, 1, W::PrinterEdge, false},
        {"edge query, legacy window", 1, W::Unknown, 1, W::PrinterEdge, true},
        {"host query, legacy window", 1, W::Unknown, 1, W::HostPreStart, false},
        {"right window, wrong bucket", 2, W::HostPreStart, 1, W::HostPreStart, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PreprintPredictor predictor;
        predictor.load_entries({{300, 1700000000, {{2, 20}}, row.bucket, row.window}},
                               row.want_bucket, row.want_window);
        CHECK(predictor.get_entries().size() == (row.kept ? 1u : 0u));
    }
}

// estimate(): the model the countdown and the print details share

TEST_CASE("PreprintPredictor: estimate with history takes the recorded wall clock",
          "[print][predictor][estimate]") {
    PreprintConfigScope config;
    const int homing = static_cast<int>(PrintStartPhase::HOMING);
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);
    const int qgl = static_cast<int>(PrintStartPhase::QGL);

    PreprintEntry e;
    e.total_seconds = 400;
    e.timestamp = 1000;
    e.phase_durations = {{homing, 30}, {mesh, 120}};
    PreprintPredictor predictor;
    predictor.add_entry(e);

    SECTION("heating is already inside the recorded total") {
        const auto est = predictor.estimate({100.0f, 70.0f, true});
        CHECK(est.total_seconds == 400.0f);
        CHECK(est.durations.at(mesh) == 120.0f);
        CHECK(est.durations.at(static_cast<int>(PrintStartPhase::HEATING_BED)) == 70.0f);
    }

    SECTION("a skipped phase comes off the wall clock") {
        CHECK(predictor.estimate({}, {{mesh, false}}).total_seconds == 280.0f);
    }

    SECTION("a phase the start runs adds nothing: the wall clock already holds it") {
        // AD5M-style: the matcher never named the mesh, the option is on.
        const auto est = predictor.estimate({}, {{qgl, true}, {mesh, true}});
        CHECK(est.durations.count(qgl) == 0);
        CHECK(est.total_seconds == 400.0f);
    }
}

TEST_CASE("PreprintPredictor: a skipped phase takes off its share of the whole window",
          "[print][predictor][estimate]") {
    PreprintConfigScope config;
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);

    // The older start meshed for 120s, the newer one did not; each spent 280s
    // on everything else, so skipping the mesh leaves 280s whatever the weights.
    PreprintEntry meshed;
    meshed.total_seconds = 400;
    meshed.timestamp = 1000;
    meshed.phase_durations = {{mesh, 120}};
    PreprintEntry unmeshed;
    unmeshed.total_seconds = 280;
    unmeshed.timestamp = 2000;
    PreprintPredictor predictor;
    predictor.add_entry(meshed);
    predictor.add_entry(unmeshed);

    REQUIRE(predictor.predicted_total() > 280);
    CHECK(predictor.estimate({}, {{mesh, false}}).total_seconds ==
          Catch::Approx(280.0f).margin(0.5f));
}

TEST_CASE("PreprintPredictor: a phase turned on that no start in the window ran adds its default",
          "[print][predictor][estimate]") {
    PreprintConfigScope config;
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);
    const float mesh_s = static_cast<float>(PreprintPredictor::generic_phase_durations().at(mesh));
    const auto entry = [](int64_t timestamp, std::optional<std::set<int>> skipped) {
        PreprintEntry e;
        e.total_seconds = 300;
        e.timestamp = timestamp;
        e.skipped_phases = std::move(skipped);
        return e;
    };
    PreprintPredictor predictor;

    SECTION("every start skipped it: the default joins the wall clock") {
        predictor.add_entry(entry(1000, std::set<int>{mesh}));
        predictor.add_entry(entry(2000, std::set<int>{mesh}));
        const auto est = predictor.estimate({}, {{mesh, true}});
        CHECK(est.durations.at(mesh) == mesh_s);
        CHECK(est.total_seconds == 300.0f + mesh_s);
    }

    SECTION("the matcher missed it: a start that did not skip it adds nothing") {
        predictor.add_entry(entry(1000, std::set<int>{}));
        CHECK(predictor.estimate({}, {{mesh, true}}).total_seconds == 300.0f);
    }

    SECTION("one start in the window ran it: nothing is added") {
        predictor.add_entry(entry(1000, std::set<int>{mesh}));
        predictor.add_entry(entry(2000, std::set<int>{}));
        CHECK(predictor.estimate({}, {{mesh, true}}).total_seconds == 300.0f);
    }

    SECTION("an entry that recorded nothing is unknown: nothing is added") {
        predictor.add_entry(entry(1000, std::set<int>{mesh}));
        predictor.add_entry(entry(2000, std::nullopt));
        CHECK(predictor.estimate({}, {{mesh, true}}).total_seconds == 300.0f);
    }
}

TEST_CASE("PreprintPredictor: skipped phases and heating round-trip through the stored history",
          "[print][predictor]") {
    PreprintConfigScope config;
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);
    const int qgl = static_cast<int>(PrintStartPhase::QGL);
    struct Row {
        std::optional<std::set<int>> skipped;
        std::optional<int> heating;
    };
    const Row rows[] = {{std::set<int>{mesh, qgl}, 470}, {std::set<int>{}, std::nullopt}, {}};
    for (const Row& row : rows) {
        PreprintEntry e;
        e.total_seconds = 300;
        e.timestamp = 1000;
        e.skipped_phases = row.skipped;
        e.heating_seconds = row.heating;
        PreprintPredictor::append_to_config(e);
    }

    const auto loaded = PreprintPredictor::load_entries_from_config();
    REQUIRE(loaded.size() == 3);
    for (size_t i = 0; i < loaded.size(); ++i) {
        CAPTURE(i);
        CHECK(loaded[i].skipped_phases == rows[i].skipped);
        CHECK(loaded[i].heating_seconds == rows[i].heating);
    }
}

// Heating-aware totals
TEST_CASE("PreprintPredictor: the estimate prices this start's own heating", "[print][predictor]") {
    struct Past {
        int total;
        std::optional<int> heating; ///< nullopt: an entry from before it was recorded
    };
    struct Row {
        const char* name;
        std::vector<Past> history;
        int nozzle;
        int bed;
        bool nozzle_known;
        float seconds;
    };
    const std::vector<Past> split = {{894, 470}};
    const std::vector<Past> legacy = {{405, std::nullopt}};
    const Row rows[] = {
        {"same heating replays the total", split, 200, 270, true, 894},
        {"cheaper heating", split, 50, 200, true, 674},
        {"never below its own heating", split, 300, 300, true, 1024},
        {"no targets known pays the learned heating", split, 0, 0, false, 894},
        // 600 s of bed plus the unknown nozzle's 60 s placeholder.
        {"a bed priced above the learned heating", split, 0, 600, false, 1084},
        {"targets already reached", split, 0, 0, true, 424},
        {"legacy floored by this heating", legacy, 58, 412, true, 470},
        {"legacy kept when heating is cheap", legacy, 30, 100, true, 405},
        {"mixed history splits only what recorded it",
         {{405, std::nullopt}, {894, 470}},
         50,
         200,
         true,
         674},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PreprintPredictor predictor;
        int64_t timestamp = 1000;
        for (const Past& past : row.history) {
            PreprintEntry e;
            e.total_seconds = past.total;
            e.timestamp = timestamp += 1000;
            e.heating_seconds = past.heating;
            predictor.add_entry(e);
        }
        PreprintHeating h;
        h.nozzle_seconds = row.nozzle;
        h.bed_seconds = row.bed;
        h.nozzle_target_known = row.nozzle_known;
        CHECK(predictor.estimate(h, {}).total_seconds == row.seconds);
    }
}

using P = PrintStartPhase;

TEST_CASE("over eight rows drops oldest done, never current", "[preprint_checklist]") {
    PreprintChecklistInput in;
    in.done_in_order = {P::HOMING,         P::HEATING_BED, P::SOAKING,
                        P::HEATING_NOZZLE, P::QGL,         P::Z_TILT};
    in.current = P::BED_MESH;
    in.expected_order = {P::CLEANING, P::PURGING};
    // 6 done + current + 2 upcoming = 9 rows
    auto rows = build_preprint_checklist(in);
    REQUIRE(rows.size() == kPreprintChecklistMaxRows);
    CHECK(rows[0].phase == P::HEATING_BED);
    CHECK(preprint_step_position(rows).index == 6);

    PreprintChecklistInput cur_last;
    cur_last.done_in_order = in.done_in_order;
    cur_last.current = P::BED_MESH;
    cur_last.expected_order = {P::CLEANING, P::PURGING};
    cur_last.done_in_order.push_back(P::HOMING); // duplicate ignored
    CHECK(build_preprint_checklist(cur_last).size() == kPreprintChecklistMaxRows);
}

// The on-disk shape of a prediction-history entry's "phases" object,
// and how a new entry joins the stored history.
//
// Phases are stored by name. A name is stable across a phase being inserted in
// the middle of the enum; an ordinal is not, and a stored ordinal read back
// under a renumbered enum attributes a measured duration to the wrong phase.
//
// The loader has to survive documents it does not fully understand: a config
// written by a newer build names phases this build has never heard of, and
// dropping the whole entry over one such key would throw away the history a
// user's ETA is built from.

namespace fs = std::filesystem;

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
