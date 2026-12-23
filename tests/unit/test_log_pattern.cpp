// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The per-sink spdlog patterns, the monotonic column and MonotonicRingSink, the source of a debug
// bundle's log_tail. A pattern string alone passes when the custom %* flag was never registered, so
// some cases render through a real formatter.

#include "logging_init.h"
#include "system/monotonic_ring_sink.h"

#include <spdlog/details/log_msg.h>
#include <spdlog/pattern_formatter.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::logging::SinkKind;

using helix::logging::make_formatter;

namespace {

spdlog::log_clock::time_point epoch_plus(double seconds) {
    return spdlog::log_clock::time_point{} +
           std::chrono::microseconds{static_cast<long long>(seconds * 1e6)};
}

} // namespace

// The ring formats at dump time, so it keeps each entry's monotonic stamp from when it was logged.
// The clock is injected: none of these sleep.

namespace {

std::shared_ptr<helix::logging::MonotonicRingSink> make_ring(std::vector<double> stamps) {
    auto seq = std::make_shared<size_t>(0);
    auto values = std::make_shared<std::vector<double>>(std::move(stamps));
    auto sink = std::make_shared<helix::logging::MonotonicRingSink>(16, [seq, values]() -> double {
        return *seq < values->size() ? (*values)[(*seq)++] : values->back();
    });
    sink->set_formatter(helix::logging::make_formatter(helix::logging::SinkKind::File));
    return sink;
}

void push(const std::shared_ptr<helix::logging::MonotonicRingSink>& sink, double wall,
          const char* text) {
    spdlog::details::log_msg msg{epoch_plus(wall), spdlog::source_loc{}, "helix",
                                 spdlog::level::info, text};
    sink->log(msg);
}

std::string join(const std::vector<std::string>& lines) {
    std::string out;
    for (const auto& l : lines)
        out += l;
    return out;
}

} // namespace

TEST_CASE("Ring dump still reports a genuine clock step", "[logging][pattern][1218][ring]") {
    // Wall jumps 100 s while monotonic advances 1 s — a real step, and the
    // whole reason the column exists. Must survive the replay path.
    auto sink = make_ring({100.0, 101.0});
    push(sink, 1000.0, "a");
    push(sink, 1100.0, "b");

    REQUIRE(join(sink->last_formatted()).find("CLOCK_STEP") != std::string::npos);
}

TEST_CASE("Ring holds a run of identical lines in one entry", "[logging][pattern][ring]") {
    // A run costs one entry, so a poller cannot push the rest of the session
    // out: a 16-entry ring keeps "before" through 100 repeats, and the dump
    // still says how many there were and when the last one came.
    std::vector<double> stamps{50.0};
    for (int i = 0; i < 100; ++i)
        stamps.push_back(100.0 + 10.0 * i);
    stamps.push_back(1200.0);
    auto sink = make_ring(stamps);
    push(sink, 950.0, "before");
    for (int i = 0; i < 100; ++i)
        push(sink, 1000.0 + 10.0 * i, "Mount change detected");
    push(sink, 2100.0, "after");

    REQUIRE(sink->size() == 3);
    auto lines = sink->last_formatted();
    REQUIRE(lines.size() == 4);
    REQUIRE(lines[0].find("before") != std::string::npos);
    REQUIRE(lines[1].find("Mount change detected") != std::string::npos);
    REQUIRE(lines[1].find("+00100.000") != std::string::npos);
    // The summary line carries the LAST repeat's stamp and the count.
    REQUIRE(lines[2].find("+01090.000") != std::string::npos);
    REQUIRE(lines[2].find("repeated 99 more times") != std::string::npos);
    REQUIRE(lines[2].find("Mount change detected") != std::string::npos);
    REQUIRE(lines[3].find("after") != std::string::npos);
    REQUIRE(join(lines).find("CLOCK_STEP") == std::string::npos);
}

