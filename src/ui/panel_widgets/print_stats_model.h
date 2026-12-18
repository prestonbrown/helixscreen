// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "print_history_data.h"

#include <functional>

/// The server's lifetime print totals every print stats tile shows: one request to
/// Moonraker however many tiles are placed, and one answer they all read.
///
/// The cached job list may hold only the newest jobs (the startup load is
/// HistoryScope::RECENT in PrintHistoryManager), so it is not a source for "all time" on
/// a printer with a longer history; these totals are. Main thread only.
namespace helix::print_stats_model {

/// A tile copy is attached. Every hold() is matched by one release().
void hold();

/// A tile copy is detached. The last one drops the totals and any request still out, so
/// the next tile asks afresh.
void release();

/// Ask the server for its totals. Does nothing while a request is already out, so
/// copies that ask together send one.
void fetch_lifetime_totals();

/// The totals of the last reply, or nullptr before one arrived.
const PrintHistoryTotals* lifetime_totals();

/// @p listener runs on the main thread whenever the totals change. It must stay alive
/// until remove_listener().
void add_listener(const std::function<void()>* listener);
void remove_listener(const std::function<void()>* listener);

} // namespace helix::print_stats_model
