// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/invalid_sample_tracker.h"
#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "core/subject.h"
#include "hv/hlog.h"
#include "logging_init.h"
#include "lvgl/lvgl.h"
#include "lvgl_log_handler.h"
#include "subject_debug_registry.h"
#include "system/log_collector.h"
#include "system/monotonic_ring_sink.h"

#include <spdlog/details/log_msg.h>
#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/sinks/sink.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// The per-sink spdlog patterns, the monotonic column and MonotonicRingSink, the source of a debug
// bundle's log_tail. A pattern string alone passes when the custom %* flag was never registered, so
// some cases render through a real formatter.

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

// Log-volume policy for permanently-rejected samples (#1348)
//
// Logging every sample TemperatureHistoryManager::add_sample_internal() rejects
// is too much. The reject predicate is permanent for an open or unmounted
// thermistor, so on a six-tool machine with no tools mounted that comes to
// ~19 lines/sec forever: one field bundle was 95.5% this single message, which
// evicted everything else from the 20,000-line crash ring and cut the bundle's
// coverage to 16 minutes out of a 7.7 hour uptime.
//
// InvalidSampleTracker is the pure policy for it: report the two ends of
// a run of rejections plus a heartbeat on a doubling interval in between, so
// log volume is O(log uptime) instead of O(uptime) while a maintainer can still
// see which key was bad, what it was reading, for how long, and how many samples
// were dropped.
//
// No LVGL, no clock, no logging — the tracker is a pure function of the verdicts
// and timestamps fed to it, so these tests pin the policy directly.

using helix::InvalidSampleLog;
using helix::InvalidSampleReport;
using helix::InvalidSampleTracker;

namespace {

constexpr int64_t kOneSecondMs = 1000;
/// A thermistor reading -70°C, the shape reported in #1348 (min_temp: -100).
constexpr int kOpenThermistorDeci = -700;
constexpr int kSaneDeci = 2050;

/// Feed @p count invalid samples at 1 Hz starting at @p start_ms, collecting
/// every loggable report along with the offset at which it fired.
struct Emission {
    int64_t at_ms;
    InvalidSampleReport report;
};

std::vector<Emission> feed_invalid(InvalidSampleTracker& tracker, const std::string& key,
                                   int64_t count, int64_t start_ms = 0) {
    std::vector<Emission> out;
    for (int64_t i = 0; i < count; ++i) {
        const int64_t t = start_ms + i * kOneSecondMs;
        const InvalidSampleReport r = tracker.record(key, false, kOpenThermistorDeci, t);
        if (r.loggable()) {
            out.push_back({t, r});
        }
    }
    return out;
}

} // namespace

TEST_CASE("InvalidSampleTracker reports both ends of each key's runs", "[1348][logging]") {
    InvalidSampleTracker tracker;
    CHECK_FALSE(tracker.record("healthy", true, kSaneDeci, 0).loggable());
    CHECK(tracker.log_events() == 0);
    CHECK_FALSE(tracker.in_run("healthy"));

    const InvalidSampleReport first = tracker.record("heater_bed", false, -640, 5000);
    CHECK(first.what == InvalidSampleLog::Entered);
    CHECK(first.first_temp_deci == -640);
    CHECK_FALSE(tracker.record("heater_bed", false, -641, 6000).loggable());

    feed_invalid(tracker, "extruder2", 300);
    const int64_t events = tracker.log_events();
    const InvalidSampleReport recovered =
        tracker.record("extruder2", true, kSaneDeci, 300 * kOneSecondMs);
    REQUIRE(recovered.what == InvalidSampleLog::Recovered);
    CHECK(recovered.dropped == 300);
    CHECK(recovered.duration_ms == 300 * kOneSecondMs);
    CHECK(recovered.first_temp_deci == kOpenThermistorDeci);
    CHECK(recovered.last_temp_deci == kOpenThermistorDeci);
    CHECK(tracker.log_events() == events + 1);

    // Recovery closes only its own key's run, and healthy samples stay silent.
    CHECK_FALSE(tracker.in_run("extruder2"));
    CHECK(tracker.dropped_in_run("extruder2") == 0);
    CHECK_FALSE(tracker.record("extruder2", true, kSaneDeci, 301 * kOneSecondMs).loggable());
    CHECK(tracker.in_run("heater_bed"));
    CHECK(tracker.dropped_in_run("heater_bed") == 2);

    // A second bad run announces itself at once, not after the last run's backoff window.
    const InvalidSampleReport again = tracker.record("extruder2", false, -900, 302 * kOneSecondMs);
    CHECK(again.what == InvalidSampleLog::Entered);
    CHECK(again.dropped == 1);
    CHECK(again.first_temp_deci == -900);
    CHECK(again.duration_ms == 0);

    // The wall clock stepping backwards mid-run reads as zero age.
    const InvalidSampleReport stepped = tracker.record("extruder2", true, kSaneDeci, 0);
    REQUIRE(stepped.what == InvalidSampleLog::Recovered);
    CHECK(stepped.duration_ms == 0);
}

// The in-memory ring-buffer sink: the source of a debug bundle's log_tail. It reflects the live
// process and keeps DEBUG even when the persistent sinks run at WARN.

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

// Repeated LVGL warnings must not reach debug, the floor of the ring a debug bundle keeps: one
// untranslated tag re-resolved on a temperature tick fills it. Repeats go to trace; the first
// occurrence stays, so a missing tag or broken asset is still seen.

