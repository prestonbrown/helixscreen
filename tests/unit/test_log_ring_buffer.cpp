// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Tests for the in-memory ring-buffer log sink and its bundle-collector
// integration. The ring buffer is the authoritative source for the debug
// bundle's log_tail: it always reflects the live process and always carries
// DEBUG-level detail, even when the persistent file/syslog sinks run at WARN
// (the AD5X failure mode — debug IFS logs never reach /var/log/messages so
// every bundle shipped stale, WARN-only context; #raza616).

#include "../helix_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "hv/hlog.h"
#include "logging_init.h"
#include "system/log_collector.h"

#include <spdlog/sinks/sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix::logging;

namespace {

// Reinitialize logging to a Console target so we never touch syslog/journal in
// the test environment, then return after the ring sink is installed. The
// process-global ring sink is rebuilt on every init(), so each run starts with
// a clean buffer — the one exception is the init() that immediately follows an
// init_early(), which adopts the early buffer instead (see the adoption test
// below).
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

// ============================================================================
// tail_ring_buffer() basics
// ============================================================================

TEST_CASE("tail_ring_buffer captures emitted lines newest-last", "[log_ring][subprocess]") {
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);

        spdlog::info("ring-marker-alpha");
        spdlog::info("ring-marker-beta");
        spdlog::info("ring-marker-gamma");

        return helix::ForkedValues{{"tail", tail_ring_buffer(100)}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    auto tail = child.value("tail");
    REQUIRE_FALSE(tail.empty());

    auto a = tail.find("ring-marker-alpha");
    auto b = tail.find("ring-marker-beta");
    auto g = tail.find("ring-marker-gamma");
    REQUIRE(a != std::string::npos);
    REQUIRE(b != std::string::npos);
    REQUIRE(g != std::string::npos);

    // Newest-last ordering: alpha emitted first appears before gamma.
    REQUIRE(a < b);
    REQUIRE(b < g);
}

TEST_CASE("tail_ring_buffer captures DEBUG even when the logger level is WARN",
          "[log_ring][subprocess]") {
    // The core fix: persistent sinks run at the user-configured level (WARN on
    // most devices) but the ring buffer must still see DEBUG so the bundle has
    // diagnostic detail. spdlog drops below the LOGGER level before any sink, so
    // init() raises the logger floor to debug and gates volume per-sink.
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::warn);

        spdlog::debug("ring-debug-detail-12345");
        spdlog::warn("ring-warn-detail-67890");

        return helix::ForkedValues{{"tail", tail_ring_buffer(100)}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    auto tail = child.value("tail");
    REQUIRE(tail.find("ring-debug-detail-12345") != std::string::npos);
    REQUIRE(tail.find("ring-warn-detail-67890") != std::string::npos);
}

TEST_CASE("the Initialized line reports the console sink that was attached",
          "[log_ring][subprocess]") {
    // The Android target never gets a console sink, whatever stdout is, even
    // with the console enabled in the config.
    const auto without_console = helix::run_in_forked_child([] {
        LogConfig cfg;
        cfg.target = LogTarget::Android;
        cfg.enable_console = true;
        cfg.level = spdlog::level::debug;
        init(cfg);
        return helix::ForkedValues{{"tail", tail_ring_buffer(200)}};
    });
    INFO(without_console.note);
    REQUIRE(without_console.ok);

    const std::string no_console = without_console.value("tail");
    REQUIRE(no_console.find("[Logging] Initialized: target=android") != std::string::npos);
    REQUIRE(no_console.find("console=no") != std::string::npos);

    // The Console target always gets one.
    const auto with_console = helix::run_in_forked_child([] {
        LogConfig cfg;
        cfg.target = LogTarget::Console;
        cfg.enable_console = true;
        cfg.level = spdlog::level::debug;
        init(cfg);
        return helix::ForkedValues{{"tail", tail_ring_buffer(200)}};
    });
    INFO(with_console.note);
    REQUIRE(with_console.ok);
    REQUIRE(with_console.value("tail").find("[Logging] Initialized: target=console, console=yes") !=
            std::string::npos);
}

TEST_CASE("tail_ring_buffer bounds output to num_lines", "[log_ring][subprocess]") {
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);

        for (int i = 0; i < 50; ++i) {
            spdlog::info("ring-count-entry-{}", i);
        }

