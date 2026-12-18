// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "json_fwd.h"
#include "tips_manager.h"

#include <lvgl.h>

namespace helix::tips_model {

/// The featured line (featured_tip.h) every tips tile can show, fetched by one
/// poll however many tiles are placed. Each tile decides from its own config
/// whether the line holds it (holds_tile()).

/// Create and publish `tips_featured_version`, bumped whenever a new featured
/// line arrives. Idempotent.
void init_subjects();

lv_subject_t* version_subject();
/// Death signal for version_subject().
SubjectLifetime lifetime();

/// Keep polling Moonraker for the featured line while at least one tile is on
/// screen; the first hold polls at once. @p replaces_tips: the holder lets
/// featured lines replace its tips, so a record that disappears is dropped.
/// Every hold is matched by one release with the same @p replaces_tips.
void hold_polling(bool replaces_tips);
void release_polling(bool replaces_tips);

/// Whether the poll timer is running.
bool polling();

/// The featured line last received; empty title when there is none.
const PrintingTip& featured();

/// Whether the featured line keeps a tile from its tips: while it is current
/// when it replaces them (@p featured_only), else for one rotation after it arrived,
/// and only if it was fresh then.
bool holds_tile(bool featured_only);

/// Take a poll's answer: @p value is the record. A new id becomes featured() and
/// bumps the version.
void apply_record(const nlohmann::json& value);
/// Take a poll's answer that there is no record.
void apply_missing();

} // namespace helix::tips_model
