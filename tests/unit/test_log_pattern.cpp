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

using helix::logging::pattern_for_sink;
using helix::logging::SinkKind;

namespace {

// TEST_MIRROR_OK: contains() is a one-line assertion utility (substring search), not logic
// under test
bool contains(const char* hay, const char* needle) {
    return std::string(hay).find(needle) != std::string::npos;
}

} // namespace

TEST_CASE("Each sink's pattern carries what that sink needs", "[logging][pattern][1218]") {
    // %t tells the main thread from a background one, and %* (monotonic) survives a stepped wall
    // clock, on every sink. Console and file stamp their own time; the system sinks are stamped by
    // journald, syslog and logcat, and keep %l to grep by level.
    struct Row {
        const char* name;
        SinkKind kind;
        bool own_time;
        const char* also;
    };
    const Row rows[] = {
        {"console", SinkKind::Console, true, "%e"},
        {"file, dated so a midnight crossing is clear", SinkKind::File, true, "%Y-%m-%d"},
        {"journald", SinkKind::Journald, false, "%l"},
        {"syslog", SinkKind::Syslog, false, "%l"},
        {"android", SinkKind::Android, false, "%t"},
        {"crash breadcrumb", SinkKind::CrashBreadcrumb, true, "%t"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const char* p = pattern_for_sink(row.kind);
        CHECK(contains(p, "%t"));
        CHECK(contains(p, "%*"));
        CHECK(contains(p, row.also));
        if (row.kind != SinkKind::CrashBreadcrumb) {
            CHECK((contains(p, "%H") || contains(p, "%T")) == row.own_time);
            CHECK(contains(p, "%e") == row.own_time);
        }
    }
}

using helix::logging::format_monotonic;
using helix::logging::is_clock_step;
using helix::logging::make_formatter;
using helix::logging::monotonic_seconds;

namespace {

// Format one message through a real sink formatter and return the line.
std::string render(SinkKind kind, spdlog::log_clock::time_point when, const char* text = "hello") {
    auto fmt = make_formatter(kind);
    spdlog::details::log_msg msg{when, spdlog::source_loc{}, "helix", spdlog::level::info, text};
    spdlog::memory_buf_t buf;
    fmt->format(msg, buf);
    return std::string(buf.data(), buf.size());
}

spdlog::log_clock::time_point epoch_plus(double seconds) {
    return spdlog::log_clock::time_point{} +
           std::chrono::microseconds{static_cast<long long>(seconds * 1e6)};
}

} // namespace

TEST_CASE("format_monotonic renders a fixed-width zero-padded offset", "[logging][pattern][1218]") {
    // Fixed width is what makes a real gap visible by eye when scanning a
    // bundle; the leading '+' marks it as an offset, not a clock reading.
    REQUIRE(format_monotonic(57.398) == "+00057.398");
    REQUIRE(format_monotonic(0.0) == "+00000.000");
    REQUIRE(format_monotonic(35390.5) == "+35390.500");
    // Past the padding width it grows rather than truncating.
    REQUIRE(format_monotonic(123456.789) == "+123456.789");
}

TEST_CASE("is_clock_step separates a stepped clock from NTP slew", "[logging][pattern][1218]") {
    // The XRK8KPTF bundle: wall advanced ~874 s more than monotonic did.
    REQUIRE(is_clock_step(877.1, 3.1));
    // Backwards steps are the dangerous ones — they interleave lines out of order.
    REQUIRE(is_clock_step(-871.0, 3.1));
    // Agreeing clocks, at both short and long intervals.
    REQUIRE_FALSE(is_clock_step(3.1, 3.1));
    REQUIRE_FALSE(is_clock_step(3600.0, 3600.0));
    // adjtime slew is bounded at ~500 ppm — 0.5 s over a 1000 s interval.
    REQUIRE_FALSE(is_clock_step(1000.5, 1000.0));
}

TEST_CASE("monotonic_seconds is monotonic and anchored at process start",
          "[logging][pattern][1218]") {
    const double a = monotonic_seconds();
    const double b = monotonic_seconds();
    REQUIRE(a >= 0.0);
    REQUIRE(b >= a);
    // Anchored at process start, not at the epoch — a raw CLOCK_MONOTONIC read
    // on a machine up for a week would be ~600000.
    REQUIRE(a < 86400.0);
}

TEST_CASE("A rendered line actually contains the monotonic offset", "[logging][pattern][1218]") {
    // Guards the flag REGISTRATION, not just the pattern string: an unregistered
    // custom flag makes spdlog emit "%*" verbatim, which the string tests above
    // would happily accept.
    //
    // The offset is pinned through the replay channel: the live clock reads
    // process age, so the rendered digits depend on how long the run has lasted.
    auto& replay = helix::logging::detail::monotonic_replay();
    replay.active = true;
    replay.value = 1234.5;
    const std::string line = render(SinkKind::File, spdlog::log_clock::now());
    replay = {};
    INFO(line);
    REQUIRE(line.find("%*") == std::string::npos);
    REQUIRE(line.find("+01234.500") != std::string::npos);
    REQUIRE(line.find("hello") != std::string::npos);
}

TEST_CASE("A clock step is annotated on the line where it happens", "[logging][pattern][1218]") {
    // One formatter, two messages whose wall times are 874 s apart while real
    // monotonic time barely moves — exactly the XRK8KPTF signature.
    auto fmt = make_formatter(SinkKind::File);
    spdlog::memory_buf_t buf;

    spdlog::details::log_msg first{epoch_plus(100.0), spdlog::source_loc{}, "helix",
                                   spdlog::level::info, "before"};
    fmt->format(first, buf);
    const std::string line1(buf.data(), buf.size());
    INFO("line1=" << line1);
    REQUIRE(line1.find("CLOCK_STEP") == std::string::npos); // nothing to compare against yet

    buf.clear();
    spdlog::details::log_msg second{epoch_plus(974.0), spdlog::source_loc{}, "helix",
                                    spdlog::level::info, "after"};
    fmt->format(second, buf);
    const std::string line2(buf.data(), buf.size());
    INFO("line2=" << line2);
    REQUIRE(line2.find("CLOCK_STEP") != std::string::npos);

    // And a well-behaved next line goes back to clean output.
    buf.clear();
    spdlog::details::log_msg third{epoch_plus(974.0), spdlog::source_loc{}, "helix",
                                   spdlog::level::info, "settled"};
    fmt->format(third, buf);
    const std::string line3(buf.data(), buf.size());
    INFO("line3=" << line3);
    REQUIRE(line3.find("CLOCK_STEP") == std::string::npos);
}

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

TEST_CASE("Ring keeps lines that differ only in level as separate entries",
          "[logging][pattern][ring]") {
    auto sink = make_ring({1.0, 2.0});
    push(sink, 1000.0, "same text");
    spdlog::details::log_msg warn{epoch_plus(1001.0), spdlog::source_loc{}, "helix",
                                  spdlog::level::warn, "same text"};
    sink->log(warn);
    REQUIRE(sink->size() == 2);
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
