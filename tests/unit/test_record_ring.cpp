// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/sample_checks.h"
#include "system/record_ring.h"

#include <cstring>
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

TEST_CASE("RecordRing evicts the oldest records to fit a new one", "[record_ring]") {
    RecordRing<int> ring(8, 10);
    ring.push_back(1, {"aaaa"});
    ring.push_back(2, {"bbbb"});
    ring.push_back(3, {"cc"});
    REQUIRE(texts(ring) == std::vector<std::string>{"aaaa", "bbbb", "cc"});

    // The buffer is full: "dd" wraps to the front once "aaaa" leaves.
    ring.push_back(4, {"dd"});
    REQUIRE(texts(ring) == std::vector<std::string>{"bbbb", "cc", "dd"});
    REQUIRE(ring.meta(0) == 2);
    REQUIRE(ring.meta(2) == 4);

    // Six bytes fit between "dd" and "cc" once "bbbb" leaves.
    ring.push_back(5, {"eee", "fff"});
    REQUIRE(texts(ring) == std::vector<std::string>{"cc", "dd", "eeefff"});

    // Two more bytes take the slot "cc" held at the end of the buffer; with it
    // gone the oldest record is back at the front.
    ring.push_back(6, {"gg"});
    REQUIRE(texts(ring) == std::vector<std::string>{"dd", "eeefff", "gg"});
    ring.push_back(7, {"h"});
    REQUIRE(texts(ring) == std::vector<std::string>{"eeefff", "gg", "h"});
}

TEST_CASE("RecordRing holds at most max_records records", "[record_ring]") {
    RecordRing<int> ring(3, 100);
    for (int i = 0; i < 4; ++i) {
        ring.push_back(i, {std::to_string(i)});
    }
    REQUIRE(texts(ring) == std::vector<std::string>{"1", "2", "3"});
}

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

TEST_CASE("RecordRing keeps the newest records intact through many wraps", "[record_ring]") {
    // Lengths cycle through 0..12 so records straddle the wrap point at every
    // offset. Each record's text names its sequence number, so a corrupted or
    // misordered record cannot pass.
    constexpr size_t kCapacity = 64;
    RecordRing<int> ring(16, kCapacity);
    std::vector<std::string> pushed;
    helix::test::SampleChecks samples;
    std::size_t expected_checks = 0;
    for (int i = 0; i < 500; ++i) {
        std::string text = std::to_string(i) + ":";
        text.resize(text.size() + static_cast<size_t>(i % 13), static_cast<char>('a' + i % 26));
        ring.push_back(i, {text});
        pushed.push_back(text);

        SAMPLE_REQUIRE(samples, ring.size() >= 1, i);
        SAMPLE_REQUIRE(samples, ring.size() <= 16, i);
        expected_checks += 3;
        size_t bytes = 0;
        for (size_t k = 0; k < ring.size(); ++k) {
            const size_t want = pushed.size() - ring.size() + k;
            SAMPLE_REQUIRE(samples, ring.meta(k) == static_cast<int>(want), i);
            SAMPLE_REQUIRE(samples, ring.text(k) == pushed[want], i);
            expected_checks += 2;
            bytes += ring.text(k).size();
        }
        SAMPLE_REQUIRE(samples, bytes <= kCapacity, i);
        // Eviction stops once the record fits: at most the wrap leaves the
        // tail unused, so a full ring holds more than a third of the buffer.
        if (i >= 20) {
            SAMPLE_REQUIRE(samples, bytes > kCapacity / 3, i);
            expected_checks += 1;
        }
    }
    samples.done(expected_checks);
}

TEST_CASE("RecordRing clear empties it for reuse", "[record_ring]") {
    RecordRing<int> ring(4, 8);
    ring.push_back(1, {"abcdef"});
    ring.clear();
    REQUIRE(ring.empty());
    ring.push_back(2, {"12345678"});
    REQUIRE(texts(ring) == std::vector<std::string>{"12345678"});
}

TEST_CASE("RecordRing reserve_back hands out the whole free run and commits a shorter record",
          "[record_ring]") {
    RecordRing<int> ring(8, 10);
    ring.push_back(1, {"aaaa"});
    auto room = ring.reserve_back(3);
    REQUIRE(room.size == 6);
    std::memcpy(room.data, "bb", 2);
    ring.commit_back(2, 2);
    REQUIRE(texts(ring) == std::vector<std::string>{"aaaa", "bb"});

    room = ring.reserve_back(4);
    REQUIRE(room.size == 4);
    std::memcpy(room.data, "cccc", 4);
    ring.commit_back(3, 4);
    REQUIRE(texts(ring) == std::vector<std::string>{"aaaa", "bb", "cccc"});

    // The buffer is full: "aaaa" leaves and the run wraps to the front, up to
    // where "bb" starts.
    room = ring.reserve_back(3);
    REQUIRE(room.size == 4);
    std::memcpy(room.data, "ddd", 3);
    ring.commit_back(4, 3);
    REQUIRE(texts(ring) == std::vector<std::string>{"bb", "cccc", "ddd"});
}

TEST_CASE("RecordRing stays consistent when a reservation is never committed", "[record_ring]") {
    RecordRing<int> ring(8, 10);
    ring.push_back(1, {"aaaa"});
    ring.push_back(2, {"bbbb"});
    (void)ring.reserve_back(4); // wraps to the front, evicting "aaaa"
    (void)ring.reserve_back(6); // needs "bbbb" gone too
    ring.push_back(3, {"cc"});
    REQUIRE(texts(ring) == std::vector<std::string>{"cc"});
    ring.push_back(4, {"dddd"});
    REQUIRE(texts(ring) == std::vector<std::string>{"cc", "dddd"});
}
