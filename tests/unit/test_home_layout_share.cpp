// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "home_layout_share.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::home_layout;
using json = nlohmann::json;

namespace {

json entry(const std::string& id, json config = nullptr) {
    json e = {{"id", id}, {"enabled", true}, {"col", 0},
              {"row", 0}, {"colspan", 1},    {"rowspan", 1}};
    if (!config.is_null()) {
        e["config"] = std::move(config);
    }
    return e;
}

json page(int id, std::initializer_list<json> widgets) {
    return {{"id", id}, {"widgets", json(widgets)}};
}

json serialized(std::initializer_list<json> pages, int main_index = 0) {
    return {{"pages", json(pages)},
            {"main_page_index", main_index},
            {"next_page_id", 9},
            {"default", {{"signature", "x"}, {"hash", "h"}}}};
}

} // namespace

TEST_CASE("strip_screen_scoped: an earlier dropped page shifts main_page_index down",
          "[home_layout_share]") {
    json pages = serialized(
        {page(1, {entry("clock")}), page(2, {entry("led")}), page(3, {entry("host_health")})}, 2);
    REQUIRE(strip_screen_scoped(pages));
    REQUIRE(pages["pages"].size() == 2);
    REQUIRE(pages["main_page_index"] == 1);
    REQUIRE(pages["pages"][1]["id"] == 3);
}
