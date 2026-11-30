// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "logging_init.h"
#include "system/compressed_record_log.h"

#include <spdlog/sinks/base_sink.h>

#include <chrono>
#include <cstdint>
#include <cstring>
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
 * Storage is a CompressedRecordLog: each entry is a fixed binary header plus
 * the logger name and text, written into an open 16 KB chunk; full chunks are
 * sealed with LZ4 (about 3:1 on device logs) into a pool sized at
 * kPoolBytesPerEntry per entry. Every buffer is allocated up front, so a log
 * call never allocates; sealing a chunk costs one LZ4 compression per ~120
 * lines. A dump decompresses the chunks it needs. A line longer than
 * kMaxEntryBytes keeps its head and a truncation marker.
 */
class MonotonicRingSink final : public spdlog::sinks::base_sink<std::mutex> {
  public:
    /// Clock source, injectable so tests need no sleeps. Seconds since start.
    using ClockFn = std::function<double()>;

    /// Compressed pool per entry. Device logs seal at ~43 bytes an entry
    /// (header, logger name and text), so the pool holds its entry count with
    /// ~30% to spare.
    static constexpr size_t kPoolBytesPerEntry = 56;
    /// Uncompressed chunk size: large enough for LZ4 to find the repetition.
    static constexpr size_t kChunkBytes = 16384;
    /// One line's share of a chunk, so a single dump cannot flush it.
    static constexpr size_t kMaxEntryBytes = 4096;

    explicit MonotonicRingSink(size_t n_items, ClockFn clock = &monotonic_seconds)
        : q_{n_items, kChunkBytes, n_items * kPoolBytesPerEntry}, clock_{std::move(clock)} {}

    /// Bytes the ring allocated up front.
    size_t allocated_bytes() {
        std::lock_guard<std::mutex> lock(base_sink<std::mutex>::mutex_);
        return q_.allocated_bytes();
    }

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
        std::vector<std::string> storage;
        const auto entries = q_.tail(lim, storage);
        return format_range(entries, 0);
    }

    /**
     * @brief Oldest-first formatted lines, at most @p max_lines of them
     *
     * Counts printed lines, not entries: a collapsed run prints two, and a
     * window that starts inside one begins at its summary line. 0 means all.
     */
    std::vector<std::string> last_formatted_lines(size_t max_lines) {
        std::lock_guard<std::mutex> lock(base_sink<std::mutex>::mutex_);
        // Every entry prints at least one line, so max_lines entries suffice.
        std::vector<std::string> storage;
        const auto entries = q_.tail(max_lines, storage);
        size_t first = entries.size();
        size_t lines = 0;
        while (first > 0 && (max_lines == 0 || lines < max_lines)) {
            --first;
            lines += header_of(entries[first]).repeats > 0 ? 2 : 1;
        }
        auto out = format_range(entries, first);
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
        if (char* newest = q_.newest(); newest != nullptr && q_.newest_size() >= kHeaderBytes) {
            Header held = header_of({newest, q_.newest_size()});
            const std::string_view held_text(newest + kHeaderBytes,
                                             q_.newest_size() - kHeaderBytes);
            if (repeats(held, held_text, msg.level, name, payload)) {
                ++held.repeats;
                held.last_time_ns = to_ns(msg.time);
                held.last_mono = mono;
                std::memcpy(newest, &held, kHeaderBytes);
                return;
            }
        }
        Header header{};
        header.time_ns = to_ns(msg.time);
        header.mono = mono;
        header.thread_id = msg.thread_id;
        header.payload_size = static_cast<uint32_t>(std::min<size_t>(payload.size(), UINT32_MAX));
        header.name_size = static_cast<uint16_t>(name.size());
        header.level = static_cast<uint8_t>(msg.level);
        const std::string_view header_bytes(reinterpret_cast<const char*>(&header), kHeaderBytes);
        // The truncation marker always fits, even where a record is capped
        // below kMaxEntryBytes.
        const size_t max_entry = std::min(kMaxEntryBytes, q_.max_record_bytes() - kHeaderBytes);
        if (name.size() + payload.size() <= max_entry) {
            q_.append({header_bytes, name, payload});
        } else {
            const size_t keep = max_entry - name.size() - kTruncated.size();
            q_.append({header_bytes, name, payload.substr(0, keep), kTruncated});
        }
    }

    void flush_() override {}

  private:
    static constexpr std::string_view kTruncated = " [truncated]";
    static constexpr size_t kMaxNameBytes = 64;
    static_assert(kMaxNameBytes + kTruncated.size() < kMaxEntryBytes);

    // An entry's fixed-size header, stored as raw bytes ahead of its text.
    // Every field is explicit, padding included, so equal entries are equal
    // bytes and compress as such.
    struct Header {
        int64_t time_ns = 0;
        int64_t last_time_ns = 0;
        double mono = 0.0;
        double last_mono = 0.0;
        uint64_t thread_id = 0;
        uint32_t repeats = 0;
        /// The incoming payload's size before any truncation.
        uint32_t payload_size = 0;
        uint16_t name_size = 0;
        uint8_t level = spdlog::level::off;
        uint8_t reserved[5] = {};
    };
    static constexpr size_t kHeaderBytes = sizeof(Header);
    static_assert(kHeaderBytes == 56, "Header has no implicit padding");

    static Header header_of(std::string_view entry) {
        Header h;
        std::memcpy(&h, entry.data(), std::min(entry.size(), kHeaderBytes));
        return h;
    }

    static int64_t to_ns(spdlog::log_clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    }

    static spdlog::log_clock::time_point from_ns(int64_t ns) {
        return spdlog::log_clock::time_point(
            std::chrono::duration_cast<spdlog::log_clock::duration>(std::chrono::nanoseconds(ns)));
    }

    // A truncated entry repeats only a line of the same full size whose head
    // matches what the entry kept.
    static bool repeats(const Header& held, std::string_view held_text,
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
    std::vector<std::string> format_range(const std::vector<std::string_view>& entries,
                                          size_t first) {
        ReplayGuard guard;
        std::vector<std::string> out;
        out.reserve(entries.size() - first);
        for (size_t i = first; i < entries.size(); ++i) {
            if (entries[i].size() < kHeaderBytes) {
                continue;
            }
            const Header m = header_of(entries[i]);
            const std::string_view text = entries[i].substr(kHeaderBytes);
            const std::string_view name =
                text.substr(0, std::min<size_t>(m.name_size, text.size()));
            const std::string_view payload = text.substr(name.size());
            const auto level = static_cast<spdlog::level::level_enum>(m.level);
            spdlog::details::log_msg msg{from_ns(m.time_ns), spdlog::source_loc{}, name, level,
                                         payload};
            msg.thread_id = static_cast<size_t>(m.thread_id);
            guard.set_value(m.mono);
            append_formatted(msg, out);
            if (m.repeats > 0) {
                const std::string summary = fmt::format("[repeated {} more time{}] {}", m.repeats,
                                                        m.repeats == 1 ? "" : "s", payload);
                spdlog::details::log_msg last{from_ns(m.last_time_ns), spdlog::source_loc{}, name,
                                              level, summary};
                last.thread_id = static_cast<size_t>(m.thread_id);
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
    CompressedRecordLog q_;
    ClockFn clock_;
};

using MonotonicRingSinkMt = MonotonicRingSink;

} // namespace logging
} // namespace helix
