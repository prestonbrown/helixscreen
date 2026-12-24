// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "macro_param_modal.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "tile_preview.h"

#include <functional>
#include <string>
#include <vector>

namespace helix {

/**
 * @brief The Favorite Macro tile's settings panel: the macro to run, the tile's icon and
 *        color, and whether a tap asks first, beside the tile itself.
 *
 * Opened from the gear while the home screen is arranged
 * (PanelWidget::edit_settings_overlay()), and from an unconfigured tile when it is
 * tapped. Macro, Look and Options are the three parts of one panel; the tile, drawn by its
 * own widget (TilePreview), shows every change as it is made. Each change is saved
 * as it is made.
 */
class FavoriteMacroOverlay : public OverlayBase {
  public:
    FavoriteMacroOverlay() = default;
    ~FavoriteMacroOverlay() override;
    HELIX_KIND_TAG(FavoriteMacroOverlay)

    const char* get_name() const override {
        return "Favorite Macro Config";
    }
    const char* xml_component() const override {
        return "favorite_macro_overlay";
    }

    /// Edit tile @p widget_id of @p panel_id at the next show(). @p on_change runs after
    /// each save, for a tile the home grid does not rebuild afterwards.
    void edit(const std::string& panel_id, const std::string& widget_id,
              std::function<void()> on_change = nullptr);

    void init_subjects() override;
    void register_callbacks() override;
    void repopulate() override;
    void on_activate() override;
    bool rebuild_safe() const override {
        return true;
    }

    void select_macro(const std::string& name);
    void select_icon(const std::string& name);
    void select_color(uint32_t color);
    void select_require_confirmation(bool enabled);
    /// Opens the macro's saved-defaults editor (macro_takes_saved_defaults()
    /// macros only; the Options row is hidden otherwise). Stays open behind it.
    void open_defaults_editor();

  protected:
    void before_show() override;
    void on_deactivating(DeactivateReason reason) override;
    void on_dismissed() override;

  private:
    void load_config();
    void persist();
    void populate_macro_list();
    void populate_icon_grid();
    /// Opens the macro list with the configured macro in view.
    void scroll_macro_into_view();
    /// The icon the tile draws: the configured one, or "play" when none is set.
    std::string effective_icon() const;
    void refresh_highlights();
    /// Lights the macro list row naming macro_name_.
    void publish_macro_choice();
    /// Republishes fav_macro_has_param_defaults from the configured macro's
    /// parameter knowledge.
    void refresh_param_defaults_visible();
    void show_preview();

    std::string panel_id_;
    std::string widget_id_;
    std::function<void()> on_change_;

    std::string macro_name_;
    std::string icon_name_;
    uint32_t icon_color_ = 0;
    bool require_confirmation_ = true;

    /// The macro list's rows in order: row i names listed_macros_[i].
    std::vector<std::string> listed_macros_;

    SubjectManager subjects_;
    helix::Subject tab_subject_{};
    helix::Subject require_confirm_subject_{};
    /// 1 while the configured macro takes parameters (declared or free-form), so the
    /// Options part shows the "Default Parameters" row only for those.
    helix::Subject has_param_defaults_subject_{};

    TilePreview preview_;
    /// Saved-defaults editor opened from the Options part. Owned here so it is never
    /// shown by an already-destroyed panel.
    MacroParamModal param_modal_;
};

inline FavoriteMacroOverlay& get_favorite_macro_overlay() {
    return lazy_global<FavoriteMacroOverlay>("FavoriteMacroOverlay");
}

} // namespace helix
