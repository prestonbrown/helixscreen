// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::toolchanger_addon {

/// The stages of a load the firmware runs itself (Z-Mod's CHANGE_TOOL LANE=...),
/// in the order it runs them.
enum class FwLoadStage { Home, Pick, Heat, Load, Dock };

/// What one console line says about the firmware's load.
enum class FwLoadEvent { None, Pick, Heating, Heated, Loading, Dock, Homed };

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
    /// Starts a load. A homing stage leads when the machine is not homed. A tool
    /// already on the carriage may be docked and picked again, so its pick stage
    /// is optional. The dock stage lights only after the filament stage: a dock
    /// before the pickup is the firmware putting the old tool away.
    void begin(bool tool_mounted, bool needs_home);
    /// Starts a load nothing of ours dispatched (a console LOAD_FILAMENT): the
    /// stages the console can prove, heating and loading.
    void begin_console();
    void end();
    [[nodiscard]] bool active() const {
        return active_;
    }

    /// Folds one event in; true when the lit stage moved.
    bool apply(FwLoadEvent event);

    [[nodiscard]] const std::vector<FwLoadStage>& stages() const {
        return stages_;
    }
    /// Whether the stage at @p index may go unlit.
    [[nodiscard]] bool optional(size_t index) const {
        return index < stages_.size() && stages_[index] == FwLoadStage::Pick && pick_optional_;
    }
    /// Whether the lit stage is the heating one.
    [[nodiscard]] bool heating() const {
        return active_ && index_ >= 0 && stages_[static_cast<size_t>(index_)] == FwLoadStage::Heat;
    }
    /// Index into stages() of the lit stage, -1 before any evidence.
    [[nodiscard]] int index() const {
        return index_;
    }
    [[nodiscard]] std::optional<AmsAction> action() const;

  private:
    bool active_ = false;
    bool pick_optional_ = false;
    std::vector<FwLoadStage> stages_;
    int index_ = -1;
};

} // namespace helix::toolchanger_addon
