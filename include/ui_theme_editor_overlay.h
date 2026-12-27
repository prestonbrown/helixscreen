// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_theme_editor_overlay.h
 * @brief Theme editor overlay with live preview
 */

#pragma once

#include "ui_color_picker_view.h"
#include "ui_theme_editor_menu.h"
#include "ui_widget_ref.h"

#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "helix/xml/indexed_subject_pool.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"
#include "theme_loader.h"

#include <array>
#include <functional>
#include <memory>

/**
 * @brief Theme editor overlay with live preview
 *
 * Allows editing theme colors and properties with immediate preview.
 * Tracks dirty state and prompts for save on exit.
 */
namespace helix::settings {

/// Makes @p theme (already on disk as `<filename>.json`) the active theme and applies it
/// live, the theme picker following.
void apply_as_active_theme(const helix::ThemeData& theme);

/// Writes @p theme to the user themes directory as `<filename>.json`, makes it the active
/// theme and applies it live: what the editor's Save and Save As run, and Web Setup's theme
/// save. False, changing nothing else, when the file cannot be written.
bool save_and_apply_theme(const helix::ThemeData& theme);

/// The filename a new theme named @p name saves under: the name lower-cased to
/// `[a-z0-9_]` (32 characters at most), made unique in @p themes_dir.
std::string new_theme_filename(const std::string& name, const std::string& themes_dir);

/// The editor's name (an English key) for palette slot @p index, ModePalette order.
const char* theme_role_label(size_t index);

} // namespace helix::settings

class ThemeEditorOverlay : public OverlayBase {
  public:
    ~ThemeEditorOverlay() override;

    //
    // OverlayBase Implementation
    //

    void init_subjects() override;
    void deinit_subjects();

    /**
     * @brief Create overlay UI from XML, rewire the back button and find the swatches
     * @param parent Parent widget to attach overlay to (usually screen)
     * @return Root object of overlay, or nullptr on failure
     */
    lv_obj_t* create(lv_obj_t* parent) override;

    /**
     * @brief Register XML event callbacks
     *
     * Registers swatch, slider, save, and close button callbacks.
     */
    void register_callbacks() override;

    /**
     * @brief Get human-readable overlay name
     * @return "Theme Editor"
     */
    [[nodiscard]] const char* get_name() const override {
        return "Theme Editor";
    }

    /// Freed on close, or kept for a fast reopen (OverlayRetention).
    bool destroy_on_close() const override {
        return true;
    }

    /**
     * @brief Called when overlay becomes visible
     */
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

    /**
     * @brief Clean up resources for async-safe destruction
     */
    void cleanup() override;
    void on_ui_destroyed() override;

    //
    // Theme Editor API
    //

    /**
     * @brief Check if theme has unsaved changes
     * @return true if there are unsaved modifications
     */
    [[nodiscard]] bool is_dirty() const {
        return dirty_;
    }

    /**
     * @brief Get the theme currently being edited
     * @return Reference to editing theme data
     */
    [[nodiscard]] const helix::ThemeData& get_editing_theme() const {
        return editing_theme_;
    }

    /**
     * @brief Load theme for editing
     * @param filename Theme filename (without .json extension)
     */
    void load_theme(const std::string& filename);

    /**
     * @brief Set which mode (dark/light) to edit
     * @param is_dark true to edit dark palette, false for light palette
     *
     * Call this before load_theme() to match the preview state.
     */
    void set_editing_dark_mode(bool is_dark);

  private:
    void update_swatch_colors();
    void update_property_sliders();
    void publish_property_values();
    void show_save_as_status(const char* text);
    void mark_dirty();
    void clear_dirty();

    // Back button handler, attached in create() to guard unsaved changes
    static void on_back_clicked(lv_event_t* e);

    // Instance handlers for slider property changes
    void handle_border_radius_changed(int value);
    void handle_border_width_changed(int value);
    void handle_border_opacity_changed(int value);
    void handle_shadow_intensity_changed(int value);
    void handle_widget_spacing_changed(int value);
    /// The Separate Cards switch: true for a card per widget, false for the fused card.
    void handle_separate_cards_changed(bool separate);
    void handle_button_style_changed(int index);
    void handle_progress_style_changed(int index);
    /// @p property is the theme file's key: background_style, card_corners or small_text.
    void handle_look_changed(const char* property, int index);
    void handle_button_radius_changed(int value);
    /// Puts the button radius slider at the corner size buttons are drawn with.
    void sync_button_radius_slider();

    // Instance handlers for action buttons
    void handle_save_clicked();
    void handle_save_as_clicked();
    void handle_reset_clicked();
    /// The header's more button: raise the Reset / Save As New menu under it
    void handle_more_clicked(lv_obj_t* anchor);
    void hide_more_menu();
    void perform_reset_to_default();

