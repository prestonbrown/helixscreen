// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

namespace helix::printer_image_model {

/// The printer's name under every printer image copy: printer_type_text, and
/// printer_info_visible (0 hidden, 1 shown).

/// Create and publish the subjects. Idempotent.
void init_subjects();

/// Show @p display_name under the picture.
void show_printer_name(const std::string& display_name);

} // namespace helix::printer_image_model
