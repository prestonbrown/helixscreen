// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/record_ring.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::RecordRing;

namespace {

std::vector<std::string> texts(const RecordRing<int>& ring) {
    std::vector<std::string> out;
    for (size_t i = 0; i < ring.size(); ++i) {
        out.emplace_back(ring.text(i));
    }
    return out;
}

} // namespace

TEST_CASE("RecordRing cuts a record longer than the whole buffer", "[record_ring]") {
    RecordRing<int> ring(4, 5);
    ring.push_back(1, {"ab"});
    ring.push_back(2, {"0123", "456789"});
    REQUIRE(texts(ring) == std::vector<std::string>{"01234"});
}

TEST_CASE("RecordRing keeps empty records in order", "[record_ring]") {
    RecordRing<int> ring(8, 4);
    ring.push_back(1, {"ab"});
    ring.push_back(2, {""});
    ring.push_back(3, {"c"});
    REQUIRE(texts(ring) == std::vector<std::string>{"ab", "", "c"});
    ring.push_back(4, {"de"});
    REQUIRE(texts(ring) == std::vector<std::string>{"", "c", "de"});
}
