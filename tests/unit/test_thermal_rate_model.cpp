// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/thermal_rate_model.h"

#include <algorithm>

#include "../catch_amalgamated.hpp"

TEST_CASE("ThermalRateModel rate priority, seeding, estimate and save blend", "[thermal_rate]") {
    ThermalRateModel model;
    model.reset(25.0f);

    // Nothing measured: the default, then history, and nothing to save either way.
    REQUIRE(model.best_rate() == Catch::Approx(ThermalRateModel::kFallbackDefaultRate));
    model.set_default_rate(1.5f);
    REQUIRE(model.best_rate() == Catch::Approx(1.5f));
    REQUIRE(model.climb_rate() == Catch::Approx(1.5f));
    REQUIRE(model.blended_rate_for_save() == 0.0f);
    ThermalRateModel remembered;
    remembered.reset(25.0f);
    remembered.set_default_rate(1.5f);
    remembered.load_history(6.4f);
    REQUIRE(remembered.best_rate() == Catch::Approx(6.4f));
    REQUIRE(remembered.climb_rate() == Catch::Approx(6.4f));
    REQUIRE(remembered.estimate_seconds(30.0f, 105.0f) == Catch::Approx(75.0f * 6.4f));
    REQUIRE(remembered.blended_rate_for_save() == 0.0f);

    // A seed needs 5 C of movement from the start.
    ThermalRateModel creeping;
    creeping.reset(25.0f);
    creeping.record_sample(25.0f, 1000);
    creeping.record_sample(26.5f, 2000);
    creeping.record_sample(28.0f, 4000);
    REQUIRE_FALSE(creeping.measured_rate().has_value());
    // 6 C in 7 s.
    creeping.record_sample(31.0f, 8000);
    REQUIRE(creeping.measured_rate().value_or(0.0f) == Catch::Approx(7.0f / 6.0f).margin(0.1f));

    // 6 C in 6 s: 1.0 s/C, which beats history.
    model.record_sample(25.0f, 1000);
    model.record_sample(31.0f, 7000);
    REQUIRE(model.best_rate() == Catch::Approx(1.0f).margin(0.05f));
    REQUIRE(model.estimate_seconds(150.0f, 200.0f) == Catch::Approx(50.0f).margin(1.0f));
    REQUIRE(model.estimate_seconds(200.0f, 200.0f) == 0.0f);
    REQUIRE(model.estimate_seconds(210.0f, 200.0f) == 0.0f);
    model.load_history(2.0f);
    REQUIRE(model.best_rate() == Catch::Approx(1.0f).margin(0.05f));
    // Save blends 0.7 measured with 0.3 history.
    REQUIRE(model.blended_rate_for_save() == Catch::Approx(1.3f).margin(0.05f));
    ThermalRateModel unremembered;
    unremembered.reset(25.0f);
    unremembered.record_sample(25.0f, 1000);
    unremembered.record_sample(31.0f, 7000);
    REQUIRE(unremembered.blended_rate_for_save() == Catch::Approx(1.0f).margin(0.05f));
}

TEST_CASE("ThermalRateModel leaves a hold between two climbs out of the rate it keeps",
          "[thermal_rate]") {
    // A nozzle heated to a probing temperature, held there for five minutes,
    // then heated to print temperature: 0.5 s/C on both climbs, sampled every
    // 5s as the pre-print collector does.
    ThermalRateModel model;
    model.reset(30.0f);
    uint32_t tick = 5000;
    float temp = 30.0f;
    for (; temp < 130.0f; tick += 5000, temp += 10.0f) {
        model.record_sample(temp, tick);
    }
    for (int i = 0; i < 60; ++i, tick += 5000) {
        model.record_sample(130.0f + ((i % 2 == 0) ? 0.3f : -0.3f), tick);
    }
    for (temp = 140.0f; temp <= 230.0f; tick += 5000, temp += 10.0f) {
        model.record_sample(temp, tick);
    }

    CAPTURE(model.blended_rate_for_save(), model.measured_rate().value_or(-1.0f));
    REQUIRE(model.blended_rate_for_save() == Catch::Approx(0.5f).margin(0.1f));
    REQUIRE(model.measured_rate().value_or(0.0f) == Catch::Approx(0.5f).margin(0.1f));
}

