// SPDX-License-Identifier: GPL-3.0-or-later

#include "sort_small.h"

#include <algorithm>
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
