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

TEST_CASE("cards in the window are fetched in order, within the budget", "[card_thumbnail_plan]") {
    const auto f = files(30);
    const CardThumbnailPlan plan = plan_card_thumbnails(f, 8, 20, 0, kEst, 5 * kEst);
    CHECK(plan.fetch == Indices{8, 9, 10, 11, 12}); // 5 fit; the rest wait
    CHECK(plan.drop.empty());
}

TEST_CASE("wide thumbnails smaller than a slot still take a whole slot", "[card_thumbnail_plan]") {
    // A 16:9 image fills a third of the card box, but decodes into a full slot;
    // counting its bytes would plan more decodes than the pool has slots.
    const size_t slots = 12;
    auto f = files(30);
    for (size_t i = 0; i < 6; ++i) {
        f[i].held = kEst / 3;
    }
    const CardThumbnailPlan plan = plan_card_thumbnails(f, 0, 30, 0, kEst, slots * kEst);
    CHECK(plan.fetch.size() == slots - 6);
}

TEST_CASE("after a lane refusal, re-planning fetches nothing until a slot frees",
          "[card_thumbnail_plan]") {
    // The lane refused card 2; card 1 is still in flight. A listing re-sync
    // re-plans the same window with no completion in between.
    auto f = files(10);
    f[0].held = kEst;
    f[1].tried = true;
    const CardThumbnailPlan resync =
        plan_card_thumbnails(f, 0, 10, /*in_flight=*/1, kEst, 12 * kEst, /*lane_refused=*/true);
    CHECK(resync.fetch.empty());

    // A refusal holds back fetches only: a card that left the window with a
    // fetch in flight still goes, and one holding a thumbnail is kept.
    const CardThumbnailPlan scrolled = plan_card_thumbnails(f, 4, 10, 1, kEst, 12 * kEst, true);
    CHECK(scrolled.drop == Indices{1});
    CHECK(scrolled.fetch.empty());

    // A completion frees a slot and clears the refusal: card 2 is fetched again.
    f[1].tried = false;
    f[1].held = kEst;
    const CardThumbnailPlan freed = plan_card_thumbnails(f, 0, 10, 0, kEst, 12 * kEst, false);
    CHECK(freed.fetch.front() == 2);
}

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

TEST_CASE("off-screen thumbnails beyond the budget go oldest first, even with nothing to fetch",
          "[card_thumbnail_plan]") {
    auto f = files(10);
    for (size_t i = 0; i < 6; ++i) {
        f[i].held = kEst;
        f[i].last_shown = static_cast<uint32_t>(10 + i); // 0 oldest, 5 newest
    }
    f[8].held = kEst;
    f[9].held = kEst;
    // Window 8..10 holds 2 slots; a 5-slot budget keeps the 3 newest off screen.
    const CardThumbnailPlan plan = plan_card_thumbnails(f, 8, 10, 0, kEst, 5 * kEst);
    CHECK(plan.fetch.empty());
    CHECK(plan.drop == Indices{0, 1, 2});
}

TEST_CASE("the plan spares cards on screen, counts fetches in flight and stays inside the list",
          "[card_thumbnail_plan]") {
    struct Row {
        const char* name;
        size_t n;
        Indices held, tried, unfetchable;
        size_t begin, end, in_flight, budget;
        Indices fetch, drop;
    };
    const Row rows[] = {
        {"on screen, over budget", 6, {0, 1, 2, 3, 4, 5}, {}, {}, 0, 6, 0, 3 * kEst, {}, {}},
        {"in flight outranks kept", 6, {0}, {4, 5}, {}, 4, 6, 2, 2 * kEst, {}, {0}},
        {"directory, tried, holding", 4, {2}, {1}, {0}, 0, 4, 0, 960 * KB, {3}, {}},
        {"window past the end", 3, {}, {}, {}, 2, 50, 0, 960 * KB, {2}, {}},
        {"window wholly past the end", 3, {}, {}, {}, 40, 50, 0, 960 * KB, {}, {}},
        {"empty list", 0, {}, {}, {}, 0, 10, 0, 960 * KB, {}, {}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        auto f = files(row.n);
        for (size_t i : row.held) {
            f[i].held = kEst;
        }
        for (size_t i : row.tried) {
            f[i].tried = true;
        }
        for (size_t i : row.unfetchable) {
            f[i].fetchable = false; // a directory, or a file with no thumbnail
        }
        const CardThumbnailPlan plan =
            plan_card_thumbnails(f, row.begin, row.end, row.in_flight, kEst, row.budget);
        CHECK(plan.fetch == row.fetch);
        CHECK(plan.drop == row.drop);
    }
}

TEST_CASE("with off-screen keeping off, only the window's thumbnails stay",
          "[card_thumbnail_plan]") {
    // The detail view needs the memory kept cards hold; the window's stay for the way back.
    auto f = files(10);
    for (auto& x : f) {
        x.held = kEst;
        x.tried = true;
    }
    f[9].held = 0; // off screen, a fetch failed: dropped either way
    const CardThumbnailPlan plan =
        plan_card_thumbnails(f, 4, 8, 0, kEst, 12 * kEst, false, /*keep_off_screen=*/false);
    CHECK(plan.drop == Indices{0, 1, 2, 3, 8, 9});
    CHECK(plan.fetch.empty());
}

TEST_CASE("a fetch that failed is fetched again once while its card stays shown",
          "[card_thumbnail_plan][lane_timeout]") {
    using helix::card_thumbnail_refetch_after_error;
    CHECK(card_thumbnail_refetch_after_error(/*shown=*/true, /*cancelled=*/false,
                                             /*retried=*/false));
    CHECK_FALSE(card_thumbnail_refetch_after_error(true, false, /*retried=*/true));   // once
    CHECK_FALSE(card_thumbnail_refetch_after_error(/*shown=*/false, false, false));   // gone
    CHECK_FALSE(card_thumbnail_refetch_after_error(true, /*cancelled=*/true, false)); // dropped
}
