// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "filament_database.h"
#include "remote_screen_http_server.h"

#include <map>
#include <optional>
#include <string>

/// Web Setup's material table (docs/devel/plans/2026-12-01-web-setup-phase3-design.md,
/// "Slice 2"): every material's temperatures, flow and preheat macro, edited through the
/// functions the Material Temperatures screen saves with.
namespace helix::web_setup {

/// The most materials one POST may change.
inline constexpr size_t kMaxMaterialEdits = 32;

/**
 * @brief The materials routes, run on the UI thread (same handoff as the other routes).
 *
 * All or nothing: every record of a POST is rebuilt from its known fields and checked
 * (check_material_edit, the material in the table, the macro one the printer lists or the
 * one it has now) before any is saved. One-deep revert of the overrides the last POST
 * replaced, by material name, restored exactly.
 */
class MaterialsEndpoint {
  public:
    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return !revert_.empty();
    }
    /// Drops the pending revert: the server stopped, or every paired browser was forgotten.
    void forget_revert() {
        revert_.clear();
    }

  private:
    SetupReply get_materials() const;
    SetupReply apply(const std::string& body);
    SetupReply revert();

    /// Each material the last POST changed and the override it had (nullopt: none).
    std::map<std::string, std::optional<filament::MaterialOverride>> revert_;
};

} // namespace helix::web_setup