TEST_CASE("Ring tails count entries or lines", "[logging][pattern][ring]") {
    // The bundle dumps at ring capacity, so counting lines there would drop the oldest entries of
    // a ring holding runs: a run's summary line rides with its entry.
    auto sink = make_ring({1.0, 2.0, 3.0, 4.0});
    push(sink, 1000.0, "line-one");
    push(sink, 1001.0, "line-two");
    push(sink, 1002.0, "line-two");
    push(sink, 1003.0, "line-three");

    auto lines = sink->last_formatted(2);
    REQUIRE(lines.size() == 3);
    CHECK(lines[0].find("line-two") != std::string::npos);
    CHECK(lines[1].find("repeated 1 more time") != std::string::npos);
    CHECK(lines[2].find("line-three") != std::string::npos);

    // By lines the count is never exceeded: 3 is line-two, its summary and line-three.
    REQUIRE(sink->last_formatted_lines(3).size() == 3);
    lines = sink->last_formatted_lines(2);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0].find("repeated 1 more time") != std::string::npos);
    CHECK(lines[1].find("line-three") != std::string::npos);
    CHECK(sink->last_formatted_lines(1).size() == 1);
    CHECK(sink->last_formatted_lines(0).size() == 4);
}

TEST_CASE("Ring dump is idempotent", "[logging][pattern][1218][ring]") {
    // debug_bundle_collector probes the ring with a 1-line tail before
    // log_collector takes the real dump. Carrying step state across dumps made
    // the real dump's first line diff against the probe's, opening every bundle
    // with a fabricated step.
    auto sink = make_ring({100.0, 130.0, 160.0});
    push(sink, 1000.0, "a");
    push(sink, 1030.0, "b");
    push(sink, 1060.0, "c");

    auto probe = sink->last_formatted(1); // the collector's emptiness check
    REQUIRE(probe.size() == 1);

    auto first = sink->last_formatted();
    auto second = sink->last_formatted();
    REQUIRE(first == second);
    REQUIRE(join(first).find("CLOCK_STEP") == std::string::npos);
}

TEST_CASE("Ring keeps the head of an oversized line and collapses its repeats",
          "[logging][pattern][ring]") {
    // One dump of a large object must not flush the ring it lands in, whatever its size.
    for (const size_t capacity : {128u, 4u}) {
        CAPTURE(capacity);
        auto sink =
            std::make_shared<helix::logging::MonotonicRingSink>(capacity, [] { return 1.0; });
        sink->set_formatter(helix::logging::make_formatter(helix::logging::SinkKind::File));
        push(sink, 1000.0, "before");
        const std::string big = "HEAD" + std::string(10000, 'x') + "TAIL";
        push(sink, 1001.0, big.c_str());
        push(sink, 1002.0, big.c_str());
        // Same size, same head, different tail: still the kept text, so it repeats.
        const std::string big_other_tail = "HEAD" + std::string(10000, 'x') + "LIAT";
        push(sink, 1003.0, big_other_tail.c_str());

        REQUIRE(sink->size() == 2);
        const auto lines = sink->last_formatted();
        REQUIRE(lines.size() == 3);
        CHECK(lines[0].find("before") != std::string::npos);
        CHECK(lines[1].find("HEADxxx") != std::string::npos);
        CHECK(lines[1].find("TAIL") == std::string::npos);
        CHECK(lines[1].find("x [truncated]") != std::string::npos);
        CHECK(lines[1].size() < 4096 + 200);
        CHECK(lines[2].find("repeated 2 more times") != std::string::npos);

        // A shorter line with the same head is a different line.
        push(sink, 1004.0, big.substr(0, 5000).c_str());
        CHECK(sink->size() == 3);
    }
}

TEST_CASE("Ring dumps stay whole while another thread logs and seals chunks",
          "[logging][pattern][ring]") {
    // Small enough that the writer seals and evicts chunks throughout.
    auto sink = std::make_shared<helix::logging::MonotonicRingSink>(300, [] { return 1.0; });
    sink->set_formatter(helix::logging::make_formatter(helix::logging::SinkKind::File));
    constexpr int kLines = 20000;
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (int i = 0; i < kLines; ++i) {
            const std::string text = fmt::format("seq={} [Moonraker] status update", i);
            push(sink, 1000.0 + i, text.c_str());
        }
        done = true;
    });

    int dumps = 0;
    bool whole = true;
    while (!done || dumps == 0) {
        const auto lines = sink->last_formatted();
        int prev = -1;
        for (const auto& line : lines) {
            const auto at = line.find("seq=");
            const int seq = at == std::string::npos ? -2 : std::atoi(line.c_str() + at + 4);
            whole = whole && (prev < 0 || seq == prev + 1);
            prev = seq;
        }
        ++dumps;
    }
    writer.join();
    CHECK(whole);

    const auto lines = sink->last_formatted();
    REQUIRE(lines.size() >= 300);
    REQUIRE(lines.back().find("seq=19999 ") != std::string::npos);
}