TEST_CASE("ThermalRateModel keeps the rate of the whole climb, not its last approach",
          "[thermal_rate]") {
    // A bed climbs 60C at 0.5 s/C, then crawls its last 10C at 5 s/C: 80s for
    // 70C over the whole climb.
    ThermalRateModel model;
    model.reset(30.0f);
    uint32_t tick = 5000;
    for (float temp = 30.0f; temp <= 90.0f; tick += 5000, temp += 10.0f) {
        model.record_sample(temp, tick);
    }
    tick += 5000;
    for (float temp = 92.0f; temp <= 100.0f; tick += 10000, temp += 2.0f) {
        model.record_sample(temp, tick);
    }

    CAPTURE(model.blended_rate_for_save(), model.climb_rate(), model.best_rate());
    REQUIRE(model.blended_rate_for_save() == Catch::Approx(80.0f / 70.0f).margin(0.15f));
    REQUIRE(model.climb_rate() == Catch::Approx(80.0f / 70.0f).margin(0.15f));
    REQUIRE(model.estimate_seconds(30.0f, 100.0f) == Catch::Approx(80.0f).margin(10.0f));
    // The rate for the degrees just ahead stays the tail's.
    REQUIRE(model.best_rate() > 3.0f);
}

TEST_CASE("ThermalRateModel leaves a heater warming with no target out of the climb",
          "[thermal_rate]") {
    // The nozzle warms 0.5C every 5s for five minutes beside a heating bed,
    // target 0, then its target is set and it climbs at 0.2 s/C.
    ThermalRateModel model;
    model.reset(25.0f);
    uint32_t tick = 5000;
    float temp = 25.0f;
    for (int i = 0; i < 60; ++i, tick += 5000, temp += 0.5f) {
        model.note_target(0.0f, temp, tick);
        model.record_sample(temp, tick);
    }
    model.note_target(220.0f, temp, tick);
    model.record_sample(temp, tick);
    while (temp < 220.0f) {
        tick += 5000;
        temp = std::min(220.0f, temp + 25.0f);
        model.note_target(220.0f, temp, tick);
        model.record_sample(temp, tick);
    }

    CAPTURE(model.climb_rate(), model.blended_rate_for_save());
    REQUIRE(model.climb_rate() == Catch::Approx(0.2f).margin(0.03f));
    REQUIRE(model.blended_rate_for_save() == Catch::Approx(0.2f).margin(0.03f));
}

