// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

#include <optional>

/**
 * @file ui_button.h
 * @brief Semantic button widget with variant styles, icons, and auto-contrast
 *
 * Provides a <ui_button> XML widget with:
 * - Semantic variants: primary, secondary, danger, success, tertiary, warning, ghost
 * - Optional icon support with auto-contrast (light icon on dark bg, dark on light)
 * - Auto-contrast text: automatically picks light/dark text based on bg luminance
 * - Reactive styling: updates automatically when theme changes
 *
 * Usage in XML:
 *   <ui_button variant="primary" text="Save"/>
 *   <ui_button variant="danger" text="Delete"/>
 *   <ui_button variant="secondary" text="Cancel"/>
 *   <ui_button variant="ghost" text="Skip"/>
 *   <ui_button icon="heat_wave" text="Dryer"/>
 *   <ui_button icon="settings" text=""/>
 *   <ui_button icon="cog" icon_position="right" text="Settings"/>
 *   <ui_button bind_icon="light_icon_subject" text="Light"/>
 *
 * Attributes:
 * - variant: Button style variant (default: "primary")
 *   - primary: ThemeManager::get_style(StyleRole::ButtonPrimary) (primary/accent color bg)
 *   - secondary: ThemeManager::get_style(StyleRole::ButtonSecondary) (surface color bg)
 *   - danger: ThemeManager::get_style(StyleRole::ButtonDanger) (danger/red color bg)
 *   - success: ThemeManager::get_style(StyleRole::ButtonSuccess) (success/green color bg)
 *   - tertiary: ThemeManager::get_style(StyleRole::ButtonTertiary) (tertiary color bg)
 *   - warning: ThemeManager::get_style(StyleRole::ButtonWarning) (warning/amber color bg)
 *   - ghost: ThemeManager::get_style(StyleRole::ButtonGhost) (transparent bg)
 *   The theme's button_style draws the accent variants solid, tonal, tinted or outline.
 *
 * - solid: "true" keeps an accent variant solid whatever the theme's button_style,
 *   for a dialog's confirming action.
 *
 * - text: Button label text (optional, can be empty for icon-only buttons)
 *
 * - bind_text: Subject name for dynamic text binding (string subject)
 *
 * - icon: Icon name from MDI font (optional, e.g., "settings", "heat_wave", "cog")
 *   Icon uses auto-contrast just like text.
 *
 * - bind_icon: Subject name for dynamic icon binding (string subject containing icon name)
 *   The subject value should be an icon name (e.g., "light", "light_off", "play", "pause").
 *   When the subject changes, the icon updates automatically.
 *
 * - icon_position: Where to place icon relative to text (default: "left")
 *   - "left": Icon before text (horizontal flex)
 *   - "right": Icon after text (horizontal flex)
 *   - "top": Icon stacked above text (vertical flex)
 *   - "bottom": Icon stacked below text (vertical flex)
 *   Applies to icons from the static icon= attribute and to icons created later
 *   by a bind_icon subject alike.
 *
 * Layout:
 * - Icon + text: Horizontal flex layout with small gap between
 * - Icon only: Centered icon
 * - Text only: Centered text
 *
 * Icon-only state: while a button shows its icon and no label (it has no text,
 * or a label-hiding rule has collapsed it), it carries LV_STATE_USER_4, so an
 * XML style with selector="user_4" shapes the icon-only form (header_action's
 * circle). The label-hiding attributes bind only on a button with an icon,
 * static or bound: hiding the label of a text-only button would leave it blank.
 *
 * Auto-contrast is computed using luminance formula:
 *   L = (299*R + 587*G + 114*B) / 1000
 * If L < 128 (dark bg): light text/icon (ThemeManager text contrast helpers)
 * If L >= 128 (light bg): dark text/icon (ThemeManager text contrast helpers)
 */

/**
 * @brief Initialize the ui_button custom widget
 *
 * Registers the <ui_button> XML widget with LVGL's XML parser.
 * Must be called after lv_xml_init() and after theme is initialized.
 */
void ui_button_init();

/**
 * @brief Drop the memoized icon_font_sm lookup so the next button re-reads it
 *
 * icon_font_sm is responsive, and this widget resolves it once for the whole
 * process. Called from theme_manager_register_responsive_fonts() so a
 * breakpoint change reaches button icons too (#1210); see
 * helix::ui::icon::invalidate_font_cache() for the same problem in <icon>.
 */
void ui_button_invalidate_icon_font_cache();

/**
 * @brief Set the text of a ui_button's label
 * @param btn The ui_button widget
 * @param text New label text
 *
 * Safe to call on any lv_obj — returns silently if not a ui_button
 * or if the button has no label (icon-only).
 */
