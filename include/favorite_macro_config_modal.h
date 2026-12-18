// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_modal.h"

#include "macro_param_modal.h"

#include <functional>
#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;

/// Edit-mode configuration modal for a FavoriteMacroWidget.
/// Tabs: Macro | Appearance | Options. Immediate-apply (no Save/Cancel).
class FavoriteMacroConfigModal : public Modal {
  public:
    using ChangeCallback = std::function<void()>;

    FavoriteMacroConfigModal(const std::string& widget_id, const std::string& panel_id,
                             ChangeCallback on_change = nullptr);

    const char* get_name() const override {
        return "Favorite Macro Config";
    }
    const char* component_name() const override {
        return "favorite_macro_config_modal";
    }
    HELIX_KIND_TAG(FavoriteMacroConfigModal)

    // Static XML event callbacks (registered in register_favorite_macro_widgets()).
    static void tab_macro_cb(lv_event_t* e);
    static void tab_appearance_cb(lv_event_t* e);
    static void tab_options_cb(lv_event_t* e);
    static void close_cb(lv_event_t* e);
    static void require_confirm_cb(lv_event_t* e);
    static void defaults_cb(lv_event_t* e);
    static void color_swatch_cb(lv_event_t* e);

  protected:
    void on_show() override;

  private:
    void load_config();
    void persist();
    void populate_macro_list();
    void populate_icon_grid();
    /// The icon the tile draws: the configured one, or "play" when none is set.
    std::string effective_icon() const;
    void refresh_highlights();
    /// Lights the macro list row naming macro_name_.
    void publish_macro_choice();
    void select_macro(const std::string& name);
    void select_icon(const std::string& name);
    void select_color(uint32_t color);
    void select_require_confirmation(bool enabled);
    /// Opens the macro's saved-defaults editor (macro_takes_saved_defaults()
    /// macros only; the Options row is hidden otherwise). Stays open behind it.
    void open_defaults_editor();
    /// Republishes fav_macro_has_param_defaults from the configured macro's
    /// parameter knowledge.
    void refresh_param_defaults_visible();
    IMoonrakerAPI* get_api() const;

    std::string widget_id_;
    std::string panel_id_;
    ChangeCallback on_change_;

    std::string macro_name_;
    std::string icon_name_;
    uint32_t icon_color_ = 0;
    bool require_confirmation_ = true;

    lv_obj_t* macro_list_ = nullptr;
    /// The macro list's rows in order: row i names listed_macros_[i].
    std::vector<std::string> listed_macros_;
    lv_obj_t* icon_grid_ = nullptr;

    /// Saved-defaults editor opened from the Options tab. Owned here so it is
    /// never shown by an already-destroyed config modal.
    MacroParamModal param_modal_;
};

/// Registers the two C++-owned subjects (process-lifetime) used by the modal XML:
/// fav_macro_config_tab and fav_macro_require_confirm.
/// Called from register_favorite_macro_widgets(). Idempotent.
void register_favorite_macro_config_subjects();

} // namespace helix
