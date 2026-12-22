// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_model.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::pa::ModelKind;
using helix::pa::PaModel;
using helix::pa::read_pa_model;
using nlohmann::json;

TEST_CASE("pa_model: a status reads as its model, main value and parameters", "[pa_model]") {
    struct Row {
        const char* name;
        json status;
        ModelKind kind;
        bool selectable, nonlinear;
        std::optional<float> value;
    };
    const Row rows[] = {
        {"classic firmware",
         {{"pressure_advance", 0.04}, {"smooth_time", 0.04}},
         ModelKind::Classic,
         false,
         false,
         0.04f},
        {"selectable, linear",
         {{"pressure_advance_model", "linear"}, {"pressure_advance", 0.03}, {"time_offset", 0.0}},
         ModelKind::Linear,
         true,
         false,
         0.03f},
        {"tanh",
         {{"pressure_advance_model", "tanh"}, {"linear_advance", 0.017}},
         ModelKind::Tanh,
         true,
         true,
         0.017f},
        {"recipr",
         {{"pressure_advance_model", "recipr"}, {"linear_advance", 0.017}},
         ModelKind::Recipr,
         true,
         true,
         0.017f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const PaModel m = read_pa_model(row.status, {});
        CHECK(m.kind == row.kind);
        CHECK(m.selectable() == row.selectable);
        CHECK(m.nonlinear() == row.nonlinear);
        REQUIRE(m.primary_value());
        CHECK(*m.primary_value() == Catch::Approx(*row.value));
    }

    const PaModel m = read_pa_model({{"pressure_advance_model", "tanh"},
                                     {"linear_advance", 0.017},
                                     {"nonlinear_offset", 0.12},
                                     {"linearization_velocity", 1.0},
                                     {"time_offset", 0.0018}},
                                    {});
    REQUIRE((m.nonlinear_offset && m.linearization_velocity && m.time_offset));
    CHECK(*m.nonlinear_offset == Catch::Approx(0.12f));
    CHECK(*m.linearization_velocity == Catch::Approx(1.0f));
    CHECK(*m.time_offset == Catch::Approx(0.0018f));
}

TEST_CASE("pa_model: a later frame changes only what it names", "[pa_model]") {
    const json tanh = {{"pressure_advance_model", "tanh"},
                       {"linear_advance", 0.02},
                       {"nonlinear_offset", 0.1},
                       {"linearization_velocity", 1.0}};
    const json linear = {{"pressure_advance_model", "linear"}, {"pressure_advance", 0.04}};
    struct Row {
        const char* name;
        json first, second;
        ModelKind kind;
        std::optional<float> k, linear_advance, offset;
    };
    const Row rows[] = {
        {"a delta keeps the rest",
         tanh,
         {{"linear_advance", 0.025}},
         ModelKind::Tanh,
         std::nullopt,
         0.025f,
         0.1f},
        // The switching frame may carry no linear_advance: unknown, never the old K.
        {"linear to nonlinear",
         linear,
         {{"pressure_advance_model", "tanh"}},
         ModelKind::Tanh,
         std::nullopt,
         std::nullopt,
         std::nullopt},
        {"nonlinear to linear",
         tanh,
         {{"pressure_advance_model", "linear"}, {"pressure_advance", 0.035}},
         ModelKind::Linear,
         0.035f,
         std::nullopt,
         std::nullopt},
        {"an unknown model name",
         linear,
         {{"pressure_advance_model", "quadratic"}},
         ModelKind::Linear,
         0.04f,
         std::nullopt,
         std::nullopt},
    };
    auto same = [](const auto& got, const std::optional<float>& want) {
        CHECK(got.has_value() == want.has_value());
        if (got && want) {
            CHECK(*got == Catch::Approx(*want));
        }
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const PaModel m = read_pa_model(row.second, read_pa_model(row.first, {}));
        CHECK(m.kind == row.kind);
        same(m.k, row.k);
        same(m.linear_advance, row.linear_advance);
        same(m.nonlinear_offset, row.offset);
        same(m.primary_value(), m.nonlinear() ? row.linear_advance : row.k);
        if (!m.nonlinear()) {
            CHECK_FALSE(m.linearization_velocity);
        }
    }
}

TEST_CASE("pa_model: switching models at runtime names every parameter", "[pa_model]") {
    helix::pa::NonlinearValues v;
    v.model = ModelKind::Tanh;
    v.linear_advance = 0.017f;
    v.nonlinear_offset = 0.12f;
    v.linearization_velocity = 1.0f;
    v.time_offset = 0.0018f;
    CHECK(helix::pa::set_nonlinear_gcode("extruder", v) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder MODEL=tanh ADVANCE=0.017000 OFFSET=0.120000 "
          "VELOCITY=1.000000 TIME_OFFSET=0.001800 SMOOTH_TIME=0.020000");
    // A classic kind is never sent as a model name.
    v.model = ModelKind::Linear;
    CHECK(helix::pa::set_nonlinear_gcode("extruder1", v).find("MODEL=tanh") != std::string::npos);
}

TEST_CASE("pa_model: the values a running nonlinear model reports", "[pa_model]") {
    CHECK_FALSE(helix::pa::nonlinear_values(read_pa_model({{"pressure_advance", 0.04}}, {})));
    // Not every parameter reported yet: nothing to resume from.
    CHECK_FALSE(helix::pa::nonlinear_values(
        read_pa_model({{"pressure_advance_model", "tanh"}, {"linear_advance", 0.02}}, {})));
    const auto v = helix::pa::nonlinear_values(read_pa_model({{"pressure_advance_model", "recipr"},
                                                              {"linear_advance", 0.02},
                                                              {"nonlinear_offset", 0.1},
                                                              {"linearization_velocity", 2.0}},
                                                             {}));
    REQUIRE(v);
    CHECK(v->model == ModelKind::Recipr);
    CHECK(v->linearization_velocity == Catch::Approx(2.0f));
    CHECK(v->time_offset == Catch::Approx(0.0f));
}

TEST_CASE("pa_model: the tower sweep, its command and the value at a height", "[pa_model]") {
    const helix::pa::TowerSweep s{helix::pa::NlParam::Offset, 0.0f, 0.01f};
    CHECK(helix::pa::tuning_tower_gcode(s) ==
          "TUNING_TOWER COMMAND=SET_PRESSURE_ADVANCE PARAMETER=OFFSET START=0.000000 "
          "FACTOR=0.010000");
    CHECK(helix::pa::value_at(s, 27.0f) == Catch::Approx(0.27f));
    CHECK(helix::pa::value_at(s, -3.0f) == Catch::Approx(0.0f));
    CHECK(helix::pa::print_tower_gcode(0.4f, 210) == "PRINT_PA_TOWER NOZZLE=0.40 TARGET_TEMP=210");
    CHECK(helix::pa::print_tower_gcode(0.6f, 245, " FAST_VELOCITY=150") ==
          "PRINT_PA_TOWER NOZZLE=0.60 TARGET_TEMP=245 FAST_VELOCITY=150");
    CHECK(helix::pa::has_tower_module({"extruder", "pa_test"}));
    CHECK_FALSE(helix::pa::has_tower_module({"extruder", "pa_test_x"}));
}

TEST_CASE("pa_model: saving a nonlinear model comments out pressure_advance", "[pa_model]") {
    helix::pa::NonlinearValues v;
    v.linear_advance = 0.017f;
    v.nonlinear_offset = 0.12f;
    const auto keys = helix::pa::nonlinear_config_keys(v);
    REQUIRE(keys.size() == 7);
    CHECK(keys[0].key == "pressure_advance");
    CHECK(keys[0].comment_out);
    CHECK(keys[1].key == "pressure_advance_model");
    CHECK(keys[1].value == "tanh");
    CHECK(keys[2].value == "0.017000");
    CHECK(keys[6].key == "pressure_advance_smooth_time");
    CHECK(keys[6].value == "0.020000");
    for (size_t i = 1; i < keys.size(); ++i) {
        CHECK_FALSE(keys[i].comment_out);
    }
}

TEST_CASE("pa_model: a restore names everything the firmware would otherwise keep", "[pa_model]") {
    // Linear with a time offset and smoothing reported: both come back, or the
    // tuning's values would stay on.
    const PaModel linear = read_pa_model({{"pressure_advance_model", "linear"},
                                          {"pressure_advance", 0.04},
                                          {"time_offset", 0.0},
                                          {"smooth_time", 0.04}},
                                         {});
    CHECK(helix::pa::restore_model_gcode("extruder", linear) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder MODEL=linear ADVANCE=0.040000 "
          "TIME_OFFSET=0.000000 SMOOTH_TIME=0.040000");
    // Nothing reported but the model: K 0, nothing else named.
    CHECK(helix::pa::restore_model_gcode(
              "extruder", read_pa_model({{"pressure_advance_model", "linear"}}, {})) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder MODEL=linear ADVANCE=0.000000");
    // A nonlinear original keeps its own smoothing, not the tuning's.
    const PaModel tanh = read_pa_model({{"pressure_advance_model", "tanh"},
                                        {"linear_advance", 0.02},
                                        {"nonlinear_offset", 0.1},
                                        {"linearization_velocity", 1.0},
                                        {"time_offset", 0.001},
                                        {"smooth_time", 0.03}},
                                       {});
    CHECK(helix::pa::restore_model_gcode("extruder1", tanh) ==
          "SET_PRESSURE_ADVANCE EXTRUDER=extruder1 MODEL=tanh ADVANCE=0.020000 OFFSET=0.100000 "
          "VELOCITY=1.000000 TIME_OFFSET=0.001000 SMOOTH_TIME=0.030000");
}
