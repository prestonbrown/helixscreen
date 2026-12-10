// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_panel_console.h"

#include <cstddef>
#include <deque>
#include <functional>
#include <string>

namespace helix::gcode_console_model {

/// The console lines every console tile's tail shows: one notify_gcode_response
/// subscription and one server.gcode_store fetch however many tails are live.
/// Lines are filtered as the console overlay filters them and kept oldest-first.

using Entry = ConsolePanel::GcodeEntry;

/// Lines kept. More than any tile shows, so a taller tile fills from what is here.
constexpr size_t kMaxLines = 50;

/// What a listener is told after the lines change.
enum class Change {
    Replaced, ///< The whole history was replaced; redraw from lines().
    Appended, ///< One line was added at the back, and the front may have dropped.
};

using Listener = std::function<void(Change)>;

/// Listen while a tail is on screen; every hold() is matched by one release()
/// of the id it returns. The first hold loads the firmware filter, subscribes
/// and fetches the store; the last release unsubscribes and drops the lines.
int hold(Listener listener);
void release(int id);

/// The kept lines, oldest first. Empty while nothing holds.
const std::deque<Entry>& lines();

/// The live subscription's handler name, empty while nothing holds.
const std::string& handler_name();

} // namespace helix::gcode_console_model
