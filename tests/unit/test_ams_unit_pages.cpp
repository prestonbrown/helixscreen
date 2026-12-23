// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The multi-unit AMS screen's page model: hub grouping, the same-hub counts on
// each page and the page to open on.

#include "ams_unit_pages.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

AmsSystemInfo make_info(const std::vector<std::string>& hubs, int slots_per_unit = 4) {
    AmsSystemInfo info;
    int first = 0;
    for (size_t i = 0; i < hubs.size(); ++i) {
        AmsUnit u;
        u.unit_index = static_cast<int>(i);
        u.hub_id = hubs[i];
        u.slot_count = slots_per_unit;
        u.first_slot_global_index = first;
        first += slots_per_unit;
        info.units.push_back(u);
    }
    info.total_slots = first;
    return info;
}

std::vector<int> unit_order(const std::vector<UnitPage>& pages) {
    std::vector<int> out;
    for (const auto& p : pages)
        out.push_back(p.unit_index);
    return out;
}

const auto never = [](int) { return false; };

} // namespace

TEST_CASE("unit pages run in the order the overview's cards stand in", "[ams][pages]") {
    // multiACE's ACE stands left of the SnapSwap on the overview, so its page comes first.
    auto info = make_info({"", ""});
    CHECK(unit_order(build_unit_pages(info, never, {1, 0})) == std::vector<int>{1, 0});
    CHECK(unit_order(build_unit_pages(info, never)) == std::vector<int>{0, 1});
    // Hubs keep their members together in that order too.
    auto hubs = make_info({"fps", "fps2", "fps"});
    CHECK(unit_order(build_unit_pages(hubs, never, {2, 1, 0})) == std::vector<int>{2, 0, 1});
}

TEST_CASE("initial unit page follows the active slot", "[ams][pages]") {
    auto info = make_info({"a", "b", "a"});
    auto pages = build_unit_pages(info, never);
    REQUIRE(unit_order(pages) == std::vector<int>{0, 2, 1});

    info.current_slot = -1;
    CHECK(initial_unit_page(pages, info) == 0);

    info.current_slot = 9; // unit 2
    CHECK(initial_unit_page(pages, info) == 1);

    info.current_slot = 5; // unit 1
    CHECK(initial_unit_page(pages, info) == 2);

    info.current_slot = 99; // no unit holds it
    CHECK(initial_unit_page(pages, info) == 0);

    CHECK(initial_unit_page({}, info) == -1);
}
