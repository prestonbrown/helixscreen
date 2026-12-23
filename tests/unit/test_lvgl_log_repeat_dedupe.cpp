// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Repeated LVGL warnings must not reach debug, the floor of the ring a debug bundle keeps: one
// untranslated tag re-resolved on a temperature tick fills it. Repeats go to trace; the first
// occurrence stays, so a missing tag or broken asset is still seen.

#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "lvgl_log_handler.h"
#include "subject_debug_registry.h"

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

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