        return helix::ForkedValues{{"tail", tail_ring_buffer(5)}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    auto tail = child.value("tail");
    REQUIRE(tail.find("ring-count-entry-49") != std::string::npos);
    REQUIRE(tail.find("ring-count-entry-45") != std::string::npos);
    // Older entries beyond the requested window must not appear.
    REQUIRE(tail.find("ring-count-entry-44") == std::string::npos);
    REQUIRE(tail.find("ring-count-entry-0\n") == std::string::npos);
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

TEST_CASE("set_runtime_level keeps the ring buffer capturing DEBUG at WARN",
          "[log_ring][subprocess]") {
    // The About-panel runtime level toggle must not starve the ring of debug.
    // A naive spdlog::set_level(warn) would set the logger floor to WARN and the
    // ring would miss debug; set_runtime_level() preserves the ring's floor.
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);
        set_runtime_level(spdlog::level::warn);

        spdlog::debug("ring-runtime-debug-AABBCC");
        spdlog::warn("ring-runtime-warn-DDEEFF");

        return helix::ForkedValues{{"tail", tail_ring_buffer(100)},
                                   {"effective", std::to_string(effective_log_level())}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    auto tail = child.value("tail");
    REQUIRE(tail.find("ring-runtime-debug-AABBCC") != std::string::npos);
    REQUIRE(tail.find("ring-runtime-warn-DDEEFF") != std::string::npos);

    // effective_log_level reflects the user-requested level, not the ring floor.
    REQUIRE(child.value("effective") == std::to_string(spdlog::level::warn));
}

// ============================================================================
// init_early() → init() handoff
// ============================================================================

TEST_CASE("init_early installs a ring sink whose contents survive into init",
          "[log_ring][subprocess]") {
    // Startup order is init_early() → Config (Phase 2) → init() (Phase 3), so
    // the entire config diagnostic trail — "Restored from backup", "Corrupt
    // config saved to", "Failed to parse" — is logged BEFORE init() runs. It was
    // being lost twice over: the early logger sat at WARN with no ring sink, and
    // init() then built a brand-new ring. One debug bundle showed the result — a
    // user-visible "settings were corrupted, restored from backup" toast and not
    // one matching line anywhere in a 20,000-line log_tail.
    //
    // Like the DEBUG-capture test above, this pins the default behaviour and so
    // assumes HELIX_BUNDLE_LOG_DEBUG is not set to 0.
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

// ============================================================================
// tail_best() prefers the ring buffer
// ============================================================================

TEST_CASE("tail_best prefers the ring buffer over file/syslog when populated",
          "[log_ring][subprocess]") {
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);

        spdlog::info("ring-tail-best-marker-XYZ");

        // No explicit paths → default cascade. The ring buffer is non-empty and the
        // current process, so it must win over any on-disk file the cascade finds.
        return helix::ForkedValues{{"tail", helix::logs::tail_best(200)}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    REQUIRE(child.value("tail").find("ring-tail-best-marker-XYZ") != std::string::npos);
}

TEST_CASE("tail_best honors an explicit paths list and skips the ring buffer",
          "[log_ring][subprocess]") {
    // When the caller pins explicit paths (the file-resolution test seam), the
    // ring buffer must NOT shadow them — same contract as the effective-file
    // skip. Emit a ring marker, then ask for a path that doesn't exist: the
    // result must not contain the ring marker (cascade falls through to empty).
    const auto child = helix::run_in_forked_child([] {
        init_console_logging(spdlog::level::info);
        spdlog::info("ring-should-not-leak-into-pinned-paths");

        return helix::ForkedValues{
            {"tail", helix::logs::tail_best(50, {"/nonexistent/pinned.log"})}};
    });
    INFO(child.note);
    REQUIRE(child.ok);

    REQUIRE(child.value("tail").find("ring-should-not-leak-into-pinned-paths") ==
            std::string::npos);
}

// ============================================================================
// init_early() routes libhv into spdlog
// ============================================================================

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

// The process-lifetime worker pools log at any moment, through the default
// logger's sink list. A capture that edits that list while one of them iterates
// it is a data race; ThreadSanitizer reports it here, and a plain build checks
// that the list is never edited at all.
TEST_CASE_METHOD(
    HelixTestFixture,
    "a log capture joins the default logger without editing its sink list while a worker "
    "logs",
    "[log_capture]") {
    const auto logger = spdlog::default_logger();
    const auto baseline = logger->sinks();
    REQUIRE(baseline.size() == 1);
    REQUIRE(baseline.front() == helix::log_capture_hub());

    // What logging::set_runtime_level(warn) leaves behind on the hub.
    helix::log_capture_hub()->set_level(spdlog::level::warn);
    {
        helix::LogCapture capture(8);
        spdlog::info("log-capture-probe");
        CHECK(capture.count_containing("log-capture-probe") == 1);
        CHECK(logger->sinks() == baseline);
    }

    std::atomic<bool> stop{false};
    std::thread worker([&stop] {
        while (!stop.load(std::memory_order_relaxed)) {
            spdlog::trace("log-capture-worker");
        }
    });
    bool sink_list_untouched = true;
    for (int i = 0; i < 200; ++i) {
        helix::LogCapture capture(8);
        sink_list_untouched &= logger->sinks() == baseline;
    }
    stop.store(true, std::memory_order_relaxed);
    worker.join();
    CHECK(sink_list_untouched);
}

TEST_CASE("a forked body that throws ends the child, and the parent says with what status",
          "[log_ring][log_capture]") {
    // Left alone, the throw would unwind into Catch2's runner inside the child,
    // which would report it and carry on running the rest of the shard.
    const auto result = helix::run_in_forked_child([]() -> helix::ForkedValues {
        throw std::runtime_error("the body failed");
        return {};
    });
    REQUIRE_FALSE(result.ok);
    CHECK(result.note == "the child exited with status 3");
}
