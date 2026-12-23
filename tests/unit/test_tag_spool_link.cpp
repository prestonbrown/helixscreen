// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// When a lane's tag names a Spoolman spool, which frames ask for a link.

#include "tag_spool_link.h"

#include <vector>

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

TagSpoolSighting holding_local(int tag) {
    TagSpoolSighting s = seated(tag);
    s.lane_holds_local = true;
    return s;
}

// One frame on a lane: what it shows, the link it asks for, and whether that
// want counts as a spool put in this session.
struct Frame {
    TagSpoolSighting seen;
    std::optional<int> wants;
    bool insert = false;
    bool settle = false;
};

} // namespace

TEST_CASE("which frames ask for a link, and which of those are inserts",
          "[ams][tag_link][local_spools]") {
    struct Row {
        const char* name;
        std::vector<Frame> frames;
    };
    const Row rows[] = {
        {"a first id on an unlinked lane", {{seated(42), 42}}},
        {"a first id on a lane linked elsewhere", {{seated(42, 7), std::nullopt}}},
        {"a first id on a lane already linked to it", {{seated(42, 42), std::nullopt}}},
        {"a registry spool is never replaced, until it is gone",
         {{holding_local(42), std::nullopt}, {empty_lane(), std::nullopt}, {seated(42), 42, true}}},
        {"an insert replaces the link", {{empty_lane(7), std::nullopt}, {seated(42, 7), 42, true}}},
        {"a different tag on a seated lane is a new spool",
         {{seated(42, 42), std::nullopt}, {seated(43, 42), 43, true}}},
        {"a pick made while the same tag stays seated is kept",
         {{seated(42), 42, false, true},
          {seated(42, 42), std::nullopt},
          {seated(42, 99), std::nullopt},
          {seated(42, 0), std::nullopt}}},
        {"pulling and re-seating the same tag is a new insert",
         {{seated(42), 42, false, true},
          {seated(42, 99), std::nullopt},
          {empty_lane(99), std::nullopt},
          {seated(42, 99), 42, true}}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        TagSpoolLinkTracker t;
        for (const auto& frame : row.frames) {
            const std::optional<int> got = t.observe(0, frame.seen);
            CHECK(got == frame.wants);
            if (got) {
                CHECK(t.want_is_insert(0) == frame.insert);
                if (frame.settle) {
                    t.settle(0, *got);
                }
            }
        }
    }
}

TEST_CASE("a seated spool with no tag id changes nothing", "[ams][tag_link]") {
    TagSpoolLinkTracker t;

    SECTION("an unread tag after a seen one keeps the lane's id") {
        REQUIRE(t.observe(0, seated(42, 42)) == std::nullopt);
        CHECK_FALSE(t.observe(0, seated(std::nullopt, 99)));
        CHECK_FALSE(t.observe(0, seated(42, 99)));
    }

    SECTION("a lane first seen without an id still treats its first id as the first") {
        CHECK_FALSE(t.observe(0, seated(std::nullopt, 7)));
        CHECK_FALSE(t.observe(0, seated(42, 7)));
    }

    SECTION("an insert whose tag reads a frame late still links") {
        CHECK_FALSE(t.observe(0, empty_lane(7)));
        CHECK_FALSE(t.observe(0, seated(std::nullopt, 7)));
        CHECK(t.observe(0, seated(42, 7)) == 42);
    }
}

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