namespace {

/// Two capture sinks on the default logger, at the two thresholds the question
/// is actually about: `ring_` mirrors the debug bundle's in-memory ring (debug
/// floor), `all_` sees everything. Asking each what it kept is a direct model of
/// "would this have reached the bundle?" — no log-pattern parsing, so a change
/// to the format string cannot quietly turn these green.
class LevelCapture {
  public:
    LevelCapture()
        : ring_(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(256)),
          all_(std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(256)) {
        logger_ = spdlog::default_logger();
        prev_level_ = logger_->level();
        ring_->set_level(spdlog::level::debug);
        all_->set_level(spdlog::level::trace);
        helix::attach_log_sink(*logger_, ring_);
        helix::attach_log_sink(*logger_, all_);
        logger_->set_level(spdlog::level::trace);
    }

    ~LevelCapture() {
        helix::detach_log_sink(*logger_, ring_);
        helix::detach_log_sink(*logger_, all_);
        logger_->set_level(prev_level_);
    }

    /// Lines a debug-floored sink kept — i.e. what a debug bundle would ship.
    int in_ring(const std::string& needle) const {
        return count(ring_, needle);
    }

    /// Lines recorded at any level, including trace.
    int total(const std::string& needle) const {
        return count(all_, needle);
    }

    /// The first line recorded at any level containing @p needle, or "".
    std::string first_line_with(const std::string& needle) const {
        for (const auto& line : all_->last_formatted(256)) {
            if (line.find(needle) != std::string::npos) {
                return line;
            }
        }
        return "";
    }

  private:
    static int count(const std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt>& sink,
                     const std::string& needle) {
        int n = 0;
        for (const auto& line : sink->last_formatted(256)) {
            if (line.find(needle) != std::string::npos) {
                ++n;
            }
        }
        return n;
    }

    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> ring_;
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> all_;
    std::shared_ptr<spdlog::logger> logger_;
    spdlog::level::level_enum prev_level_;
};

/// The dedupe cache is process-global and survives across test cases, so every
/// case needs a body LVGL has never logged before or its "first occurrence"
/// assertion passes for the wrong reason.
std::string unique_tag(const char* discriminator) {
    return std::string("helix_dedupe_probe_") + discriminator;
}

// LV_LOG_WARN bakes LV_LOG_FILE / LV_LOG_LINE / __func__ into the message, so
// the deduped body is really (call site + text) — two warnings with identical
// text from different lines are different messages, and correctly so.
//
// Both emitters below therefore live in ONE function each, which is what
// production looks like: every missing-tag warning comes from lv_translation.c,
// and every retry from the one fs_open call in the decoder. Inlining these at
// the call sites would spread them across source lines and each repeat would
// read as a first occurrence.

void warn_missing_tag(const std::string& tag) {
    LV_LOG_WARN("`%s` tag is not found. Using the tag as translation.", tag.c_str());
}

void warn_asset_open_failed(const std::string& path) {
    LV_LOG_WARN("fs_open: Could not open file: %s", path.c_str());
}

} // namespace

TEST_CASE("LVGL log handler: repeats at different times still dedupe", "[logging][lvgl][bundle]") {
    helix::logging::register_lvgl_log_handler();
    LevelCapture logs;

    // LVGL stamps every record with its time and the gap since the previous one,
    // and a render-frame retry arrives at a different time each frame. Only the
    // text may decide whether it is a repeat.
    const std::string path = unique_tag("timed_asset") + ".png";
    for (int i = 0; i < 10; ++i) {
        warn_asset_open_failed(path);
        lv_tick_inc(7);
    }

    CHECK(logs.in_ring(path) == 1);
    CHECK(logs.total(path) == 10);
}

TEST_CASE("LVGL log handler: a retired sink drops LVGL traffic without touching spdlog",
          "[logging][lvgl][1473]") {
    helix::logging::register_lvgl_log_handler();
    LevelCapture logs;

    const std::string tag = unique_tag("retired");

    // The probe reaches spdlog while the sink is armed.
    warn_missing_tag(tag);
    REQUIRE(logs.total(tag) == 1);

    // Retired: the record is dropped inside the callback, before any spdlog
    // call. During static destruction this is what keeps lv_subject_deinit's
    // LV_LOG_WARN out of a freed logger.
    helix::logging::retire_lvgl_log_handler();
    warn_missing_tag(tag);
    CHECK(logs.total(tag) == 1);

    // Re-armed, the same message routes again (the dedupe class also keeps its
    // first-occurrence entry from before the retirement, so this is a repeat).
    helix::logging::register_lvgl_log_handler();
    warn_missing_tag(tag);
    CHECK(logs.total(tag) == 2);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "LVGL log handler: a subject type mismatch names the subject and maps to its anomaly",
    "[logging][lvgl][subject]") {
    helix::logging::register_lvgl_log_handler();
    LevelCapture logs;

    helix::Subject subject;
    subject.init_int(0);
    SubjectDebugRegistry::instance().register_subject(&subject, "helix_type_probe",
                                                      LV_SUBJECT_TYPE_INT, __FILE__, __LINE__);

    // An int subject read as a string: what a binding wired to the wrong subject does.
    // LVGL itself writes the warning, so the handler sees the exact text it ships.
    (void)lv_subject_get_string(&subject);

    const std::string warning = logs.first_line_with("subject->type");
    REQUIRE_FALSE(warning.empty());
    const char* code = helix::logging::anomaly_code_for_warning(warning);
    REQUIRE(code != nullptr);
    CHECK(std::string(code) == "subject_type_mismatch");
    CHECK(logs.total("Expected type: STRING") == 1);
    CHECK(logs.total("Subject: \"helix_type_probe\"") == 1);

    SubjectDebugRegistry::instance().unregister_subject(&subject);
}

#if !LV_DRAW_TRANSFORM_USE_MATRIX

#endif
