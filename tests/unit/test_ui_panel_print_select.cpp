// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"

#include "../test_helpers/sample_checks.h"

#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::choose_card_columns;

// Card column selection (#1208)
//
// Walking column counts downward and taking the first that fits always
// maximizes columns and so always produces the narrowest legal card.
// choose_card_columns() keeps the count landing nearest kCardWidthTarget.

TEST_CASE("choose_card_columns prefers the designed card width", "[print_select][layout]") {
    SECTION("800x480 gets 4 cards of 167px, not 5 of 132px") {
        // Measured from a live 800x480 run: card_view_container content width 704, gap 11.
        int cols = choose_card_columns(704, 11);
        REQUIRE(cols == 4);
        REQUIRE(card_width_for_columns(704, 11, cols) == 167);

        // 5 columns still *fits* the bounds, but taking the widest fit would pick it.
        // Pin that it is rejected.
        int five_wide = card_width_for_columns(704, 11, 5);
        REQUIRE(five_wide >= kCardWidthMin);
        REQUIRE(five_wide <= kCardWidthMax);
        REQUIRE(cols != 5);
    }

    SECTION("480x272 is unchanged at 3 cards of 138px") {
        int cols = choose_card_columns(436, 11);
        REQUIRE(cols == 3);
        REQUIRE(card_width_for_columns(436, 11, cols) == 138);
    }

    SECTION("The chosen width is never beaten by another legal column count") {
        helix::test::SampleChecks samples;
        std::size_t compared = 0;
        for (int width = 300; width <= 1600; width += 7) {
            int cols = choose_card_columns(width, 11);
            if (cols == 0) {
                continue;
            }

            int chosen = card_width_for_columns(width, 11, cols);
            int chosen_distance = std::abs(chosen - kCardWidthTarget);

            for (int other = 1; other <= 10; other++) {
                int other_width = card_width_for_columns(width, 11, other);
                if (other_width < kCardWidthMin || other_width > kCardWidthMax) {
                    continue;
                }
                ++compared;
                SAMPLE_REQUIRE(samples, chosen_distance <= std::abs(other_width - kCardWidthTarget),
                               "container " + std::to_string(width) + ": chose " +
                                   std::to_string(cols) + " cols (" + std::to_string(chosen) +
                                   "px), alternative " + std::to_string(other) + " cols (" +
                                   std::to_string(other_width) + "px)");
            }
        }
        samples.done(compared);
    }

    SECTION("No legal column count reports zero rather than guessing") {
        REQUIRE(choose_card_columns(40, 11) == 0); // narrower than one min-width card
        REQUIRE(choose_card_columns(0, 11) == 0);
        REQUIRE(choose_card_columns(-704, 11) == 0);
        REQUIRE(choose_card_columns(704, -1) == 0);
    }
}
