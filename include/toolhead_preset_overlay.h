// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "toolhead_preset_slots.h"

#include <array>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: base_config_ held by value

namespace helix {

/**
 * @brief The Toolhead tile's preset picker: three button slots, and for the selected
 *        slot the nine positions, Park, the Z steps, Macro and Empty.
 *
 * GridEditMode opens it from the gear (PanelWidget::edit_settings_overlay()). Macro
 * switches the list to the printer's macros. Every pick is saved as it is made; keys
 * of the tile's config it does not own pass through a save untouched.
 */
class ToolheadPresetOverlay : public OverlayBase {
  public:
    ToolheadPresetOverlay() = default;
    HELIX_KIND_TAG(ToolheadPresetOverlay)

    const char* get_name() const override {
        return "Toolhead Presets";
    }
    const char* xml_component() const override {
        return "toolhead_preset_overlay";
    }

    /// Edit tile @p widget_id of @p panel_id at the next show().
    void edit(const std::string& panel_id, const std::string& widget_id);

    void init_subjects() override;
    void register_callbacks() override;
    void repopulate() override;
    bool rebuild_safe() const override {
        return true;
    }

    /// Edit slot @p index; the list goes back to the choices.
    void select_slot(std::size_t index);
    /// Put the choice at @p choice of the choice list into the selected slot. Macro opens
    /// the macro list instead.
    void pick_choice(std::size_t choice);
    /// Put macro @p name into the selected slot and go back to the choices.
    void pick_macro(const std::string& name);

    [[nodiscard]] const ToolheadPresetSlots& slots() const {
        return slots_;
    }
    [[nodiscard]] std::size_t selected_slot() const {
        return selected_;
    }
    [[nodiscard]] bool showing_macros() const {
        return showing_macros_;
    }

    /// The choices the list offers, in order: the nine positions, Park, Dock tool (only
    /// when @p can_dock_tool), Z up, Z down, Macro (its name left empty) and Empty.
    [[nodiscard]] static std::vector<ToolheadPresetSlot> choices(bool can_dock_tool);

  protected:
    void before_show() override;

  private:
    void apply(const ToolheadPresetSlot& slot);
    void publish_slot_texts();
    void populate_list();

    std::string panel_id_;
    std::string widget_id_;
    nlohmann::json base_config_;
    ToolheadPresetSlots slots_;
    std::size_t selected_ = 0;
    bool showing_macros_ = false;
    /// Whether the list offered Dock tool when last drawn; a pick indexes that list.
    bool can_dock_tool_ = false;

    SubjectManager subjects_;
    helix::Subject slot_subject_{};
    std::array<helix::Subject, kToolheadPresetSlotCount> slot_text_subjects_{};
    std::array<std::array<char, 64>, kToolheadPresetSlotCount> slot_text_bufs_{};
};

inline ToolheadPresetOverlay& get_toolhead_preset_overlay() {
    return lazy_global<ToolheadPresetOverlay>("ToolheadPresetOverlay");
}

} // namespace helix
