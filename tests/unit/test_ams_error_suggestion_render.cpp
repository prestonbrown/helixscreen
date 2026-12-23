// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_error_suggestion_render.cpp
 * @brief AmsError::suggestion reaches the screen.
 */

#include "ams_error.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsError;
using helix::AmsResult;

// display_text(): the flattened form, for boundaries that carry one string

TEST_CASE("AmsError::display_text joins both user-facing halves", "[ams][error-render]") {
    SECTION("both present") {
        const AmsError err(AmsResult::UNLOAD_FAILED, "tech", "Failed to unload filament",
                           "Check extruder temperature and try again");
        const std::string text = err.display_text();
        CHECK(text.find("Failed to unload filament") != std::string::npos);
        CHECK(text.find("Check extruder temperature and try again") != std::string::npos);
    }
    SECTION("suggestion only") {
        const AmsError err(AmsResult::UNLOAD_FAILED, "tech", "", "Retry the unload");
        CHECK(err.display_text() == "Retry the unload");
    }
    SECTION("message only") {
        const AmsError err(AmsResult::UNLOAD_FAILED, "tech", "Failed to unload filament");
        CHECK(err.display_text() == "Failed to unload filament");
    }
    SECTION("neither: the result name is the floor") {
        CHECK(AmsError(AmsResult::FILAMENT_JAM).display_text() == "Filament Jam");
    }
}
