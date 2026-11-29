// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SpoolTagPairingTracker: which spool a seated tag's UID resolves to, and when
// a link made while it is seated becomes its pairing.

#include "tag_spool_pairing.h"

#include "../catch_amalgamated.hpp"

using helix::ams::SpoolTagPairingTracker;
using helix::ams::TagPairingLookup;
using helix::ams::TagPairingSighting;

namespace {

constexpr const char* kUid = "04A1";

TagPairingSighting seen(const char* uid, int link) {
    return TagPairingSighting{uid, link};
}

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
        (void)t.observe(0, seen(kUid, 0));
    }
    CHECK_FALSE(t.needs_lookup(kUid));
    (void)t.observe(0, seen(kUid, 0));
    CHECK(t.needs_lookup(kUid));
}

TEST_CASE("a link made while an unpaired tag stays seated is its pairing", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.finish_lookup(kUid, answer(std::nullopt));
    CHECK_FALSE(t.observe(0, seen(kUid, 7)).has_value()); // seated: the link it found
    CHECK_FALSE(t.observe(0, seen(kUid, 7)).has_value());
    CHECK(t.observe(0, seen(kUid, 9)) == 9);
    // Offered once: the caller pairs it.
    CHECK_FALSE(t.observe(0, seen(kUid, 9)).has_value());
    // Unlinking is no pairing.
    CHECK_FALSE(t.observe(0, seen(kUid, 0)).has_value());
}

TEST_CASE("a pick made before the answer is in pairs once it is", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.begin_lookup(kUid);
    CHECK_FALSE(t.observe(0, seen(kUid, 0)).has_value());
    CHECK_FALSE(t.observe(0, seen(kUid, 9)).has_value());
    t.finish_lookup(kUid, answer(std::nullopt));
    CHECK(t.observe(0, seen(kUid, 9)) == 9);
}

TEST_CASE("a pick while a paired tag stays seated re-pairs it", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.finish_lookup(kUid, answer(42));
    CHECK_FALSE(t.observe(0, seen(kUid, 0)).has_value());
    // The lane linked to the spool it is paired with agrees already.
    CHECK_FALSE(t.observe(0, seen(kUid, 42)).has_value());
    CHECK(t.observe(0, seen(kUid, 9)) == 9);
    t.paired(kUid, 9);
    // Unlinking leaves the pairing.
    CHECK_FALSE(t.observe(0, seen(kUid, 0)).has_value());
    CHECK(t.paired_spool(kUid) == 9);
}

TEST_CASE("a new tag on the lane starts from the link it finds", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.finish_lookup(kUid, answer(std::nullopt));
    t.finish_lookup("04B2", answer(std::nullopt));
    (void)t.observe(0, seen(kUid, 0));
    (void)t.observe(0, seen("04B2", 9));
    CHECK_FALSE(t.observe(0, seen("04B2", 9)).has_value());
    // The tag leaving and coming back is a new sighting too.
    (void)t.observe(0, seen("", 9));
    (void)t.observe(0, seen(kUid, 9));
    CHECK_FALSE(t.observe(0, seen(kUid, 9)).has_value());
}

TEST_CASE("a refused pairing is looked up again", "[ams][tag_pairing]") {
    SpoolTagPairingTracker t;
    t.paired(kUid, 9);
    CHECK(t.paired_spool(kUid) == 9);
    t.pair_failed(kUid);
    CHECK_FALSE(t.paired_spool(kUid).has_value());
    for (int i = 0; i < SpoolTagPairingTracker::kLookupRetryFrames; ++i) {
        (void)t.observe(0, seen(kUid, 9));
    }
    CHECK(t.needs_lookup(kUid));
}
