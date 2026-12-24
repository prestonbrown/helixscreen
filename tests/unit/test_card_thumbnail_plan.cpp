// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "card_thumbnail_plan.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::CardThumbnailPlan;
using helix::CardThumbnailState;
using helix::plan_card_thumbnails;

namespace {

constexpr size_t KB = 1024;
constexpr size_t kEst = 80 * KB; // one card's image

std::vector<CardThumbnailState> files(size_t n) {
    std::vector<CardThumbnailState> v(n);
    for (auto& f : v) {
        f.fetchable = true;
    }
    return v;
}

using Indices = std::vector<size_t>;

} // namespace

TEST_CASE("cards leaving the window keep their thumbnails while the budget has room",
          "[card_thumbnail_plan]") {
    auto f = files(12);
    f[1].held = kEst;      // scrolled out, holding: kept for the way back
    f[2].tried = true;     // scrolled out, fetch in flight or failed: dropped
    f[3].fetchable = true; // scrolled out, never touched
    f[6].held = kEst;      // still on screen
    const CardThumbnailPlan plan = plan_card_thumbnails(f, 4, 12, 0, kEst, 960 * KB);
    CHECK(plan.drop == Indices{2});
    CHECK(plan.fetch == Indices{4, 5, 7, 8, 9, 10, 11});
}

TEST_CASE("a card on screen takes the slot of the least recently shown card off it",
          "[card_thumbnail_plan]") {
    // Budget of 4 slots: 2 on screen hold, 2 off screen hold, 1 on screen needs one.
    auto f = files(8);
    f[0].held = kEst;
    f[0].last_shown = 5; // off screen, shown recently
    f[1].held = kEst;
    f[1].last_shown = 2; // off screen, shown longest ago
    f[4].held = kEst;
    f[5].held = kEst;
    const CardThumbnailPlan plan = plan_card_thumbnails(f, 4, 7, 0, kEst, 4 * kEst);
    CHECK(plan.fetch == Indices{6});
    CHECK(plan.drop == Indices{1});
}
