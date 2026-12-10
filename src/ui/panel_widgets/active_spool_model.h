// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "active_material_provider.h"
#include "ams_types.h"

#include <optional>

namespace helix::active_spool_model {

/// The loaded spool as every active-spool tile shows it.
struct Spool {
    /// The active material, nullopt with no spool loaded.
    std::optional<ActiveMaterial> active;
    /// The lane or external spool the material comes from, for its color, finish and weight.
    std::optional<SlotInfo> source;
};

/// Create and publish the spool's texts, the same for every copy: `active_spool_loaded`,
/// `active_spool_material`, `active_spool_brand`, `active_spool_has_brand`,
/// `active_spool_weight`, `active_spool_has_weight`. Idempotent.
void init_subjects();

/// Resolve the loaded spool, write its texts into the subjects, and return it for the
/// caller's own drawing.
Spool refresh();

} // namespace helix::active_spool_model
