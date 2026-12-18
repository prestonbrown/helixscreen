// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix {

/// What every Print Status tile shows while idle: `print_status_idle_filename`,
/// `print_status_idle_detail` ("Completed 23h ago · 18m"), `print_status_idle_has_last`
/// (1 when there is a print to reprint) and `print_status_idle_thumb_path`. One set
/// however many tiles are placed.

/// Create and publish the subjects. Idempotent.
void print_status_model_init_subjects();

/// The newest reprintable print, or none (@p has_last false: "No prints yet").
void print_status_model_set_idle_text(const char* filename, const char* detail, bool has_last);

/// The idle picture's source. @p src must outlive the tiles showing it.
void print_status_model_set_idle_thumb(const char* src);

/// The idle picture before history names one: the placeholder the print-thumbnail
/// subject publishes for a file with none.
const char* print_status_model_placeholder_thumb();

} // namespace helix
