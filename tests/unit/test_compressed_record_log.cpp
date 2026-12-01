// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/sample_checks.h"
#include "system/compressed_record_log.h"

#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::CompressedRecordLog;

namespace {

/// A log-like record that names its sequence number.
std::string seq_record(size_t seq) {
    char head[64];
    std::snprintf(head, sizeof(head), "#%06zu [Moonraker] status update ", seq);
    std::string text = head;
    text.append(seq % 37, static_cast<char>('a' + seq % 26));
    return text;
}

/// Checks @p got is the newest got.size() records of 0..pushed-1, intact.
void require_newest_suffix(const std::vector<std::string_view>& got, size_t pushed) {
    REQUIRE(got.size() <= pushed);
    const size_t first = pushed - got.size();
    helix::test::SampleChecks samples;
    for (size_t k = 0; k < got.size(); ++k) {
        SAMPLE_REQUIRE(samples, got[k] == seq_record(first + k),
                       "record " + std::to_string(first + k));
    }
    samples.done(got.size());
}

} // namespace

TEST_CASE("CompressedRecordLog returns sealed and open records intact, oldest first",
          "[record_log]") {
    CompressedRecordLog log(500, 4096, 500 * 48);
    constexpr size_t kPushed = 5000;
    for (size_t i = 0; i < kPushed; ++i) {
        log.append({seq_record(i)});
    }
    // The records went through sealing, compression and eviction.
    REQUIRE(log.sealed_chunks() > 1);
    REQUIRE(log.size() >= 500);

    std::vector<std::string> storage;
    const auto all = log.tail(0, storage);
    REQUIRE(all.size() == log.size());
    require_newest_suffix(all, kPushed);

    const auto last7 = log.tail(7, storage);
    REQUIRE(last7.size() == 7);
    require_newest_suffix(last7, kPushed);
}

TEST_CASE("CompressedRecordLog keeps its record count through many pool wraps", "[record_log]") {
    // A pool of a few compressed 1 KB chunks wraps every few seals.
    CompressedRecordLog log(40, 1024, 40 * 100);
    for (size_t i = 0; i < 3000; ++i) {
        log.append({seq_record(i)});
        if (i % 97 == 0 || i == 2999) {
            std::vector<std::string> storage;
            const auto all = log.tail(0, storage);
            REQUIRE(all.size() == log.size());
            require_newest_suffix(all, i + 1);
            REQUIRE(log.size() >= std::min<size_t>(40, i + 1));
        }
    }
}

TEST_CASE("CompressedRecordLog seals a chunk that does not compress into half its size",
          "[record_log]") {
    // Chunks of five 200-byte random records barely compress (~1 KB each). With
    // two sealed, the run left at the back of a 2850-byte pool is between the
    // first try's half-size request and the chunk's compressed size, so only
    // the retry at the full compression bound seals the third.
    CompressedRecordLog log(1000, 1024, 2850);
    std::mt19937 rng(7);
    auto noise = [&rng] {
        std::string text(200, '\0');
        for (char& c : text) {
            c = static_cast<char>(rng());
        }
        return text;
    };
    std::vector<std::string> pushed;
    for (int i = 0; i < 16; ++i) {
        pushed.push_back(noise());
        log.append({pushed.back()});
    }
    REQUIRE(log.sealed_chunks() == 1);

    // The third chunk evicted the first two to fit: what is left is it and the
    // open record.
    std::vector<std::string> storage;
    const auto all = log.tail(0, storage);
    REQUIRE(all.size() == 6);
    for (size_t k = 0; k < all.size(); ++k) {
        REQUIRE(all[k] == pushed[10 + k]);
    }
}

TEST_CASE("CompressedRecordLog evicts sealed chunks once the rest hold the record count",
          "[record_log]") {
    // Sixteen 60-byte records fill a 1 KB chunk. The pool could hold every
    // record pushed, so only the record count evicts.
    CompressedRecordLog log(100, 1024, 1 << 20);
    for (size_t i = 0; i < 3000; ++i) {
        std::string text = std::to_string(i);
        text.resize(60, 'r');
        log.append({text});
    }
    REQUIRE(log.size() >= 100);
    REQUIRE(log.size() < 100 + 16);
}

TEST_CASE("CompressedRecordLog keeps an in-place edit of the newest record once sealed",
          "[record_log]") {
    CompressedRecordLog log(100, 1024, 100 * 100);
    log.append({"first"});
    log.append({"count=", "0"});
    REQUIRE(log.newest_size() == 7);
    log.newest()[6] = '9';
    for (size_t i = 0; i < 100; ++i) {
        log.append({seq_record(i)});
    }
    REQUIRE(log.sealed_chunks() > 0);
    std::vector<std::string> storage;
    const auto all = log.tail(0, storage);
    REQUIRE(all.size() == 102);
    REQUIRE(all[0] == "first");
    REQUIRE(all[1] == "count=9");
}

TEST_CASE("CompressedRecordLog cuts a record longer than a chunk", "[record_log]") {
    CompressedRecordLog log(4, 256, 0);
    log.append({std::string(1000, 'x'), "tail"});
    std::vector<std::string> storage;
    const auto all = log.tail(0, storage);
    REQUIRE(all.size() == 1);
    REQUIRE(all[0] == std::string(log.max_record_bytes(), 'x'));
}

TEST_CASE("CompressedRecordLog clear empties it for reuse", "[record_log]") {
    CompressedRecordLog log(10, 1024, 0);
    for (size_t i = 0; i < 200; ++i) {
        log.append({seq_record(i)});
    }
    log.clear();
    REQUIRE(log.size() == 0);
    REQUIRE(log.newest() == nullptr);
    log.append({"again"});
    std::vector<std::string> storage;
    REQUIRE(log.tail(0, storage) == std::vector<std::string_view>{"again"});
}
