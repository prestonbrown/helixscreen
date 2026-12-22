// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_preprint_predictor.cpp
 * @brief Unit tests for PreprintPredictor weighted averages
 *
 * Tests pure prediction logic without LVGL or Config dependencies.
 */

#include "../test_helpers/preprint_config_scope.h"
#include "preprint_predictor.h"
#include "printer_state.h"

#include <optional>
#include <set>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("PreprintPredictor: defaults without history", "[print][predictor]") {
    PreprintPredictor predictor;

    // Empty predictor has no predictions (entries-based)
    REQUIRE_FALSE(predictor.has_predictions());
    // But default phase durations are still available via predicted_phases()
    auto defaults = predictor.predicted_phases();
    REQUIRE_FALSE(defaults.empty());
    REQUIRE(predictor.predicted_total() > 0);
}

TEST_CASE("PreprintPredictor: homing estimate never drops below the floor", "[print][predictor]") {
    PreprintPredictor predictor;
    const int homing = static_cast<int>(PrintStartPhase::HOMING);

    SECTION("history that barely saw homing") {
        predictor.load_entries({{120, 1700000000, {{homing, 3}}}});
        REQUIRE(predictor.predicted_homing_seconds() == PreprintPredictor::kMinHomingSeconds);
    }

    SECTION("history with no homing phase at all") {
        predictor.load_entries(
            {{120, 1700000000, {{static_cast<int>(PrintStartPhase::BED_MESH), 60}}}});
        REQUIRE(predictor.predicted_homing_seconds() == PreprintPredictor::kMinHomingSeconds);
    }

    SECTION("history with a real homing time") {
        predictor.load_entries({{120, 1700000000, {{homing, 45}}}});
        REQUIRE(predictor.predicted_homing_seconds() == 45);
    }
}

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

TEST_CASE("PreprintPredictor: phases appearing in subset of entries", "[print][predictor]") {
    PreprintPredictor predictor;
    predictor.load_entries({
        {100, 1700000000, {{2, 20}, {3, 80}}},           // has homing + heating
        {100, 1700000001, {{2, 25}}},                    // only homing
        {100, 1700000002, {{2, 30}, {3, 100}, {7, 40}}}, // homing + heating + mesh
    });

    auto phases = predictor.predicted_phases();

    // Phase 2 (homing): all three entries, newest=30 dominates
    REQUIRE(phases[2] >= 24);
    REQUIRE(phases[2] <= 30);

    // Phase 3 (heating): entries 0 and 2 only, newest=100 dominates
    REQUIRE(phases[3] >= 85);
    REQUIRE(phases[3] <= 100);

    // Phase 7 (mesh): only entry 2 — 100% of its weight
    REQUIRE(phases[7] == 40);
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

TEST_CASE("PreprintPredictor MAD anomaly rejection", "[preprint_predictor]") {
    PreprintPredictor predictor;
    int64_t base_time = 1700000000;
    std::vector<PreprintEntry> entries;
    int mesh_phase = static_cast<int>(PrintStartPhase::BED_MESH);
    for (int i = 0; i < 4; i++) {
        PreprintEntry e;
        e.total_seconds = 90;
        e.timestamp = base_time + i * 3600;
        e.phase_durations[mesh_phase] = 85 + i * 3;
        entries.push_back(e);
    }
    PreprintEntry anomaly;
    anomaly.total_seconds = 800;
    anomaly.timestamp = base_time + 5 * 3600;
    anomaly.phase_durations[mesh_phase] = 800;
    entries.push_back(anomaly);
    predictor.load_entries(entries);
    auto phases = predictor.predicted_phases();
    REQUIRE(phases[mesh_phase] < 120);
}

// estimate(): the model the countdown and the print details share

TEST_CASE("PreprintPredictor: estimate without history sums heating and default phases",
          "[print][predictor][estimate]") {
    PreprintConfigScope config;
    PreprintPredictor predictor;
    const int homing = static_cast<int>(PrintStartPhase::HOMING);
    const int nozzle = static_cast<int>(PrintStartPhase::HEATING_NOZZLE);
    const int bed = static_cast<int>(PrintStartPhase::HEATING_BED);
    const int mesh = static_cast<int>(PrintStartPhase::BED_MESH);

    float phases = 0.0f;
    for (const auto& [phase, secs] : PreprintPredictor::default_phase_durations()) {
        phases += phase == homing ? std::max(secs, PreprintPredictor::kMinHomingSeconds) : secs;
    }

    SECTION("heating sits on top of the phases") {
        const auto e = predictor.estimate({100.0f, 70.0f, true});
        CHECK(e.durations.at(nozzle) == 100.0f);
        CHECK(e.durations.at(bed) == 70.0f);
        CHECK(e.total_seconds == 170.0f + phases);
    }

    SECTION("an unknown nozzle target holds the placeholder") {
        const auto e = predictor.estimate({0.0f, 70.0f, false});
        CHECK(e.durations.at(nozzle) == PreprintPredictor::kUnknownNozzleHeatSeconds);
        CHECK(e.total_seconds == 70.0f + PreprintPredictor::kUnknownNozzleHeatSeconds + phases);
    }

    SECTION("a skipped phase leaves") {
        const auto e = predictor.estimate({0.0f, 0.0f, true}, {{mesh, false}});
        CHECK(e.durations.count(mesh) == 0);
        CHECK(e.total_seconds == phases - PreprintPredictor::default_phase_durations().at(mesh));
    }
}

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

TEST_CASE("PreprintPredictor: a bed at 40C starts warm, below it cold", "[print][predictor]") {
    CHECK(PreprintPredictor::temp_bucket_for(25.0f) == 1);
    CHECK(PreprintPredictor::temp_bucket_for(39.9f) == 1);
    CHECK(PreprintPredictor::temp_bucket_for(40.0f) == 2);
    CHECK(PreprintPredictor::temp_bucket_for(60.0f) == 2);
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
