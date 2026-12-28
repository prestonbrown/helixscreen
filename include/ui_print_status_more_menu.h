// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_context_menu.h"

#include "paused_more_rows.h"

namespace helix::ui {

/**
 * @brief Print status's "More" menu: camera, timelapse, light and, while paused,
 * filament actions and picked macros
 *
 * Each row keeps the visibility rule its strip button had, bound in XML, so a
 * printer without a webcam lists no Camera row. The action id is one of the
 * kAction* constants, or kActionCancelled.
 */
class PrintStatusMoreMenu : public ContextMenu {
    HELIX_CONTEXT_MENU_KIND(PrintStatusMoreMenu)

  public:
    static constexpr int kActionCamera = 0;
    static constexpr int kActionTimelapse = 1;
    static constexpr int kActionLight = 2;

    static constexpr int kActionLoad = 3; ///< Then Unload and Purge
    static constexpr int kActionUnload = 4;
    static constexpr int kActionPurge = 5;
    static constexpr int kActionMacro1 = 6;
    static constexpr int kActionMacro2 = 7;

    /// The paused rows as the printer stands now. Rows show from this, and a tap
    /// runs only what it still lists.
    [[nodiscard]] static helix::PausedMoreRows current_paused_rows();

    /// Register the menu's row callbacks. Idempotent.
    static void register_callbacks();

  protected:
    const char* xml_component_name() const override {
        return "print_status_more_menu";
    }

  private:
    static void pick(int action);
};

} // namespace helix::ui
