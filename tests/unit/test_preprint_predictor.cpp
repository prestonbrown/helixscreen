// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/preprint_config_scope.h"
#include "config.h"
#include "preprint_checklist.h"
#include "preprint_predictor.h"
#include "print_start_phase.h"
#include "printer_state.h"

#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

    predictor.load_entries({{100, 1900000000, {{2, 5}}}}); // a reload replaces
    CHECK(predictor.get_entries().size() == 1);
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

    // The newer start weighs more, so the mean sits below the 340 midpoint.
    CHECK(predictor.predicted_total() > 280);
    CHECK(predictor.predicted_total() < 340);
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

    in.done_in_order.push_back(P::HOMING); // duplicate ignored
    CHECK(build_preprint_checklist(in).size() == kPreprintChecklistMaxRows);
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

TEST_CASE("Preprint history: entries serialize with phase names as keys",
          "[print][predictor][history]") {
    const PreprintEntry entry{300,
                              1700000000,
                              {{static_cast<int>(P::HOMING), 31},
                               {static_cast<int>(P::SOAKING), 240},
                               {static_cast<int>(P::QGL), 62},
                               {static_cast<int>(P::PURGING), 16}},
                              2,
                              PreprintWindow::HostPreStart};
    const json out = PreprintPredictor::entries_to_json({entry});
    REQUIRE(out.size() == 1);
    CHECK(out[0]["phases"] == json{{"HOMING", 31}, {"SOAKING", 240}, {"QGL", 62}, {"PURGING", 16}});
    CHECK(out[0]["total"] == 300);
    CHECK(out[0]["timestamp"] == 1700000000);
    CHECK(out[0]["temp_bucket"] == 2);
    CHECK(out[0]["window"] == static_cast<int>(PreprintWindow::HostPreStart));
}

TEST_CASE("Preprint history: a population is trimmed to its newest MAX_ENTRIES",
          "[print][predictor][history]") {
    PreprintConfigScope config;
    const auto store = [](int total, int bucket, PreprintWindow window) {
        PreprintPredictor::append_to_config({total, 1700000000 + total, {}, bucket, window});
    };
    store(7, 2, PreprintWindow::HostPreStart);
    store(8, 1, PreprintWindow::PrinterEdge);
    std::vector<int> want = {7, 8};
    for (int i = 0; i <= PreprintPredictor::MAX_ENTRIES; ++i) {
        store(300 + i, 1, PreprintWindow::HostPreStart);
        want.push_back(300 + i);
    }
    want.erase(want.begin() + 2); // the oldest of the full population
    std::vector<int> kept;
    for (const auto& e : PreprintPredictor::load_entries_from_config()) {
        kept.push_back(e.total_seconds);
    }
    CHECK(kept == want);
}
