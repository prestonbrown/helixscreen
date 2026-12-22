// SPDX-License-Identifier: GPL-3.0-or-later

#include "sort_small.h"

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::sort_small;

TEST_CASE("sort_small orders ascending by default", "[sort_small]") {
    const std::vector<int> rows[] = {{5, 3, 9, 1, 3, 7}, {1, 2, 3, 4}, {4, 3, 2, 1}, {7}, {}};
    for (const std::vector<int>& input : rows) {
        CAPTURE(input);
        std::vector<int> v = input;
        std::vector<int> want = input;
        std::sort(want.begin(), want.end());
        sort_small(v);
        CHECK(v == want);
    }
}

TEST_CASE("sort_small takes a comparator, stably, and an iterator range", "[sort_small]") {
    // Keyed on .first only; .second records the input position.
    std::vector<std::pair<int, int>> v{{2, 0}, {1, 1}, {2, 2}, {1, 3}, {0, 4}, {2, 5}};
    sort_small(v, [](const auto& a, const auto& b) { return a.first > b.first; });
    CHECK(v == std::vector<std::pair<int, int>>{{2, 0}, {2, 2}, {2, 5}, {1, 1}, {1, 3}, {0, 4}});

    std::array<int, 6> a{9, 4, 2, 8, 1, 0};
    sort_small(a.begin() + 1, a.begin() + 5);
    CHECK(a == std::array<int, 6>{9, 1, 2, 4, 8, 0});
}
