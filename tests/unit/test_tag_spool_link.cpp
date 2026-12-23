// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// When a lane's tag names a Spoolman spool, which frames ask for a link.

#include "tag_spool_link.h"

#include "catch_amalgamated.hpp"

using helix::ams::TagSpoolLinkTracker;
using helix::ams::TagSpoolSighting;

namespace {

TagSpoolSighting seated(std::optional<int> tag, int linked = 0) {
    return TagSpoolSighting{true, tag, linked};
}

TagSpoolSighting empty_lane(int linked = 0) {
    return TagSpoolSighting{false, std::nullopt, linked};
}

} // namespace

TEST_CASE("a want stands until settled, and an unanswered lookup waits to be retried",
          "[ams][tag_link]") {
    TagSpoolLinkTracker t;
    REQUIRE(t.observe(0, seated(42)) == 42);
    CHECK(t.observe(0, seated(42)) == 42);

    // A running lookup is not offered again.
    t.begin_lookup(0, 42, 0);
    CHECK_FALSE(t.observe(0, seated(42)));
    CHECK(t.wants(0, 42));

    t.lookup_failed(0, 42);
    CHECK(t.wants(0, 42));
    for (int frame = 0; frame < TagSpoolLinkTracker::kLookupRetryFrames; ++frame) {
        REQUIRE_FALSE(t.observe(0, seated(42)));
    }
    CHECK(t.observe(0, seated(42)) == 42);

    t.settle(0, 42);
    CHECK_FALSE(t.wants(0, 42));
    CHECK_FALSE(t.observe(0, seated(42)));
}

TEST_CASE("a lookup overtaken by what the lane shows is dropped", "[ams][tag_link]") {
    struct Row {
        const char* name;
        TagSpoolSighting then;
        std::optional<int> wants;
    };
    const Row rows[] = {
        {"the tag changed", seated(43), 43},
        {"the lane emptied", empty_lane(), std::nullopt},
        {"the lane already holds it", seated(42, 42), std::nullopt},
        {"the lane was linked by hand", seated(42, 99), std::nullopt},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TagSpoolLinkTracker t;
        REQUIRE(t.observe(0, seated(42)) == 42);
        t.begin_lookup(0, 42, 0);
        CHECK(t.observe(0, row.then) == row.wants);
        CHECK_FALSE(t.wants(0, 42));
        // The late answer for 42 settles nothing else.
        t.settle(0, 42);
        if (row.wants) {
            CHECK(t.wants(0, *row.wants));
        } else {
            CHECK_FALSE(t.observe(0, row.then));
        }
    }
}

TEST_CASE("a running lookup holds while the lane's link stands still", "[ams][tag_link]") {
    TagSpoolLinkTracker t;
    REQUIRE(t.observe(0, seated(42, 7)) == std::nullopt);
    CHECK_FALSE(t.observe(0, empty_lane(7)));
    REQUIRE(t.observe(0, seated(42, 7)) == 42);
    t.begin_lookup(0, 42, 7);
    CHECK_FALSE(t.observe(0, seated(42, 7)));
    CHECK(t.wants(0, 42));
}

TEST_CASE("a want the lane already holds settles itself", "[ams][tag_link]") {
    TagSpoolLinkTracker t;
    REQUIRE(t.observe(0, seated(42)) == 42);
    CHECK_FALSE(t.observe(0, seated(42, 42)));
    CHECK_FALSE(t.wants(0, 42));
}
