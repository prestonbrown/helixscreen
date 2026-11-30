// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "logging_init.h"
#include "system/record_ring.h"

#include <spdlog/sinks/base_sink.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {
namespace logging {

/**
 * @brief In-memory ring sink that stamps CLOCK_MONOTONIC at log time
 *
 * Replaces spdlog's ringbuffer_sink for the debug-bundle log_tail. The upstream
 * sink stores raw messages and formats them in last_formatted(), which means
 * the `%*` flag reads the clock at DUMP time and every line in a 2000-line dump
 * receives the same monotonic value. Worse, the step detector then compares a
 * real wall-clock delta against a monotonic delta of ~0 and fires on every idle
 * gap over a second: bundle TDQCCQB3 carried 97 CLOCK_STEP annotations summing
 * to 8978 s, which is the whole session.
 *
 * Here sink_it_() records the offset alongside the message and last_formatted()
 * replays it, so the column means what it says. Formatting stays at dump time
 * (the log path keeps its single preallocated block and does no formatting),
 * which is what the constrained MIPS/ARM targets need — the ring runs at debug
 * level while the persistent sinks sit at warning.
 *
 * A run of identical lines (same logger, level and text) occupies one entry: a
 * poller logging the same line every few seconds would otherwise push the rest
 * of the session out of a small device's ring within hours. The dump prints the
 * first line of the run, then one summary line stamped with the last repeat.
 *
 * Storage is one preallocated RecordRing: a compact metadata slot per entry and
 * the logger name and text in a shared byte buffer sized at
 * kTextBytesPerEntry per entry, so the ring costs the same whether it is
 * empty or full and a log call never allocates. A line longer than
 * kMaxEntryBytes keeps its head and a truncation marker.
 */
class MonotonicRingSink final : public spdlog::sinks::base_sink<std::mutex> {
  public:
    /// Clock source, injectable so tests need no sleeps. Seconds since start.
    using ClockFn = std::function<double()>;

    /// Text budget per entry. Device logs average ~80 bytes a line (logger
    /// name included), p99 ~200, so a full ring still holds its entry count.
    static constexpr size_t kTextBytesPerEntry = 96;
    /// One line's share of the text buffer, so a single dump cannot flush it.
    static constexpr size_t kMaxEntryBytes = 4096;

    explicit MonotonicRingSink(size_t n_items, ClockFn clock = &monotonic_seconds)
        : q_{n_items, n_items * kTextBytesPerEntry}, clock_{std::move(clock)} {}

    /**
     * @brief Oldest-first formatted lines, each carrying its own log-time offset
     *
     * @param lim Maximum entries to return, newest-biased; 0 means all. A
     *            collapsed run is one entry and prints two lines, so a ring
     *            dumped at its capacity ships everything it holds.
     *
     * Deterministic: repeated calls on unchanged content return identical
     * output, because the replay guard resets the formatter's step memory on
     * entry rather than carrying it across dumps.
     */
    std::vector<std::string> last_formatted(size_t lim = 0) {
        std::lock_guard<std::mutex> lock(base_sink<std::mutex>::mutex_);
        const size_t available = q_.size();
        const size_t count = lim > 0 ? (lim < available ? lim : available) : available;
        return format_range(available - count, available);
    }

    /**
     * @brief Oldest-first formatted lines, at most @p max_lines of them
     *
     * Counts printed lines, not entries: a collapsed run prints two, and a
     * window that starts inside one begins at its summary line. 0 means all.
     */
    std::vector<std::string> last_formatted_lines(size_t max_lines) {
        std::lock_guard<std::mutex> lock(base_sink<std::mutex>::mutex_);
        const size_t available = q_.size();
        size_t first = available;
        size_t lines = 0;
        while (first > 0 && (max_lines == 0 || lines < max_lines)) {
            --first;
            lines += q_.meta(first).repeats > 0 ? 2 : 1;
        }
        auto out = format_range(first, available);
        if (max_lines > 0 && out.size() > max_lines) {
            out.erase(out.begin(),
                      out.begin() + static_cast<std::ptrdiff_t>(out.size() - max_lines));
        }
        return out;
    }

    /// Drop every held entry.
    void clear() {
        std::lock_guard<std::mutex> lock(base_sink<std::mutex>::mutex_);
        q_.clear();
    }

    /// Entry count currently held.
    size_t size() {
        std::lock_guard<std::mutex> lock(base_sink<std::mutex>::mutex_);
        return q_.size();
    }

