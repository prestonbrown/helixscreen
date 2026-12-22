// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../ui_test_utils.h"
#include "print_start_phase_label.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::OperationCategory;
using helix::phase_of_category;
using helix::print_start_phase_of_option;
using helix::print_start_phase_signal_message;
using helix::print_start_phase_step_key;
using helix::print_start_phase_step_label;
using helix::PrintStartPhase;

TEST_CASE("the phase behind each operation category and pre-print option",
          "[print_start_phase_label]") {
    const std::pair<OperationCategory, std::optional<PrintStartPhase>> categories[] = {
        {OperationCategory::BED_MESH, PrintStartPhase::BED_MESH},
        {OperationCategory::QGL, PrintStartPhase::QGL},
        {OperationCategory::Z_TILT, PrintStartPhase::Z_TILT},
        {OperationCategory::NOZZLE_CLEAN, PrintStartPhase::CLEANING},
        {OperationCategory::PURGE_LINE, PrintStartPhase::PURGING},
        {OperationCategory::HOMING, PrintStartPhase::HOMING},
        {OperationCategory::CHAMBER_SOAK, PrintStartPhase::SOAKING},
        // A parent category, a correction and the start macro itself are no phase.
        {OperationCategory::BED_LEVEL, std::nullopt},
        {OperationCategory::SKEW_CORRECT, std::nullopt},
        {OperationCategory::START_PRINT, std::nullopt},
        {OperationCategory::UNKNOWN, std::nullopt},
    };
    for (const auto& [category, phase] : categories) {
        CAPTURE(static_cast<int>(category));
        CHECK(phase_of_category(category) == phase);
    }
    const std::pair<const char*, std::optional<PrintStartPhase>> options[] = {
        {"bed_mesh", PrintStartPhase::BED_MESH},
        {"qgl", PrintStartPhase::QGL},
        {"z_tilt", PrintStartPhase::Z_TILT},
        {"nozzle_clean", PrintStartPhase::CLEANING},
        {"purge_line", PrintStartPhase::PURGING},
        {"timelapse", std::nullopt},
        {"ai_detect", std::nullopt},
        {"", std::nullopt},
    };
    for (const auto& [option, phase] : options) {
        CAPTURE(option);
        CHECK(print_start_phase_of_option(option) == phase);
    }
}
