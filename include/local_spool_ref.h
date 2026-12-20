// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// How a lane record and a tag source name a spool of the printer's own registry (SPEC.md
// 6.2): `{"tracker": "local", "id": "<number>"}`.

#include "json_fwd.h"
#include "lane_tags.h"

#include <optional>
#include <string>

namespace helix::spool_registry {

/// The tracker name a lane's `spool` ref carries for a registry spool.
inline constexpr const char* kTracker = "local";

/// @p id as a record number: digits only, no leading zero, 1 to INT32_MAX. nullopt for
/// anything else.
[[nodiscard]] std::optional<int> parse_id(const std::string& id);

/// The registry spool @p ref names; nullopt for another tracker's ref or an id that is not a
/// record number.
[[nodiscard]] std::optional<int> local_id(const std::optional<lane_tags::SpoolRef>& ref);

/// The ref that names registry spool @p id.
[[nodiscard]] lane_tags::SpoolRef local_ref(int id);

/// local_ref() as the `spool` value of a lane record.
[[nodiscard]] nlohmann::json local_ref_json(int id);

/// The registry spool the `spool` value of lane record @p lane_record names.
[[nodiscard]] std::optional<int> parse_local_ref(const nlohmann::json& lane_record);

} // namespace helix::spool_registry