    void handle_swatch_click(int palette_index);
    /// Edit role @p palette_index in the inline picker: ring its bar, show its
    /// color and name in the picker, and scroll the bar into view.
    void select_role(int palette_index);
    /// The inline picker changed the edited role's color.
    void handle_role_color(uint32_t rgb);
    /// Publish role @p i's bar: color, hex and a text color that reads on it.
    void publish_role(size_t i);
    /// The edited roles' colors, for the picker's "This theme" strip.
    std::vector<uint32_t> theme_colors() const;
    void schedule_preview();
    void cancel_preview_timer();
    void show_save_as_dialog();
    void show_discard_confirmation(std::function<void()> on_discard);
    void update_title_dirty_indicator();
    void handle_back_clicked();

    // Save As dialog handlers
    void handle_save_as_confirm();

    helix::ThemeData editing_theme_;
    helix::ThemeData original_theme_;
    bool dirty_ = false;
    bool editing_dark_mode_ = true; ///< Which palette to edit (true=dark, false=light)

    /** @brief Get the active palette based on editing mode */
    [[nodiscard]] helix::ModePalette& get_active_palette();
    [[nodiscard]] const helix::ModePalette& get_active_palette() const;
    int editing_color_index_ = -1;

    lv_obj_t* panel_ = nullptr;
    /// One colour per palette slot; theme_editor_overlay.xml's swatches bind
    /// "theme_editor_role_color_<i>".
    helix::xml::IndexedSubjectPool swatch_color_pool_{"theme_editor_role_color",
                                                      helix::xml::IndexedSubjectPool::Type::Color};

    /// The role bars' names, hexes and light/dark flags (theme_role_bar.xml).
    helix::xml::IndexedSubjectPool role_name_pool_{"theme_editor_role_name",
                                                   helix::xml::IndexedSubjectPool::Type::String};
    helix::xml::IndexedSubjectPool role_hex_pool_{"theme_editor_role_hex",
                                                  helix::xml::IndexedSubjectPool::Type::String, 16};
    /// 1 when the role's color is light, so its bar's text is dark.
    helix::xml::IndexedSubjectPool role_light_pool_{"theme_editor_role_light",
                                                    helix::xml::IndexedSubjectPool::Type::Int};
    /// The inline picker editing the selected role.
    helix::ui::ColorPickerView picker_;
    helix::ui::ThemeEditorMenu more_menu_;
    /// The theme previews a moment after the last change, not on every drag step.
    lv_timer_t* preview_timer_ = nullptr;

    // Discard confirmation dialog tracking
    helix::ui::WidgetRef discard_dialog_;
    std::function<void()> pending_discard_action_;

    // Save As dialog tracking
    helix::ui::WidgetRef save_as_dialog_;

    // theme_editor_overlay.xml and theme_save_as_modal.xml bind these
    SubjectManager subjects_;
    helix::Subject title_subject_{};       ///< header title, "(Modified)" while dirty
    helix::Subject dirty_subject_{};       ///< 1 while there are unsaved edits
    helix::Subject radius_name_subject_{}; ///< border radius size, by name
    helix::Subject border_width_subject_{};
    helix::Subject border_opacity_subject_{};
    helix::Subject shadow_subject_{};
    helix::Subject spacing_name_subject_{};         ///< widget spacing step, by name
    helix::Subject separate_cards_subject_{};       ///< 1 when each widget has its own card
    helix::Subject button_style_subject_{};         ///< ButtonStyle, as the dropdown's index
    helix::Subject background_style_subject_{};     ///< BackgroundStyle, as the dropdown's index
    helix::Subject card_corners_subject_{};         ///< CardCorners, as the dropdown's index
    helix::Subject small_text_subject_{};           ///< SmallTextFace, as the dropdown's index
    helix::Subject progress_style_subject_{};       ///< ProgressStyle, as the dropdown's index
    helix::Subject button_radius_name_subject_{};   ///< button corner size, by name
    helix::Subject save_as_status_subject_{};       ///< Save As dialog's error line
    helix::Subject save_as_status_shown_subject_{}; ///< 1 while that line shows
    helix::Subject role_selected_subject_{};        ///< the role being edited
    char title_buf_[96]{};
    char radius_name_buf_[32]{};
    char spacing_name_buf_[32]{};
    char button_radius_name_buf_[32]{};
    char save_as_status_buf_[96]{};
};

/**
 * @brief Get global ThemeEditorOverlay instance
 * @return Reference to singleton instance (auto-initializes on first access)
 */
inline ThemeEditorOverlay& get_theme_editor_overlay() {
    return helix::lazy_global<ThemeEditorOverlay>("ThemeEditorOverlay");
}
