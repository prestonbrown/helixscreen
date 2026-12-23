// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Where a pressure-advance result goes once a screen has one: the Spoolman
// spool it belongs to, and the Moonraker record other clients read
// (docs/devel/PRESSURE_ADVANCE_TUNING.md). Shared by every screen that ends
// with a K, tuned or measured, so they find the same spool and write the same
// record. Callbacks run on the API's thread; a screen wraps them in its own
// lifetime guard before touching UI.

#include "ams_error.h"
#include "moonraker_error.h"
#include "pa_tuning.h"
#include "spoolman_types.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace helix {
class IMoonrakerAPI;
}

namespace helix::pa {

/// What looking for a result's spool found.
enum class SpoolLookup {
    /// A spool whose filament can carry the value.
    Found,
    /// Spoolman answered, with no spool or one without a filament.
    NoSpool,
    /// Spoolman is not configured or did not answer.
    Unavailable,
};

/// The lookup outcome for a spool reply. A spool without a filament cannot
/// hold the value, which the user experiences the same as having no spool.
SpoolLookup classify_spool(const std::optional<SpoolInfo>& spool);

/// The tool a result is saved against: @p tuned_tool when a head was chosen for the run, else the
/// active tool, since lanes into one extruder leave no head to choose and the lane that feeds it
/// is the active tool's. Main thread.
int result_tool(int tuned_tool);

/// The Spoolman spool on the lane feeding `tool`, or 0 when no lane feeds it
/// or the lane names no spool. Main thread.
int spool_feeding_tool(int tool);

/// The lane a result for @p tool can be saved to: the lane feeding the tool, while it holds a
/// spool. `label` names it as the backend does ("Lane 2"). Main thread.
struct LaneTarget {
    int slot = -1;
    std::string label;
};
std::optional<LaneTarget> lane_for_result(int tool);

/// @p lane, found at its global_index, as a save target while it holds a spool. Main thread.
std::optional<LaneTarget> lane_target(const SlotInfo& lane);

/// The nozzle diameter on @p extruder as the printer reports it or its config states, or
/// nothing while unknown: the size a K found there belongs to.
std::optional<double> nozzle_on(const std::string& extruder);

/// @p lane (a lane_for_result() answer) with `k` found on `nozzle_mm` set on it through
/// commit_slot_edit(). Returns the commit's error, or SLOT_NOT_AVAILABLE when that lane no
/// longer holds a spool. Main thread.
AmsError save_to_lane(const LaneTarget& lane, float k, std::optional<double> nozzle_mm,
                      std::string_view source);

/// The note a screen shows once a result is saved: names the lane and/or the Spoolman filament
/// it went to. Both empty is an empty note.
std::string saved_note(const std::optional<LaneTarget>& lane, const std::string& filament_name);

/// What a screen does with Save to Spool's outcome. All run on the thread that finished the
/// step; a screen wraps them in its own lifetime guard.
struct SaveCallbacks {
    /// Everything that was asked for is written; `note` says where.
    std::function<void(const std::string& note)> saved;
    /// The Spoolman write failed; the lane, if any, was already written.
    std::function<void(const MoonrakerError&)> spoolman_failed;
    /// The lane refused the edit; nothing was written.
    std::function<void()> lane_refused;
};

/// Save `k` to @p lane (source "calibration", on `nozzle_mm`) and, when `spool` has a filament,
/// to that Spoolman filament. Either target alone is enough. @p lane and @p spool are what the
/// screen resolved and showed with the result, not the lanes as they stand at the tap. Main
/// thread.
void save_result(IMoonrakerAPI* api, const std::optional<LaneTarget>& lane, float k,
                 std::optional<double> nozzle_mm, const std::optional<SpoolInfo>& spool,
                 SaveCallbacks callbacks);

/// The spool a result belongs to: `tool_spool_id` when the printer assigns
/// spools per tool (> 0), Spoolman's active spool otherwise. `done` gets the
/// spool whenever Spoolman returned one, even one classify_spool() rejects,
/// so the record can still name it.
void find_result_spool(IMoonrakerAPI& api, int tool_spool_id,
                       std::function<void(SpoolLookup, const std::optional<SpoolInfo>&)> done);

/// `saved` with the spool's ids and name filled in.
SavedK with_spool(SavedK saved, const std::optional<SpoolInfo>& spool);

/// Record `saved` in Moonraker's database, keeping every other filament's and
/// extruder's entry. Failures are logged; nothing waits on this.
void publish_result(IMoonrakerAPI& api, const SavedK& saved);

/// Store `k` on Spoolman filament `filament_id`, where spool activation reads
/// it back. `field_label` names the extra field when Spoolman has to create it.
void save_to_filament(IMoonrakerAPI& api, int filament_id, float k, const std::string& field_label,
                      std::function<void()> on_saved,
                      std::function<void(const MoonrakerError&)> on_error);

/// The current time as ISO 8601 UTC, the record's `updated` format.
std::string utc_now_iso();

} // namespace helix::pa
