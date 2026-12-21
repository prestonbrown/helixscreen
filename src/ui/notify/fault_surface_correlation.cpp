// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "fault_surface_correlation.h"

#include <chrono>
#include <deque>
#include <mutex>
#include <string_view>

namespace helix::fault_surface_correlation {

namespace {

using Clock = std::chrono::steady_clock;

/// See the header for why 3 s: it has to span `!!` broadcast -> AFC
/// pause_print() -> Moonraker status delta -> AmsAction::ERROR edge, which is
/// a full round trip on the slowest supported hardware.
constexpr auto kCausalWindow = std::chrono::milliseconds(3000);

/// Runaway guard. Nothing prunes on a write-only workload — a printer spraying
/// distinct error strings would otherwise grow this without bound between
/// queries. Well above the ~5 entries one multi-line fault produces.
constexpr size_t kMaxEntries = 64;

struct Entry {
    std::string detail;
    Clock::time_point recorded_at;
    bool modal = false;
};

/// The line Z-Mod appends when a failed filament change pauses the job. The
/// pause shows on the print status, so it is no news a second dialog adds.
/// "Print cancelled" is not here: a cancel is news the user must see.
constexpr std::string_view kPauseOutcomeLine = "Pausing print";

/// `text` without its trailing whitespace, CR included.
std::string_view trim_end(std::string_view text) {
    const auto last = text.find_last_not_of(" \t\r\n");
    return last == std::string_view::npos ? std::string_view{} : text.substr(0, last + 1);
}

/// `text` without a closing "Pausing print" line, whatever line ending or
/// trailing whitespace surrounds it.
std::string_view strip_pause_outcome(std::string_view text) {
    std::string_view body = trim_end(text);
    if (body.size() <= kPauseOutcomeLine.size() ||
        body.substr(body.size() - kPauseOutcomeLine.size()) != kPauseOutcomeLine)
        return body;
    body.remove_suffix(kPauseOutcomeLine.size());
    if (body.empty() || body.back() != '\n')
        return trim_end(text);
    return trim_end(body);
}

std::mutex& mu() {
    static std::mutex m;
    return m;
}

std::deque<Entry>& entries() {
    static std::deque<Entry> q;
    return q;
}

// Caller must hold mu().
void prune_locked() {
    const auto now = Clock::now();
    while (!entries().empty() && (now - entries().front().recorded_at) > kCausalWindow) {
        entries().pop_front();
    }
}

} // namespace

namespace {
/// Every record_surfaced() ever made; never reset, so a waiter's snapshot holds.
uint64_t& surfaced_total() {
    static uint64_t total = 0;
    return total;
}
} // namespace

void record_surfaced(const std::string& detail, bool as_modal) {
    if (detail.empty())
        return;
    std::lock_guard<std::mutex> lock(mu());
    prune_locked();
    while (entries().size() >= kMaxEntries) {
        entries().pop_front();
    }
    entries().push_back(Entry{detail, Clock::now(), as_modal});
    ++surfaced_total();
}

uint64_t surfaced_count() {
    std::lock_guard<std::mutex> lock(mu());
    return surfaced_total();
}

bool was_recently_surfaced(const std::string& detail) {
    if (detail.empty())
        return false;
    std::lock_guard<std::mutex> lock(mu());
    prune_locked();
    for (const auto& e : entries()) {
        if (e.detail == detail)
            return true;
    }
    return false;
}

bool only_wraps(const std::string& text, const std::string& cause) {
    const std::string_view bare_cause = trim_end(cause);
    if (bare_cause.empty())
        return false;
    const std::string_view body = strip_pause_outcome(text);
    if (body == bare_cause)
        return true;
    const std::string wrapped = ": " + std::string(bare_cause);
    return body.size() > wrapped.size() &&
           body.substr(body.size() - wrapped.size()) == std::string_view(wrapped);
}

namespace {
bool any_wrapped_cause(const std::string& detail, bool modal_only) {
    if (detail.empty())
        return false;
    std::lock_guard<std::mutex> lock(mu());
    prune_locked();
    for (const auto& e : entries()) {
        if (modal_only && (!e.modal || detail == e.detail))
            continue;
        if (only_wraps(detail, e.detail))
            return true;
    }
    return false;
}
} // namespace

bool was_recently_surfaced_within(const std::string& detail) {
    return any_wrapped_cause(detail, /*modal_only=*/false);
}

bool modal_recently_surfaced_within(const std::string& detail) {
    return any_wrapped_cause(detail, /*modal_only=*/true);
}

void clear_for_test() {
    std::lock_guard<std::mutex> lock(mu());
    entries().clear();
}

} // namespace helix::fault_surface_correlation