TEST_CASE("ThermalRateModel blends a short measured climb with the known rate", "[thermal_rate]") {
    // A bed with 6 s/C of history heats 30C -> 105C; its first 20C go at
    // 1 s/C, as a bed's first degrees do.
    ThermalRateModel model;
    model.reset(30.0f);
    model.load_history(6.0f);
    uint32_t tick = 5000;
    for (float temp = 30.0f; temp <= 50.0f; tick += 5000, temp += 5.0f) {
        model.record_sample(temp, tick);
    }
    REQUIRE(model.climb_rate() == Catch::Approx(1.0f).margin(0.05f));

    // 20 of 75 degrees measured: mostly the history still.
    const float early = model.estimate_seconds(30.0f, 105.0f);
    CAPTURE(early);
    REQUIRE(early >= 0.6f * 6.0f * 75.0f);
    REQUIRE(early < 6.0f * 75.0f);

    // A measured span as long as the one asked about stands on its own.
    REQUIRE(model.estimate_seconds(30.0f, 50.0f) == Catch::Approx(20.0f).margin(2.0f));

    // A guessed default is no better than the fast start and is not blended,
    // however slow it says the bed is.
    ThermalRateModel guessed;
    guessed.reset(30.0f);
    guessed.set_default_rate(6.0f);
    tick = 5000;
    for (float temp = 30.0f; temp <= 50.0f; tick += 5000, temp += 5.0f) {
        guessed.record_sample(temp, tick);
    }
    REQUIRE(guessed.estimate_seconds(30.0f, 105.0f) == Catch::Approx(75.0f).margin(5.0f));
    // A database rate is a measurement of this printer and is.
    guessed.set_default_rate(6.0f, /*measured=*/true);
    REQUIRE(guessed.estimate_seconds(30.0f, 105.0f) >= 0.6f * 6.0f * 75.0f);

    // This printer's own history beats a database rate for the model.
    guessed.set_default_rate(2.0f, /*measured=*/true);
    const float from_database = guessed.estimate_seconds(30.0f, 105.0f);
    guessed.load_history(6.0f);
    CAPTURE(from_database);
    REQUIRE(from_database < 0.6f * 6.0f * 75.0f);
    REQUIRE(guessed.estimate_seconds(30.0f, 105.0f) >= 0.6f * 6.0f * 75.0f);
}

TEST_CASE("ThermalRateModel counts the step that arrives at the target", "[thermal_rate]") {
    // A nozzle climbs 30C -> 205C at 0.2 s/C, then takes 15s for its last 15C.
    ThermalRateModel model;
    model.reset(30.0f);
    uint32_t tick = 5000;
    float temp = 30.0f;
    model.note_target(220.0f, temp, tick);
    model.record_sample(temp, tick);
    while (temp < 205.0f) {
        tick += 5000;
        temp += 25.0f;
        model.note_target(220.0f, temp, tick);
        model.record_sample(temp, tick);
    }
    tick += 15000;
    model.note_target(220.0f, 224.0f, tick); // overshot: only 15C were toward the target
    model.record_sample(224.0f, tick);

    // 50s for 190C: the slow arrival is part of the climb.
    CAPTURE(model.climb_rate());
    REQUIRE(model.climb_rate() == Catch::Approx(50.0f / 190.0f).margin(0.002f));
}

TEST_CASE("ThermalRateManager picks rates from bed size, printer database and history",
          "[thermal_rate]") {
    struct Row {
        const char* name;
        float bed_x;
        const char* printer;
        float history; ///< bed history already loaded; 0 for none
        float bed;
        float nozzle;
    };
    const Row rows[] = {
        {"large bed", 350.0f, "", 0.0f, 2.0f, 0.25f},
        {"small bed", 235.0f, "", 0.0f, 1.0f, 0.0f},
        {"medium bed, no measured rates", 256.0f, "Voron 2.4", 0.0f, 1.5f, 0.25f},
        {"measured on the printer", 256.0f, "Elegoo Centauri Carbon", 0.0f, 6.0f, 0.4f},
        {"learned here wins", 256.0f, "Elegoo Centauri Carbon", 4.0f, 4.0f, 0.0f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ThermalRateManager manager;
        if (row.history > 0.0f) {
            manager.get_model("heater_bed").load_history(row.history);
        }
        manager.apply_archetype_defaults(row.bed_x, row.printer);
        CHECK(manager.get_model("heater_bed").best_rate() == Catch::Approx(row.bed));
        if (row.nozzle > 0.0f) {
            CHECK(manager.get_model("extruder").best_rate() == Catch::Approx(row.nozzle));
        }
    }
    // 24.5 to 105 C took about 484 s on the Centauri Carbon.
    ThermalRateManager carbon;
    carbon.apply_archetype_defaults(256.0f, "Elegoo Centauri Carbon");
    CHECK(carbon.estimate_heating_seconds("heater_bed", 24.5f, 105.0f) >= 400.0f);
}