  protected:
    void sink_it_(const spdlog::details::log_msg& msg) override {
        // Stamp here, not in last_formatted(). This is the entire point of the
        // class; see the header comment.
        const double mono = clock_ ? clock_() : 0.0;
        const std::string_view name(msg.logger_name.data(),
                                    std::min(msg.logger_name.size(), kMaxNameBytes));
        const std::string_view payload(msg.payload.data(), msg.payload.size());
        if (!q_.empty()) {
            Meta& newest = q_.meta(q_.size() - 1);
            if (repeats(newest, q_.text(q_.size() - 1), msg.level, name, payload)) {
                ++newest.repeats;
                newest.last_time = msg.time;
                newest.last_mono = mono;
                return;
            }
        }
        Meta meta;
        meta.time = msg.time;
        meta.mono = mono;
        meta.thread_id = msg.thread_id;
        meta.payload_size = static_cast<uint32_t>(std::min<size_t>(payload.size(), UINT32_MAX));
        meta.name_size = static_cast<uint16_t>(name.size());
        meta.level = static_cast<uint8_t>(msg.level);
        // A ring smaller than one maximal line still has room for the marker:
        // the smallest ring's text buffer outsizes the longest name plus it.
        const size_t max_entry = std::min(kMaxEntryBytes, q_.capacity_bytes());
        if (name.size() + payload.size() <= max_entry) {
            q_.push_back(meta, {name, payload});
        } else {
            const size_t keep = max_entry - name.size() - kTruncated.size();
            q_.push_back(meta, {name, payload.substr(0, keep), kTruncated});
        }
    }

    void flush_() override {}

  private:
    static constexpr std::string_view kTruncated = " [truncated]";
    static constexpr size_t kMaxNameBytes = 64;
    static_assert(kMaxNameBytes + kTruncated.size() < kMaxEntryBytes);
    static_assert(kMaxNameBytes + kTruncated.size() < kTextBytesPerEntry,
                  "a one-line ring fits a maximal name and the marker");

    struct Meta {
        spdlog::log_clock::time_point time{};
        spdlog::log_clock::time_point last_time{};
        double mono = 0.0;
        double last_mono = 0.0;
        size_t thread_id = 0;
        uint32_t repeats = 0;
        /// The incoming payload's size before any truncation.
        uint32_t payload_size = 0;
        uint16_t name_size = 0;
        uint8_t level = spdlog::level::off;
    };

    // A truncated entry repeats only a line of the same full size whose head
    // matches what the entry kept.
    static bool repeats(const Meta& held, std::string_view held_text,
                        spdlog::level::level_enum level, std::string_view name,
                        std::string_view payload) {
        if (held.level != static_cast<uint8_t>(level) || held.name_size != name.size() ||
            held.payload_size != payload.size() || held_text.substr(0, name.size()) != name) {
            return false;
        }
        std::string_view held_payload = held_text.substr(name.size());
        if (held_payload.size() != payload.size()) {
            held_payload.remove_suffix(std::min(kTruncated.size(), held_payload.size()));
            payload = payload.substr(0, held_payload.size());
        }
        return held_payload == payload;
    }

    // Caller holds the sink mutex.
    std::vector<std::string> format_range(size_t first, size_t available) {
        ReplayGuard guard;
        std::vector<std::string> out;
        out.reserve(available - first);
        for (size_t i = first; i < available; ++i) {
            const Meta& m = q_.meta(i);
            const std::string_view text = q_.text(i);
            const std::string_view name = text.substr(0, m.name_size);
            const std::string_view payload = text.substr(m.name_size);
            const auto level = static_cast<spdlog::level::level_enum>(m.level);
            spdlog::details::log_msg msg{m.time, spdlog::source_loc{}, name, level, payload};
            msg.thread_id = m.thread_id;
            guard.set_value(m.mono);
            append_formatted(msg, out);
            if (m.repeats > 0) {
                const std::string summary = fmt::format("[repeated {} more time{}] {}", m.repeats,
                                                        m.repeats == 1 ? "" : "s", payload);
                spdlog::details::log_msg last{m.last_time, spdlog::source_loc{}, name, level,
                                              summary};
                last.thread_id = m.thread_id;
                guard.set_value(m.last_mono);
                append_formatted(last, out);
            }
        }
        return out;
    }

    void append_formatted(const spdlog::details::log_msg& msg, std::vector<std::string>& out) {
        spdlog::memory_buf_t formatted;
        base_sink<std::mutex>::formatter_->format(msg, formatted);
        out.emplace_back(formatted.data(), formatted.size());
    }

    /// Scoped activation of the thread-local replay state, exception-safe so a
    /// throwing formatter cannot leave live sinks replaying a stale offset.
    class ReplayGuard {
      public:
        ReplayGuard() {
            auto& r = detail::monotonic_replay();
            r.active = true;
            r.reset_sequence = true;
        }
        void set_value(double v) const {
            detail::monotonic_replay().value = v;
        }
        ~ReplayGuard() {
            auto& r = detail::monotonic_replay();
            r.active = false;
            r.reset_sequence = false;
        }
        ReplayGuard(const ReplayGuard&) = delete;
        ReplayGuard& operator=(const ReplayGuard&) = delete;
    };

    // Source locations are not kept: no sink pattern renders them.
    RecordRing<Meta> q_;
    ClockFn clock_;
};

using MonotonicRingSinkMt = MonotonicRingSink;

} // namespace logging
} // namespace helix
