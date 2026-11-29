// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"

#include <map>
#include <mutex>
#include <set>
#include <string>

namespace helix {

/**
 * @brief Which fields of a subscription snapshot live frames have since overwritten
 *
 * The discovery subscription response is captured on the WebSocket thread and
 * replayed on the UI thread at the end of discovery, seconds later. Live
 * notify_status_update frames keep arriving in between and reach the UI first,
 * so a field the printer changed in that window (a print starting right after
 * the app connects) would be walked back by the replay, and Moonraker never
 * resends a value that has not changed again.
 *
 * Moonraker deltas name the top-level fields of each object that changed, so
 * the snapshot overlaid with every later delta is the current state. This
 * records the (object, field) pairs live frames write after start() and strips
 * them from the snapshot when it is replayed; the frames themselves carry the
 * newer values.
 *
 * Thread-safe: start() and note_live() run on the WebSocket thread, fresh_part()
 * on the UI thread.
 */
class StatusSnapshotFreshness {
  public:
    /// A snapshot was just captured: writes before this moment are older than it.
    void start();

    /// A live status object (the first param of notify_status_update) arrived.
    /// Recorded only between start() and the next fresh_part().
    void note_live(const nlohmann::json& status);

    /// @p snapshot without the fields live frames wrote since start(); an object
    /// left with no fields is dropped. Ends the recording: a snapshot is replayed
    /// once.
    nlohmann::json fresh_part(const nlohmann::json& snapshot);

  private:
    std::mutex mutex_;
    bool recording_ = false;
    std::map<std::string, std::set<std::string>> written_;
};

} // namespace helix
