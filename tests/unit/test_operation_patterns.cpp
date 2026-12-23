// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "operation_patterns.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("operation_patterns - match_parameter_to_category", "[operation_patterns][param]") {
    using Cat = OperationCategory;
    constexpr auto kIn = ParameterSemantic::OPT_IN, kOut = ParameterSemantic::OPT_OUT;
    struct Row {
        const char* param;
        std::optional<Cat> category; // unset = no match
        ParameterSemantic semantic;
    };
    const Row rows[] = {
        {"PERFORM_BED_MESH", Cat::BED_MESH, kIn},
        {"DO_BED_MESH", Cat::BED_MESH, kIn},
        {"FORCE_LEVELING", Cat::BED_MESH, kIn},
        {"SKIP_BED_MESH", Cat::BED_MESH, kOut},
        {"skip_bed_mesh", Cat::BED_MESH, kOut},
        {"Skip_Bed_Mesh", Cat::BED_MESH, kOut},
        {"SKIP_QGL", Cat::QGL, kOut},
        {"PERFORM_QGL", Cat::QGL, kIn},
        {"SKIP_Z_TILT", Cat::Z_TILT, kOut},
        {"PERFORM_Z_TILT", Cat::Z_TILT, kIn},
        // The unified bed-level name serves QGL and Z_TILT; QGL is asked first.
        {"SKIP_BED_LEVEL", Cat::QGL, kOut},
        {"SKIP_NOZZLE_CLEAN", Cat::NOZZLE_CLEAN, kOut},
        {"SKIP_PURGE", Cat::PURGE_LINE, kOut},
        {"DISABLE_PRIMING", Cat::PURGE_LINE, kOut},
        {"CLEAN_NOZZLE", std::nullopt, kIn}, // a command name, not a parameter
        {"UNKNOWN_PARAM", std::nullopt, kIn},
        {"BED_TEMP", std::nullopt, kIn},
        {"EXTRUDER_TEMP", std::nullopt, kIn},
    };
    for (const Row& row : rows) {
        INFO(row.param);
        const auto result = match_parameter_to_category(row.param);
        REQUIRE(result.has_value() == row.category.has_value());
        if (result) {
            CHECK(result->category == *row.category);
            CHECK(result->semantic == row.semantic);
        }
    }
}
