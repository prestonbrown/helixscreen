// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared by the ams_backend_snapmaker*.cpp files only.

#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker.h"
#include "lane_translation.h"
#include "snapmaker_channel_state.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace helix {

using snapmaker::ChannelStateInfo;
using snapmaker::classify_channel_state;

/// Short enough to parse as an index without overflowing.
inline bool is_parsable_index(std::string_view digits) {
    return !digits.empty() && digits.size() < 10 &&
           std::all_of(digits.begin(), digits.end(),
                       [](unsigned char c) { return std::isdigit(c) != 0; });
}

/// The firmware's spelling of "nothing set" for a print_task_config string
/// field (filament_type, filament_vendor).
inline bool is_unset_task_field(const std::string& value) {
    return value.empty() || value == "NONE";
}

/// @p value as SlotInfo carries it: an unset task field is an empty string,
/// never the literal.
inline std::string task_field_value(const std::optional<std::string>& value) {
    return value.has_value() && !is_unset_task_field(*value) ? *value : std::string{};
}

// ams_backend_snapmaker_edits.cpp
/// Whether @p material is soft. The firmware's table has no row for a grade such as "TPU-85A", so
/// this asks the material database, then the family name when no letter follows it ("PVA+",
/// "TPU95A", not "TPUX").
bool is_soft_material(std::string_view material);
/// Empty when the record's brand cannot carry the line: the firmware stores a placeholder SUB_TYPE
/// beside any other vendor's spool.
std::string tag_spool_name(const helix::ams::Observation& record);
/// The spool name the lane's tag states, or empty; never an echo of an edit.
std::string tag_product_line(helix::ams::LaneId lane);

// ams_backend_snapmaker_faults.cpp
// The status line for a channel fault. A token with no wording of its own on a failed operation
// reads as that failure; the firmware's coded line that follows explains it.
std::string channel_fault_detail(bool from_error_token, const std::string& error,
                                 const std::string& op_state, helix::ui::LaneNoun noun,
                                 int lane_index);

// ams_backend_snapmaker_jobs.cpp
/// "Load 2 of 4": the head now in progress, from the plan's translated words.
std::string batch_progress_text(const AmsBackendSnapmaker::BatchPlan& plan);

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