void ui_button_set_text(lv_obj_t* btn, const char* text);

/**
 * @brief Change the icon of an existing ui_button at runtime
 *
 * Looks up the icon name via helix::ui::icon::lookup_codepoint and updates the
 * icon label text. Safe to call on any lv_obj — returns silently if not
 * a ui_button or if the button has no icon.
 */
void ui_button_set_icon(lv_obj_t* btn, const char* icon_name);

/**
 * @brief Show or hide the internal label of a ui_button
 *
 * Toggles LV_OBJ_FLAG_HIDDEN on the button's label widget, leaving the
 * icon untouched. The label's text and translation tag are preserved, so
 * restoring visibility requires no re-bind. Safe to call on any lv_obj —
 * returns silently if not a ui_button or if the button has no label.
 */
void ui_button_set_label_hidden(lv_obj_t* btn, bool hidden);

/**
 * @brief Show or hide the internal icon of a ui_button
 *
 * The icon's counterpart of ui_button_set_label_hidden(): the label stays and
 * takes the row alone. Safe to call on any lv_obj; returns silently if not a
 * ui_button or if the button has no icon. XML spelling: icon_hidden_subject +
 * icon_hidden_if_eq.
 */
// NAMESPACE_OK: joins this header's global ui_button_* free-function API
void ui_button_set_icon_hidden(lv_obj_t* btn, bool hidden);

/**
 * @brief Restack a ui_button icon-over-label (or back to icon-beside-label)
 *
 * stacked=true applies the create-time icon_position="top" recipe: column flex,
 * icon first, small label with a space_xxs pad_top, and the button's height set
 * to 100% of its parent (a stacked button lives in a growable row).
 * stacked=false restores the row layout and fixed button_height. Safe to call
 * on any lv_obj; returns silently if not a ui_button or if the button has no
 * icon or label.
 */
// NAMESPACE_OK: joins this header's global ui_button_* free-function API
void ui_button_set_stacked(lv_obj_t* btn, bool stacked);

/**
 * @brief Get the internal icon glyph label of a ui_button
 *
 * Returns the lv_label that renders the button's MDI icon glyph, or nullptr if
 * the button has no icon (text-only) or is not a ui_button. Intended for tests
 * and for callers that need to inspect/animate the icon slot.
 */
lv_obj_t* ui_button_get_icon(lv_obj_t* btn);

/**
 * @brief Get the text label of a ui_button
 *
 * Returns nullptr if the button has no label (icon-only) or is not a ui_button.
 * For callers that measure the button's text, such as a menu sizing its card.
 */
// NAMESPACE_OK: joins this header's global ui_button_* free-function API
lv_obj_t* ui_button_get_label(lv_obj_t* btn);

/**
 * @brief Get the op-state spinner arc of a ui_button, if one exists
 *
 * A ui_button created with bind_op_state lazily creates an animated arc spinner
 * in its icon slot the first time it enters the busy state. Returns that arc, or
 * nullptr if the button has no op-state binding / has never gone busy / is not a
 * ui_button. Intended for tests.
 */
lv_obj_t* ui_button_get_op_spinner(lv_obj_t* btn);

/**
 * @brief True when this object's lv_obj user_data is ui_button's own UiButtonData
 *
 * ui_button allocates a UiButtonData and stores it in the object's user_data
 * slot; button_delete_cb frees it by reading that slot back and checking a magic
 * word. A teardown path that nulls user_data across a widget tree therefore has
 * to skip ui_buttons, or the allocation is stranded with nothing left to free
 * it. Use this to make that distinction.
 *
 * Membership in the live-button registry is checked first, so this is safe on an
 * arbitrary object whose user_data may be a foreign pointer or a small non-pointer
 * sentinel (see #1111).
 */
bool ui_button_owns_user_data(const lv_obj_t* obj);

/**
 * @brief The shared variant style a button of @p variant wears
 *
 * @p solid picks an accent variant's solid twin, which ignores the theme's
 * button_style (XML solid="true"). An unknown variant is primary. Shared by
 * every button widget that takes a variant= attribute.
 */
// NAMESPACE_OK: joins this header's global ui_button_* free-function API
lv_style_t* ui_button_variant_style(const char* variant, bool solid = false);

/**
 * @brief The label colour the theme's button_style gives @p btn's accent variant
 *
 * Tonal, tinted and outline letter an accent button in its own colour, already
 * readable on the fill. Empty for a solid look, a neutral or non-accent variant,
 * or a button whose fill something else changed: the caller then picks a
 * colour readable on the fill.
 */
// NAMESPACE_OK: joins this header's global ui_button_* free-function API
std::optional<lv_color_t> ui_button_themed_text_color(lv_obj_t* btn);
