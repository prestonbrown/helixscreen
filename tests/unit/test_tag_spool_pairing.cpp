// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SpoolTagPairingTracker: which spool a seated tag's UID resolves to on each
// insert, and when a user's pick becomes its pairing.

#include "tag_spool_pairing.h"

#include "../catch_amalgamated.hpp"

using helix::ams::SpoolTagPairingTracker;
using helix::ams::TagPairingLookup;

namespace {

constexpr const char* kUid = "04A1";

TagPairingLookup answer(std::optional<int> spool) {
    return TagPairingLookup{true, spool};
}

} // namespace

TEST_CASE("a UID is looked up once and its answer kept", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    CHECK(t.needs_lookup(kUid));
    CHECK_FALSE(t.needs_lookup(""));
    t.begin_lookup(kUid);
    CHECK_FALSE(t.needs_lookup(kUid));
    t.finish_lookup(kUid, answer(42));
    CHECK_FALSE(t.needs_lookup(kUid));
    CHECK(t.paired_spool(kUid) == 42);

    t.finish_lookup("04B2", answer(std::nullopt));
    CHECK_FALSE(t.paired_spool("04B2").has_value());
    CHECK_FALSE(t.needs_lookup("04B2"));
}

TEST_CASE("an unanswered lookup is offered again after a wait", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.begin_lookup(kUid);
    t.finish_lookup(kUid, TagPairingLookup{false, std::nullopt});
    for (int i = 0; i < SpoolTagPairingTracker::kLookupRetryFrames - 1; ++i) {
        (void)t.observe(0, kUid);
    }
    CHECK_FALSE(t.needs_lookup(kUid));
    (void)t.observe(0, kUid);
    CHECK(t.needs_lookup(kUid));
}

TEST_CASE("a lane keeps the spool its tag resolved to on the insert", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    (void)t.observe(0, kUid);
    CHECK_FALSE(t.lane_spool(0).has_value()); // unanswered
    t.finish_lookup(kUid, answer(42));
    (void)t.observe(0, kUid);
    CHECK(t.lane_spool(0) == 42);
    CHECK(t.lane_uid(0) == kUid);

    // A pairing moving while the tag stays seated is no new insert.
    t.paired(kUid, 9);
    (void)t.observe(0, kUid);
    CHECK(t.lane_spool(0) == 42);
    t.pair_failed(kUid);
    (void)t.observe(0, kUid);
    CHECK(t.lane_spool(0) == 42);

    // Pulled and seated again: the insert reads the pairing as it stands.
    (void)t.observe(0, "");
    CHECK_FALSE(t.lane_spool(0).has_value());
    CHECK(t.lane_uid(0).empty());
    t.paired(kUid, 9);
    (void)t.observe(0, kUid);
    CHECK(t.lane_spool(0) == 9);
}

TEST_CASE("a user's pick pairs the seated tag unless the pairing says so already",
          "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    CHECK_FALSE(t.user_picked(0, 9).has_value()); // no tag seated
    t.finish_lookup(kUid, answer(42));
    (void)t.observe(0, kUid);
    CHECK_FALSE(t.user_picked(0, 42).has_value());
    CHECK(t.user_picked(0, 9) == 9);
    CHECK_FALSE(t.user_picked(0, 0).has_value());
}

TEST_CASE("a pick made before the answer is in pairs once it is", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.begin_lookup(kUid);
    (void)t.observe(0, kUid);
    CHECK_FALSE(t.user_picked(0, 9).has_value());
    CHECK_FALSE(t.observe(0, kUid).has_value());
    t.finish_lookup(kUid, answer(42));
    CHECK(t.observe(0, kUid) == 9);
    // The lane holds the pick, not the answer that came after it.
    CHECK(t.lane_spool(0) == 9);
    CHECK_FALSE(t.observe(0, kUid).has_value());

    SECTION("not when the answer agrees with it") {
        SpoolTagPairingTracker u;
        (void)u.observe(0, kUid);
        (void)u.user_picked(0, 9);
        u.finish_lookup(kUid, answer(9));
        CHECK_FALSE(u.observe(0, kUid).has_value());
    }
}

TEST_CASE("a refused pairing is looked up again, a conflicting one is not", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.paired(kUid, 9);
    t.pair_failed(kUid);
    CHECK_FALSE(t.paired_spool(kUid).has_value());
    for (int i = 0; i < SpoolTagPairingTracker::kLookupRetryFrames; ++i) {
        (void)t.observe(0, kUid);
    }
    CHECK(t.needs_lookup(kUid));

    t.paired("04B2", 9);
    t.pair_conflict("04B2");
    CHECK_FALSE(t.paired_spool("04B2").has_value());
    CHECK_FALSE(t.needs_lookup("04B2"));
}
