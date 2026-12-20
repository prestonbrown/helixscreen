// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::toolchanger_addon {

/// The stages of a load the firmware runs itself (Z-Mod's CHANGE_TOOL LANE=...),
/// in the order it runs them.
enum class FwLoadStage { Pick, Heat, Load, Dock };

/// What one console line says about the firmware's load.
enum class FwLoadEvent { None, Pick, Heating, Heated, Dock };

/// Reads one console line. The temperature wait lines carry the swap macro's
/// `_T_IN_ZCOLOR` token, so they are told apart before the swap markers.
[[nodiscard]] FwLoadEvent parse_fw_load_line(const std::string& line);

[[nodiscard]] const char* fw_load_stage_label(FwLoadStage stage);
[[nodiscard]] AmsAction fw_load_stage_action(FwLoadStage stage);

/// Where a firmware-run load stands, from the evidence the console gives. A
/// stage lights only when its own evidence arrives, and never one behind the
/// stage already lit.
class FwLoadSteps {
  public:
    /// Starts a load. A tool already on the carriage has no pick stage.
    void begin(bool tool_mounted);
    void end();
    [[nodiscard]] bool active() const {
        return active_;
    }

    /// Folds one event in; true when the lit stage moved.
    bool apply(FwLoadEvent event);

    [[nodiscard]] const std::vector<FwLoadStage>& stages() const {
        return stages_;
    }
    /// Index into stages() of the lit stage, -1 before any evidence.
    [[nodiscard]] int index() const {
        return index_;
    }
    [[nodiscard]] std::optional<AmsAction> action() const;

  private:
    bool active_ = false;
    std::vector<FwLoadStage> stages_;
    int index_ = -1;
};

} // namespace helix::toolchanger_addon
