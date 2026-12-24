// SPDX-License-Identifier: GPL-3.0-or-later

#include "flat_map.h"

#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::FlatMap;

TEST_CASE("FlatMap keeps one entry per key, in key order", "[flat_map]") {
    FlatMap<std::string, int> m;
    CHECK(m.empty());
    CHECK(m.find("x") == m.end());
    CHECK(m.erase("x") == 0);

    m["pla"] = 1;
    m["abs"] = 2;
    m["tpu"] = 3;
    m["abs"] += 10;
    CHECK_FALSE(m.insert({"pla", 9}).second);
    CHECK_FALSE(m.try_emplace("pla", 9).second);
    CHECK(m.try_emplace("petg", 4).second);
    CHECK_FALSE(m.insert_or_assign("tpu", 30).second);

    std::vector<std::string> keys;
    for (const auto& kv : m) {
        keys.push_back(kv.first);
    }
    CHECK(keys == std::vector<std::string>{"abs", "petg", "pla", "tpu"});
    CHECK(m.find("abs")->second == 12);
    CHECK(m.find("pla")->second == 1);
    CHECK(m.find("tpu")->second == 30);

    CHECK(m.erase("petg") == 1);
    CHECK_FALSE(m.contains("petg"));
    auto next = m.erase(m.find("abs"));
    REQUIRE(next != m.end());
    CHECK(next->first == "pla");
    CHECK(m.count("pla") == 1);
    m.clear();
    CHECK(m.empty());
}
