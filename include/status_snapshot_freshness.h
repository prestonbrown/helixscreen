// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>

namespace helix {

/**
 * @brief Orders a subscription snapshot's replay against the live frames since it
 *
 * The discovery subscription response is captured on the WebSocket thread and
 * replayed on the UI thread at the end of discovery, seconds later. Live
 * notify_status_update frames keep arriving in between and reach the consumers
 * first, so a field the printer changed in that window (a print starting right
 * after the app connects) would be walked back by the replay, and Moonraker never
 * resends a value that has not changed again.
 *
 * Moonraker deltas name the top-level fields of each object that changed, so the
 * snapshot overlaid with every later delta is the current state. This records the
 * (object, field) pairs live frames write after start() and strips them from the
 * replay; the frames themselves carry the newer values.
 *
 * The replay is stripped and delivered under one lock, and a live frame is
 * recorded under it before the frame is delivered. A frame recorded before the
 * strip has its fields stripped from the replay; one recorded after it waits for
 * the replay's delivery to finish, so it lands after the replay. The lock is
 * recursive: a replay delivery that dispatches live status itself does not
 * deadlock. Nothing the replay's delivery runs may wait on the WebSocket thread.
 */
class StatusSnapshotFreshness {
  public:
    /// A snapshot was just captured: forget writes recorded for any earlier one.
    /// Returns the generation the snapshot's replay must present.
    uint64_t start();

    /// The connection that took the snapshot closed: stop recording and drop its
    /// replay (it is reported as already replayed).
    void stop();

    /// Record @p status (the first param of notify_status_update) while a replay is
    /// pending. Call before the frame is delivered to any consumer.
    void note_live(const nlohmann::json& status);

    /// Hand @p snapshot to @p deliver without the fields live frames wrote since
    /// start(); an object left with no fields is dropped. Generation 0 (a snapshot
    /// nothing recorded against) is delivered whole. A generation older than the
    /// current one belongs to a superseded snapshot, a generation already replayed
    /// has been delivered once, and one whose connection closed (stop()) has no
    /// record left to strip with: none of them is delivered.
    void deliver_replay(uint64_t generation, const nlohmann::json& snapshot,
                        const std::function<void(const nlohmann::json&)>& deliver);

  private:
    std::recursive_mutex mutex_;
    uint64_t generation_ = 0;
    bool recording_ = false;
    std::map<std::string, std::set<std::string>> written_;
};

} // namespace helix
