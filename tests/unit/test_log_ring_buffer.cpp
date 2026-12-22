// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The in-memory ring-buffer sink: the source of a debug bundle's log_tail. It reflects the live
// process and keeps DEBUG even when the persistent sinks run at WARN.

#include "../helix_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "hv/hlog.h"
#include "logging_init.h"
#include "system/log_collector.h"

#include <spdlog/sinks/sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::logging;

namespace {

// A Console target keeps the test away from syslog and the journal. Each init() builds a fresh
// ring, except the one right after init_early(), which adopts the early ring.
void init_console_logging(spdlog::level::level_enum level = spdlog::level::warn) {
    LogConfig cfg;
    cfg.target = LogTarget::Console;
    cfg.enable_console = false; // keep test output quiet; ring sink is unaffected
    cfg.level = level;
    init(cfg);
}

// Every case that calls init() or init_early() runs the call in a forked child
// (helix::run_in_forked_child). Both replace the process default logger, which
// the process-lifetime worker pools read without a lock whenever they log, and
// a forked child has no thread but the caller. The child returns what the
// parent asserts on.

} // namespace

TEST_CASE("The ring buffer keeps DEBUG when WARN is set, at start or later",
          "[log_ring][subprocess]") {
    // Persistent sinks run at the user's level (WARN on most devices), but the bundle needs DEBUG.
    // spdlog drops below the logger level before any sink, so init() and set_runtime_level() keep
    // the logger's floor at debug and gate volume per sink.
    const auto child = helix::run_in_forked_child([] {
        helix::ForkedValues out;
        init_console_logging(spdlog::level::warn);
        spdlog::debug("ring-debug-detail-12345");
        out["start"] = tail_ring_buffer(100);

        init_console_logging(spdlog::level::info);
        set_runtime_level(spdlog::level::warn);
        spdlog::debug("ring-runtime-debug-AABBCC");
        out["later"] = tail_ring_buffer(100);
        out["effective"] = std::to_string(effective_log_level());
        return out;
    });
    INFO(child.note);
    REQUIRE(child.ok);

    CHECK(child.value("start").find("ring-debug-detail-12345") != std::string::npos);
    CHECK(child.value("later").find("ring-runtime-debug-AABBCC") != std::string::npos);
    // effective_log_level is the level the user asked for, not the ring's floor.
    CHECK(child.value("effective") == std::to_string(spdlog::level::warn));
}

TEST_CASE("tail_ring_buffer returns at most num_lines lines when a run is collapsed",
          "[log_ring][subprocess]") {
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);

        spdlog::info("ring-collapse-before");
        for (int i = 0; i < 5; ++i) {
            spdlog::info("ring-collapse-poll");
        }

        helix::ForkedValues tails;
        for (int n : {1, 2, 3}) {
            tails[std::to_string(n)] = tail_ring_buffer(n);
        }
        return tails;
    });
    INFO(child.note);
    REQUIRE(child.ok);

    for (int n : {1, 2, 3}) {
        auto tail = child.value(std::to_string(n));
        const auto newlines = std::count(tail.begin(), tail.end(), '\n');
        REQUIRE(newlines + 1 <= n);
    }
}

TEST_CASE("init_early installs a ring sink whose contents survive into init",
          "[log_ring][subprocess]") {
    // The config diagnostics (restored from backup, corrupt, failed to parse) are logged between
    // init_early() and init(), so the bundle needs them. Assumes HELIX_BUNDLE_LOG_DEBUG is not 0.
    const auto child = helix::run_in_forked_child([] {
        init_early();

        // Emitted with only the early logger installed — this is the config phase.
        spdlog::info("early-config-marker-INFO-7f3a");
        spdlog::debug("early-config-marker-DEBUG-91cd");
        spdlog::warn("early-config-marker-WARN-b204");

        const std::string logger_level = std::to_string(spdlog::default_logger()->level());

        int verbose_sinks = 0;
        for (const auto& s : spdlog::default_logger()->sinks()) {
            if (s->should_log(spdlog::level::info)) {
                ++verbose_sinks;
            }
        }

        // Phase 3: the real sinks are built here.
        init_console_logging(spdlog::level::warn);
        const std::string tail = tail_ring_buffer(200);

        const std::string after = [&] {
            spdlog::info("post-init-marker-5e11");
            return tail_ring_buffer(200);
        }();

        // A second init(), with no init_early() in front of it.
        init_console_logging(spdlog::level::info);
        const std::string rebuilt = tail_ring_buffer(200);

        return helix::ForkedValues{{"logger_level", logger_level},
                                   {"verbose_sinks", std::to_string(verbose_sinks)},
                                   {"tail", tail},
                                   {"after", after},
                                   {"rebuilt", rebuilt}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    // The logger floor must drop to debug or nothing below WARN reaches any sink
    // (spdlog gates at the logger before consulting sinks).
    REQUIRE(child.value("logger_level") == std::to_string(spdlog::level::debug));

    // …but exactly ONE sink may accept that extra detail. Combined with the ring
    // assertions below (which prove the ring is an accepting sink), this pins the
    // console sink at WARN: pre-Phase-3 stdout volume is unchanged, which is what
    // keeps a daemonized launch from double-logging into the journal/log file.
    // The crash breadcrumb sink self-levels at ERROR and is never counted.
    REQUIRE(child.value("verbose_sinks") == "1");

    // Phase 3. The real sinks are built there; the ring must be ADOPTED, not
    // replaced, or every line above is gone from the bundle.
    const auto tail = child.value("tail");
    REQUIRE(tail.find("early-config-marker-INFO-7f3a") != std::string::npos);
    REQUIRE(tail.find("early-config-marker-DEBUG-91cd") != std::string::npos);
    REQUIRE(tail.find("early-config-marker-WARN-b204") != std::string::npos);

    // Ordering is preserved across the handoff: the early lines precede the ones
    // the full logger records, so a bundle reads as one continuous session.
    const auto after = child.value("after");
    auto early = after.find("early-config-marker-INFO-7f3a");
    auto late = after.find("post-init-marker-5e11");
    REQUIRE(early != std::string::npos);
    REQUIRE(late != std::string::npos);
    REQUIRE(early < late);

    // A second init() (no init_early() in front of it) rebuilds the ring rather
    // than carrying the early buffer forward, so the adoption path must not leak
    // content forward indefinitely.
    REQUIRE(child.value("rebuilt").find("early-config-marker-INFO-7f3a") == std::string::npos);
}

TEST_CASE("tail_best takes the ring buffer only when no paths are given",
          "[log_ring][subprocess]") {
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);
        spdlog::info("ring-tail-best-marker-XYZ");

        return helix::ForkedValues{
            {"default", helix::logs::tail_best(200)},
            {"pinned", helix::logs::tail_best(50, {"/nonexistent/pinned.log"})}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    CHECK(child.value("default").find("ring-tail-best-marker-XYZ") != std::string::npos);
    CHECK(child.value("pinned").find("ring-tail-best-marker-XYZ") == std::string::npos);
}

TEST_CASE("init_early sends libhv's log lines into the ring",
          "[log_ring][libhv][1317][subprocess]") {
    const auto child = helix::run_in_forked_child([] {
        // Start from libhv's own file handler, so only init_early() can reroute it.
        hlog_set_handler(nullptr);
        init_early();
        hlog_set_level(LOG_LEVEL_WARN);

        hlogw("libhv-early-probe-3c9e");
        return helix::ForkedValues{{"tail", tail_ring_buffer(200)}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    CHECK(child.value("tail").find("[libhv] libhv-early-probe-3c9e") != std::string::npos);
}
