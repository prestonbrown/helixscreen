// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_completion.cpp
 * @brief The decisions behind print-ending notifications and their stats
 */

#include "ui_print_completion_modal.h"

#include "print_completion.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("build_completion_stats omits optional fields when unknown",
          "[print_completion][format]") {
    CHECK(helix::build_completion_stats(60, 0, 10, 500).estimate.empty());
    CHECK(helix::build_completion_stats(60, 120, 10, 0).filament.empty());

    const auto stats = helix::build_completion_stats(60, 120, 10, 500);
    CHECK_FALSE(stats.estimate.empty());
    CHECK_FALSE(stats.filament.empty());
    CHECK_FALSE(stats.duration.empty());
}
