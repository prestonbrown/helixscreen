// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file theme_manager.h
 * @brief Responsive design token system with breakpoints, spacing, and theme colors
 *
 * @pattern Singleton with breakpoint suffixes (_small/_medium/_large/_xlarge) and light/dark
 * variants
 * @threading Main thread only
 * @gotchas theme_manager_get_color() looks up tokens; theme_manager_parse_color() parses hex
 * literals only
 */

#pragma once

#include "ui_fonts.h"

#include "lvgl/lvgl.h"

#include <optional>

// Include theme_loader for ModePalette and ThemeData definitions
#include "theme_loader.h"

// Table-Driven Style System Types

/// Style roles - each represents a semantic style in the theme system.
/// Used to index into the style table for O(1) lookups.
enum class StyleRole {
    Card,
    Dialog,
    ObjBase,
    InputBg,
    Disabled,
    Pressed,
    CardPressed,
    Focused,
    FocusRing,     ///< key or D-pad focus (LV_STATE_FOCUS_KEY)
    FocusEdit,     ///< a value widget a key press put in edit mode (LV_STATE_EDITED)
    FocusKnob,     ///< key focus on a slider or arc, drawn around its knob
    FocusKnobEdit, ///< a slider or arc in key edit mode, drawn around its knob
    FocusTrack,    ///< a slider's or arc's track under key focus: no ring of its own
    TextPrimary,
    TextMuted,
    TextSubtle,
    IconText,
    IconPrimary,
    IconSecondary,
    IconTertiary,
    IconInfo,
    IconSuccess,
    IconWarning,
    IconDanger,
    Button,
    ButtonPrimary,
    ButtonSecondary,
    ButtonTertiary,
    ButtonDanger,
    ButtonGhost,
    ButtonTransparent,
    ButtonOutline,
    ButtonSuccess,
    ButtonWarning,
    /// The accent variants drawn solid whatever the theme's button_style: a
    /// dialog's confirming action (ui_button solid="true").
    ButtonPrimarySolid,
    ButtonSecondarySolid,
    ButtonTertiarySolid,
    ButtonDangerSolid,
    ButtonSuccessSolid,
    ButtonWarningSolid,
    ButtonDisabled,
    ButtonPressed,
    SeverityInfo,
    SeveritySuccess,
    SeverityWarning,
    SeverityDanger,
    Dropdown,
    Checkbox,
    Switch,
    Slider,
    Spinner,
    Arc,
    ProgressTrack,     ///< a progress_bar's track (LV_PART_MAIN), per the theme's progress_style
    ProgressIndicator, ///< a progress_bar's fill (LV_PART_INDICATOR)
    Paper,             ///< the screen_bg surface behind the cards, per the theme's background_style
    COUNT
};

/// Theme palette - holds all semantic colors for a theme mode.
/// Used by style configure functions to read colors without string lookups.
struct ThemePalette {
    lv_color_t screen_bg{};
    lv_color_t overlay_bg{};
    lv_color_t card_bg{};
    lv_color_t elevated_bg{};
    lv_color_t border{};
    lv_color_t text{};
    lv_color_t text_muted{};
    lv_color_t text_subtle{};
    lv_color_t primary{};
    lv_color_t secondary{};
    lv_color_t tertiary{};
    lv_color_t info{};
    lv_color_t success{};
    lv_color_t warning{};
    lv_color_t danger{};
    lv_color_t focus{};
    int border_radius = 8;
    int button_radius = 8;
    int border_width = 1;
    int border_opacity = 40;
    int shadow_width = 0;
    int shadow_opa = 0;
    int shadow_offset_y = 2;
    /// How the accent button variants are drawn (theme `button_style`).
    helix::ButtonStyle button_style = helix::ButtonStyle::Solid;
    /// How progress bars are drawn (theme `progress_style`).
    helix::ProgressStyle progress_style = helix::ProgressStyle::Sweep;
    /// What the screen shows behind the cards (theme `background_style`).
    helix::BackgroundStyle background_style = helix::BackgroundStyle::Plain;
    /// How a card's outline meets at its corners (theme `card_corners`).
    helix::CardCorners card_corners = helix::CardCorners::Plain;
    /// Glass appearance: the shared styles carry glass shadows and rims. Set by ThemeManager
    /// from set_glass(), never by a theme file.
    bool glass = false;
    /// Whether this palette is applied in dark mode. Set by ThemeManager; only glass reads it.
    bool dark = true;
};

namespace helix {
enum class PlatformTier;

/// Style configure function type - applies palette colors to a style.
using StyleConfigureFn = void (*)(lv_style_t* style, const ThemePalette& palette);

/// Pressed state: a scale-down where full_style_effects_allowed(tier). Elsewhere a
/// non-null `ring` palette adds a primary outline, which renders without
/// a layer; null adds nothing (buttons keep the LVGL theme's recolor).
void configure_pressed_for_tier(lv_style_t* style, PlatformTier tier,
                                const ThemePalette* ring = nullptr);

/// The card Pressed role: configure_pressed_for_tier with the primary ring.
void configure_card_pressed(lv_style_t* style, const ThemePalette& palette);

/// The FocusRing role: the ring a key or D-pad focus wears.
void configure_focus_ring(lv_style_t* style, const ThemePalette& palette);

/// The FocusEdit role: the ring a value widget wears in key edit mode.
void configure_focus_edit(lv_style_t* style, const ThemePalette& palette);

/// The FocusKnob role: the focus ring around a slider's or arc's knob.
void configure_focus_knob(lv_style_t* style, const ThemePalette& palette);

/// The FocusKnobEdit role: the edit-mode ring around a slider's or arc's knob.
void configure_focus_knob_edit(lv_style_t* style, const ThemePalette& palette);

/// The FocusTrack role: clears the track's outline, so the knob alone shows focus.
void configure_focus_track(lv_style_t* style, const ThemePalette& palette);

/**
 * @brief Breakpoint suffix for the nav_width token, e.g. "_small".
 *
 * Not the general breakpoint ladder: the nav bar is a full-height vertical strip
 * whose width tracks horizontal resolution, with two exceptions — vertical
 * resolution distinguishes micro from tiny (they share a width), and ultrawide
 * panels cap the strip so it does not eat the horizontal space the grid wants.
 *
 * Shared by startup registration and the resize refresh; they were separate
 * copies and the refresh one lacked the ultrawide branch.
 */
const char* nav_width_suffix(int32_t hor_res, int32_t ver_res);

/// The two overlay widths registered as XML consts (#1178).
struct OverlayWidths {
    int32_t transient;   ///< A layer you will return from — leaves the leading-edge gap.
    int32_t destination; ///< A place you park — occludes the backdrop entirely.
};

/**
 * @brief Compute overlay widths for a screen geometry.
 *
 * Both widths give up the horizontal extent the navigation bar occupies.
 * Landscape puts the bar on the leading edge as a full-height vertical strip,
 * so that is nav_width px. Portrait puts it along the bottom at width="100%"
 * (the nav_bar_portrait style in ui_xml/navigation_bar.xml), where it costs
 * an overlay nothing horizontally — reserving nav_width there strands a
 * column of dead backdrop beside every overlay, 54px of 320 on the
 * Waveshare 11.9".
 *
 * The transient class's "you will return from this" gap follows the same
 * rule: it is spent on whichever axis the nav bar occupies. In landscape
 * that is here (gap subtracted from the leading edge, alongside nav_width).
 * In portrait the nav bar is vertical, so the gap moves to
 * compute_overlay_heights() instead and both widths here are full-width.
 *
 * Pure so the formula can be tested without the XML const registry, which
 * ignores duplicate registrations and therefore cannot be re-registered at a
 * second resolution within one process.
 *
 * @param hor_res   Display width in px
 * @param ver_res   Display height in px
 * @param nav_width Registered nav_width const for this breakpoint
 * @param gap       Leading-edge gap for the transient class (space_lg).
 *                  Landscape only — see above.
 */
OverlayWidths compute_overlay_widths(int32_t hor_res, int32_t ver_res, int32_t nav_width,
                                     int32_t gap);

/**
 * @brief Overlay heights for a screen geometry.
 *
 * The vertical twin of OverlayWidths. In landscape the navigation bar is a
 * full-height vertical strip, so it consumes no vertical extent and both
 * classes span the whole display. In portrait it is a full-width bottom strip
 * (the nav_bar_portrait style in ui_xml/navigation_bar.xml), so both classes
 * must stop short of it.
 */
struct OverlayHeights {
    int32_t transient;   ///< A layer you will return from — leaves the gap above the nav bar.
    int32_t destination; ///< A place you park — flush to the nav bar.
};

/**
 * @brief Compute overlay heights for a screen geometry.
 *
 * Shares detect_layout_type() with compute_overlay_widths() so the two can
 * never disagree about which axis the navigation bar occupies.
 *
 * @param hor_res    Display horizontal resolution.
 * @param ver_res    Display vertical resolution.
 * @param nav_height Height of the portrait bottom nav strip (#button_height_lg).
 * @param gap        Leading-edge gap for transient overlays (#space_lg).
 */
OverlayHeights compute_overlay_heights(int32_t hor_res, int32_t ver_res, int32_t nav_height,
                                       int32_t gap);
} // namespace helix

/// Style entry - binds a role to its style and configure function.
struct StyleEntry {
    StyleRole role;
    lv_style_t style{};
    helix::StyleConfigureFn configure = nullptr;
};

#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

/// Unified theme manager - singleton managing all styles and colors.
/// Replaces theme_core.c + old theme_manager.cpp with table-driven approach.
class ThemeManager {
  public:
    /// Get singleton instance
    static ThemeManager& instance();

    /// Initialize the theme system. Must be called once at startup.
    void init();

    /// Shutdown and cleanup
    void shutdown();

    /// Get style for a role. Returns pointer to internal style (never null after init).
    lv_style_t* get_style(StyleRole role);

    /// Get current palette
    const ThemePalette& current_palette() const {
        return current_palette_;
    }

    /// Check if dark mode is currently active
    bool is_dark_mode() const {
        return dark_mode_;
    }

    /// Set dark mode on/off and update all styles
    void set_dark_mode(bool dark);

    /// Toggle between dark and light mode
    void toggle_dark_mode() {
        set_dark_mode(!dark_mode_);
    }

    /// Turn the glass appearance's style half on or off and re-apply the current palette.
    /// Survives set_dark_mode(), set_palettes() and previews.
    void set_glass(bool on);

    bool is_glass() const {
        return glass_;
    }

    /// Set both light and dark palettes (for theme loading)
    void set_palettes(const ThemePalette& light, const ThemePalette& dark);

    /// Get color from current palette by name
    /// Supports: "primary", "danger", "card_bg", "text", etc.
    lv_color_t get_color(std::string_view name) const;

    /// Preview a palette without permanently applying it
    void preview_palette(const ThemePalette& palette);

    /// Cancel preview and revert to current theme palette
    void cancel_preview();

    /// Check if currently previewing
    bool is_previewing() const {
        return previewing_;
    }

    /// Get light palette (always available, regardless of current mode)
    const ThemePalette& light_palette() const {
        return light_palette_;
    }

    /// Get dark palette (always available, regardless of current mode)
    const ThemePalette& dark_palette() const {
        return dark_palette_;
    }

    // Delete copy/move
    ThemeManager(const ThemeManager&) = delete;
    ThemeManager& operator=(const ThemeManager&) = delete;

  private:
    ThemeManager() = default;

    std::array<StyleEntry, static_cast<size_t>(StyleRole::COUNT)> styles_{};
    ThemePalette current_palette_{};
    ThemePalette light_palette_{};
    ThemePalette dark_palette_{};
    bool initialized_ = false;
    bool dark_mode_ = true;
    bool previewing_ = false;
    bool glass_ = false;

    void register_style_configs();
    void apply_palette(const ThemePalette& palette);
};

// Theme colors: Use theme_manager_get_color() to retrieve from globals.xml
// Available tokens: primary_color, text_primary, text_muted, success_color, etc.

// Nav width is defined in navigation_bar.xml as nav_width_tiny/small/medium/large
// and registered at runtime using horizontal breakpoint (see theme_manager.cpp)

// Responsive breakpoints — authoritative definition lives in ui_breakpoint.h
#include "ui_breakpoint.h"

// Screen size presets for CLI (-s flag) live with the tiers in core/breakpoint.h.

// Spacing tokens (read with theme_manager_get_spacing()):
//   space_xxs, space_xs, space_sm, space_md, space_lg, space_xl
//
// The values are NOT listed here on purpose. They live in ui_xml/globals.xml as
// <px name="space_*_<tier>"> and a copy in this header drifts silently, giving
// wrong values for whichever tiers it misses.
//
// Tiers come from breakpoint_for() in include/ui_breakpoint.h - micro, tiny,
// small, medium, large, xlarge, xxlarge - keyed on the SMALLER screen dimension,
// so portrait layouts pick the cramped axis. Spacing defines tiny..xxlarge only;
// micro (<=300, i.e. 480x272) falls back to tiny.

// Opacity constants (matching globals.xml values)
#define UI_DISABLED_OPA 128 // disabled_opa - 50% opacity for disabled/dimmed elements

// Semantic fonts: Use theme_manager_get_font() to retrieve responsive fonts from globals.xml
// Available tokens: font_heading, font_body, font_small

/**
 * @brief Initialize LVGL theme system
 *
 * Creates and applies LVGL theme with light or dark mode.
 * Must be called before creating any widgets.
 *
 * When called again with the same display (same pointer and resolution) and
 * the same mode while nothing deinitialized the theme in between, this is a
 * no-op: the registration pass re-reads and parses the whole ui_xml/ tree,
 * which is exactly the cost the test suite paid once per fixture instance for
 * a theme that never changed between them. The runtime dark-mode toggle goes
 * through theme_manager_apply_theme(), and responsive republishing through
 * theme_manager_refresh_*(), so a skipped repeat is always a true repeat.
 *
 * @param display LVGL display instance
 * @param use_dark_mode true for dark theme, false for light theme
 */
void theme_manager_init(lv_display_t* display, bool use_dark_mode);

namespace helix {
/**
 * @brief Bring up the subjects the theme publishes, without registering any token
 *
 * The theme change generation, ui_breakpoint, ui_breakpoint_v, ui_is_portrait and
 * ui_is_ultrawide, from @p display's geometry. theme_manager_init() publishes them
 * this way; code binds them at any time after startup, so a process that has not run
 * theme_manager_init() (a test case) calls this to have them live.
 *
 * @param display LVGL display the layout subjects are derived from
 */
void theme_manager_init_subjects(lv_display_t* display);
} // namespace helix

/**
 * @brief How many times theme_manager_init() performed a full rebuild
 *
 * The no-op path above does not count. Exists so tests can pin the guard
 * without timing anything.
 */
// NAMESPACE_OK: joins the global theme_manager_init/deinit family
int theme_manager_full_init_count();

/**
 * @brief Whether theme_manager_init(@p display, @p use_dark_mode) would take its
 * repeat guard: the theme is initialized for this display, at this size, in this
 * mode, with its subjects live and a theme applied, so the call would register nothing.
 */
// NAMESPACE_OK: joins the global theme_manager_init/deinit family
bool theme_manager_init_is_current(lv_display_t* display, bool use_dark_mode);

/**
 * @brief Deinitialize the theme subjects, after the XML engine is gone
 *
 * Deinits theme_changed_subject, the breakpoint/orientation subjects and the
 * swatch description subjects, removing every observer callback from them.
 *
 * **Ordering is a precondition, not a preference: this runs LAST**, after
 * lv_deinit() and after lv_xml_deinit() (Application::shutdown() gets that by
 * calling it after m_display.reset()). A `<subject_expr>` record keeps raw
 * observer pointers on its input subjects and detaches them when its component
 * scope is retired, which requires those subjects to still be alive. Deinitializing
 * them first frees the observers underneath the record, so the next scope
 * retire - a component re-registration is enough - removes a freed observer.
 *
 * The same precondition makes this unsafe to call while the app is running or
 * mid-test: there is no way to put the XML scopes back.
 */
void theme_manager_deinit();

/**
 * @brief Get breakpoint suffix for a given resolution
 *
 * Returns the suffix string used to select responsive variants from globals.xml.
 * Useful for testing and debugging responsive behavior.
 *
 * @param resolution Screen dimension in pixels, normally responsive_dimension(display)
 * @return one of "_micro", "_tiny", "_small", "_medium", "_large", "_xlarge",
 *         "_xxlarge". The band boundaries are the UI_BREAKPOINT_*_MAX defines in
 *         include/ui_breakpoint.h and are not repeated here. A 480x272 screen
 *         (min dimension 272) is "_micro", a tier of its own.
 */
const char* theme_manager_get_breakpoint_suffix(int32_t resolution);

/**
 * @brief Make the XML engine's lengths follow the UI scale.
 *
 * Two hooks. Every `<px>` const a component declares (globals.xml's included)
 * scales as the component registers: a component's consts shadow the scaled
 * copies the theme registers, so without it they stay at their authored size
 * while the fonts beside them grow. And every literal length an element or a
 * `<style>` writes (`width="240"`, `style_pad_all="12"`) scales as it is parsed;
 * which attributes are lengths is the engine's table (lv_xml_px_scale.h). The
 * scale is read at each registration and parse; call this once before
 * globals.xml registers.
 */
namespace helix {
void install_xml_px_scale();

/// An authored pixel length at the UI scale now in force
/// (DisplayMetrics::scaled_px() at DisplayMetrics::active_scale()): the
/// rounding every token and XML literal goes through, for a C++ layout
/// constant that has to grow with them.
int32_t ui_px(int32_t authored_px);

/// A theme's surface corner radius (cards, dialogs, inputs) for its
/// BorderRadiusSizes index, at @p display's tier and the UI scale; nullptr is
/// the default display.
int theme_border_radius_px(lv_display_t* display, int size_index);

/// The same for a button, whose largest size is the pill sentinel (9999),
/// which is not a length and is returned as is.
int theme_button_radius_px(lv_display_t* display, int size_index);
} // namespace helix

/**
 * @brief The screen dimension the responsive ladder is keyed on.
 *
 * Returns the smaller of the display's horizontal and vertical resolution: the
 * height on a landscape screen, the width on a portrait one. Portrait layouts
 * therefore pick the breakpoint of the axis that is actually cramped.
 *
 * @param display LVGL display instance, or nullptr for the default display
 * @return min(horizontal, vertical) resolution, or 600 as a safe fallback
 */
int32_t responsive_dimension(lv_display_t* display);

/**
 * @brief Return the vertical resolution of the display.
 *
 * The second responsive ladder. responsive_dimension() answers "how much room
 * does the cramped axis have", which is what fonts, horizontal padding and
 * column counts must fit into; this answers "how much room is there to stack
 * things", which is what row heights must fit into. On landscape and square
 * displays min(w,h) == h and the two agree exactly, so only portrait geometry
 * sees a difference (#1209).
 *
 * Feed it to the same breakpoint_for() / theme_manager_get_breakpoint_suffix()
 * the cramped axis uses — the ladder is shared, only the scalar differs.
 *
 * @param display LVGL display instance, or nullptr for the default display
 * @return vertical_resolution, or 600 as a safe fallback
 */
int32_t responsive_vertical_dimension(lv_display_t* display);

/**
 * @brief Does this responsive px token resolve from the vertical axis?
 *
 * The single classification list for #1209 — every registration site consults
 * this rather than keeping its own copy. Exact base names, not a naming
 * convention: `dialog_content_max` is a vertical maximum but does not end in
 * `_height`, and `button_height_lg` would need the convention to understand
 * modifier suffixes.
 *
 * @param base_name Token base name with no tier suffix (e.g. "button_height")
 * @return true for vertical tokens, false for horizontal and axis-neutral ones
 */
bool theme_manager_token_uses_vertical_axis(const char* base_name);

/**
 * @brief Resolve every responsive px token to its value for a given display
 *
 * The single source of truth for "what should each px token be at this size",
 * shared by startup registration (theme_manager_register_responsive_spacing)
 * and the resize path (theme_manager_refresh_layout_constants) so a token can
 * never get one tier at boot and another after a rotation.
 *
 * Applies the per-token axis policy: nav_width follows its own horizontal
 * ladder, the tokens theme_manager_token_uses_vertical_axis() names follow the
 * vertical resolution, and everything else follows the cramped axis. Tokens
 * without a complete _small/_medium/_large triplet are skipped.
 *
 * @param display LVGL display instance, or nullptr for the default display
 * @return Map of base_name → value (decimal string, as XML consts are stored)
 */
std::unordered_map<std::string, std::string> theme_manager_resolve_px_tokens(lv_display_t* display);

namespace helix {

/// The seven per-tier tables of one set of px constants, keyed by base name
/// (`space_md` for `space_md_small`).
struct PxTierTables {
    std::unordered_map<std::string, std::string> micro, tiny, small, medium, large, xlarge, xxlarge;
};

/**
 * @brief One constant's value for one tier suffix, with the ladder's fallbacks
 *
 * The optional tiers fall back inwards to the required triplet: _micro to _tiny
 * then _small, _tiny to _small, _xlarge to _large, _xxlarge to _xlarge then
 * _large. The caller guarantees @p base has the _small/_medium/_large triplet.
 */
const std::string& theme_manager_pick_px_tier(const PxTierTables& tables, const std::string& base,
                                              const char* suffix);

/**
 * @brief Resolve every complete triplet in @p tables for @p display, DPI-scaled
 *
 * @p app_tokens selects the app's per-token axis policy (nav_width's own ladder,
 * the vertical-axis tokens); without it every constant follows the cramped
 * axis, which is what plugin constants use. Constants missing the triplet are
 * left out.
 */
std::unordered_map<std::string, std::string>
theme_manager_resolve_px_tables(const PxTierTables& tables, lv_display_t* display, bool app_tokens);

/// Runs @p hook with the display at the end of every
/// theme_manager_refresh_layout_constants(). Returns an id for removal.
int theme_manager_add_layout_refresh_hook(std::function<void(lv_display_t*)> hook);
void theme_manager_remove_layout_refresh_hook(int id);

} // namespace helix

/**
 * @brief Register responsive spacing tokens (space_* system)
 *
 * Registers the unified spacing scale (space_xxs through space_xl) based on
 * current display resolution. This is the preferred system - use space_*
 * tokens instead of the deprecated padding_* and gap_* tokens.
 *
 * Called automatically by theme_manager_init().
 *
 * @param display LVGL display instance
 */
void theme_manager_register_responsive_spacing(lv_display_t* display);

/**
 * @brief Refresh layout constants after display rotation changes.
 *
 * Updates nav_width, overlay widths, spacing tokens, and breakpoint subject
 * to match the new (rotated) screen dimensions. Uses lv_xml_update_const()
 * to override previously-registered values.
 *
 * @param display LVGL display instance
 * @return true when a px token or a breakpoint moved: widgets built before the
 *         refresh still carry the old values. The overlay widths, which follow
 *         every pixel, do not count.
 */
bool theme_manager_refresh_layout_constants(lv_display_t* display);

/**
 * @brief The resolution the responsive state (px tokens, layout subjects, font
 * tier, switch presets, layout hooks) was last resolved for
 *
 * Set by theme_manager_register_responsive_spacing() and
 * theme_manager_refresh_layout_constants().
 *
 * No production code reads it; it costs 12 bytes. The test fixture does: a
 * case that resizes the display, refreshes and then restores only the pixels
 * leaves the tokens resolved for its size, and at the same tier nothing else
 * the fixture can read tells it so.
 *
 * @return false when nothing has resolved it yet; @p w and @p h are then untouched
 */
bool theme_manager_layout_resolution(int32_t* w, int32_t* h);

/**
 * @brief Re-point the theme's default text font at the display's breakpoint
 *
 * Labels without a font of their own inherit it. Called by
 * theme_manager_refresh_layout_constants() once the tier's fonts are registered.
 */
void theme_manager_refresh_base_font(lv_display_t* display); // NAMESPACE_OK: theme_manager C API

/**
 * @brief Republish ui_is_portrait and ui_is_ultrawide from the override-aware source.
 *
 * Both must follow LayoutManager::type() so a --layout override and the XML
 * that branches on them agree. LayoutManager isn't constructed until
 * late startup (Application's Phase 8b), so the startup seed (theme_manager_init) still uses
 * detect_layout_type(); once LayoutManager is up, call this to publish the
 * override-aware value. theme_manager_refresh_layout_constants() also calls it
 * internally, but that runs before LayoutManager::init() on the startup
 * rotation-probe path, so Application calls this again right after init().
 *
 * Falls back to detect_layout_type() when LayoutManager is not yet initialized
 * (early startup / unit tests). In that case @p display is used when non-null,
 * otherwise the default display — so a caller with a specific display (the
 * refresh path) does not accidentally read the wrong one.
 *
 * @param display LVGL display for the pre-LayoutManager fallback, or nullptr to
 *                use the default display. Ignored once LayoutManager is up.
 */
void theme_manager_refresh_orientation(lv_display_t* display = nullptr);

/**
 * @brief Register responsive font constants
 *
 * Selects font sizes based on screen size breakpoints.
 * Called automatically by theme_manager_init().
 *
 * @param display LVGL display instance
 */
void theme_manager_register_responsive_fonts(lv_display_t* display);

/**
 * @brief Whether a font token is a responsive base token
 *
 * True for tokens like font_body that theme_manager_register_responsive_fonts
 * re-points per breakpoint, false for size-suffixed variants (font_body_large)
 * and non-font names. A suffixed variant names one tier's face, which
 * AssetManager registers only at that tier and above, so below it the XML
 * engine silently substitutes the default font.
 */
// NAMESPACE_OK: joins this header's global theme_manager_* free-function API
bool theme_manager_font_token_is_base(const char* token);

/**
 * @brief Toggle between light and dark themes
 *
 * Switches theme mode, re-registers XML color constants, updates theme
 * styles in-place, and forces a widget tree refresh. All existing widgets
 * will update to the new color scheme without recreation.
 */
void theme_manager_toggle_dark_mode();

/**
 * @brief Force style refresh on widget tree
 *
 * Walks the widget tree starting from root and forces style recalculation
 * on each widget. This is called automatically by theme_manager_toggle_dark_mode()
 * but can be used independently for custom refresh scenarios.
 *
 * @param root Root widget to start refresh from (typically lv_screen_active())
 */
void theme_manager_refresh_widget_tree(lv_obj_t* root);

/**
 * @brief Check if dark mode is currently active
 *
 * @return true if dark mode enabled, false if light mode
 */
bool theme_manager_is_dark_mode();

/**
 * @brief Get currently active theme data
 * @return Reference to active theme (valid after theme_manager_init)
 */
const helix::ThemeData& theme_manager_get_active_theme();

/**
 * @brief Get mode support for currently loaded theme
 * @return ThemeModeSupport enum value (DUAL_MODE, DARK_ONLY, or LIGHT_ONLY)
 */
helix::ThemeModeSupport theme_manager_get_mode_support();

/**
 * @brief Check if current theme supports dark mode
 * @return true if dark palette is available
 */
bool theme_manager_supports_dark_mode();

/**
 * @brief Check if current theme supports light mode
 * @return true if light palette is available
 */
bool theme_manager_supports_light_mode();

/**
 * @brief Apply theme with specified dark mode setting
 *
 * Unified function for ALL live theme changes, and it ends any preview;
 * theme_manager_preview() runs the same apply marked as a preview.
 * Sets active theme + dark mode, rebuilds palettes, re-registers XML constants,
 * refreshes widget tree, and fires theme change notification.
 *
 * @param theme Theme data to apply
 * @param dark_mode Whether to use dark mode
 */
void theme_manager_apply_theme(const helix::ThemeData& theme, bool dark_mode);

namespace helix {

/**
 * @brief Whether the theme on screen is a preview the user has not applied
 *
 * theme_manager_preview() starts one; theme_manager_apply_theme() and
 * theme_end_preview() end it.
 */
bool theme_preview_active();

/**
 * @brief Keep the previewed theme as the applied one
 *
 * Ends the preview without re-applying, and fires the theme change
 * notification so listeners that ignore previews see the result. Does
 * nothing when no preview is on screen.
 */
void theme_end_preview();

/**
 * @brief A named face at the UI scale, for code that picks a face by size
 *
 * The face an XML font token holding @p face resolves to: the nearest larger
 * linked face when the UI scale is above 1, else @p face itself. Code that
 * would name a font symbol (`&mdi_icons_24`) asks here instead, so its glyphs
 * grow with the layout around them.
 *
 * @param face Registered face name (e.g. "mdi_icons_24", "noto_sans_14")
 * @param fallback Returned when @p face is not registered (before theme init)
 */
const lv_font_t* theme_scaled_face(const char* face, const lv_font_t* fallback = nullptr);

/// The active theme's own @p which color in the given mode as #RRGGBB, or empty where it
/// leaves the stock one. A theme with one palette answers from that one in both modes.
const std::string& theme_temp_color(TempColor which, bool dark_mode);

/// The compiled face behind @p font: for the fonts font_small and font_xs name, which
/// wrap one so the theme's `small_text` can change under built widgets, the UI typeface
/// they stand for; any other font unchanged.
const lv_font_t* theme_compiled_face(const lv_font_t* font);

} // namespace helix

/**
 * @brief Get the theme change notification subject
 *
 * Returns an LVGL int subject that fires whenever the theme changes.
 * The value is a monotonically increasing generation counter.
 * Subscribe to this to react to ANY theme change (toggle, theme switch, etc.)
 *
 * @return Pointer to the theme change subject (valid after theme_manager_init)
 */
lv_subject_t* theme_manager_get_changed_subject();

/**
 * @brief Get the breakpoint index subject for reactive responsive visibility
 *
 * Returns an LVGL int subject holding the current breakpoint index:
 *   0=MICRO, 1=TINY, 2=SMALL, 3=MEDIUM, 4=LARGE, 5=XLARGE, 6=XXLARGE
 *
 * These are the UiBreakpoint enum values (ui_breakpoint.h) — XML ref_values are
 * written against them, so they must not be renumbered.
 *
 * Use with bind_flag_if_eq in XML to reactively show/hide elements based on
 * screen size. Example, hiding an element on the smallest tier only:
 *   <bind_flag_if_eq subject="ui_breakpoint" flag="hidden" ref_value="0"/>
 *
 * @return Pointer to the breakpoint subject (valid after theme_manager_init)
 */
lv_subject_t* theme_manager_get_breakpoint_subject();

/**
 * @brief Notify observers that theme has changed
 *
 * Increments the generation counter and fires the theme_changed subject.
 * Called automatically by theme_manager_apply_theme().
 */
void theme_manager_notify_change();

/**
 * @brief Show a theme the user is trying out, in the current mode
 *
 * Applies it as theme_manager_apply_theme() does but marks it a preview
 * (helix::theme_preview_active()) until it is applied or ended.
 *
 * @param theme Theme data to preview
 */
void theme_manager_preview(const helix::ThemeData& theme);

/**
 * @brief Show a theme the user is trying out, in the given mode
 *
 * @param theme Theme data to preview
 * @param is_dark Whether to preview in dark mode
 */
void theme_manager_preview(const helix::ThemeData& theme, bool is_dark);

/**
 * @brief Parse hex color string to lv_color_t
 *
 * Supports both "#RRGGBB" and "RRGGBB" formats.
 *
 * @param hex_str Hex color string (e.g., "#FF0000" or "FF0000")
 * @return LVGL color object
 */
lv_color_t theme_manager_parse_hex_color(const char* hex_str);

/**
 * @brief Compute perceived brightness of a color
 *
 * Uses standard luminance formula: 0.299*R + 0.587*G + 0.114*B
 *
 * @param color LVGL color to analyze
 * @return Brightness value 0-255
 */
int theme_compute_brightness(lv_color_t color);

/**
 * @brief Return the brighter of two colors
 *
 * Compares perceived brightness using theme_compute_brightness().
 * Used for computing switch/slider knob colors.
 *
 * @param a First color
 * @param b Second color
 * @return Whichever color has higher perceived brightness
 */
lv_color_t theme_compute_brighter_color(lv_color_t a, lv_color_t b);

/**
 * @brief Compute saturation of a color (0-255)
 *
 * Uses HSV saturation formula. Returns 0 for grayscale, higher for vivid colors.
 */
int theme_compute_saturation(lv_color_t c);

/**
 * @brief Return the more saturated of two colors
 *
 * Useful for accent colors where you want the more vivid/colorful option.
 */
lv_color_t theme_compute_more_saturated(lv_color_t a, lv_color_t b);

/// Color of switch and slider handles in the current theme and mode (helix::handle_color).
lv_color_t theme_get_knob_color();

/**
 * @brief Get the computed accent color for icons
 *
 * Returns the more saturated of primary vs secondary colors from the current theme.
 * Used for icon accent variant styling to ensure consistent appearance.
 *
 * @return Accent color (more saturated of primary/secondary)
 */
lv_color_t theme_get_accent_color();

/**
 * @brief Get contrasting text color for a given background
 *
 * Returns appropriate text color to ensure readability on the given background.
 * Uses the opposite palette's text color:
 * - Dark background (brightness < 128) -> dark_palette_.text (light colored)
 * - Light background (brightness >= 128) -> light_palette_.text (dark colored)
 *
 * This is theme-aware, unlike the deprecated theme_core_get_contrast_text_color().
 *
 * @param bg_color Background color to contrast against
 * @return Text color from the appropriate palette
 */
lv_color_t theme_manager_get_contrast_color(lv_color_t bg_color);

/**
 * @brief Get a foreground guaranteed readable on a saturated fill
 *
 * Returns pure black or pure white, whichever has the higher WCAG contrast
 * ratio against @p fill. Use this when pure maximum contrast matters more
 * than keeping the theme's tint — non-text chrome such as divider lines, or
 * the fallback when a tinted colour cannot reach the contrast bar.
 *
 * Deliberately NOT theme_manager_get_contrast_color(). That one answers a
 * different question: it hands back the palette's own text color for the
 * lightness of the background, which keeps a surface visually consistent with
 * the theme. Palette text colors are muted on purpose, so against a saturated
 * mid-tone accent they land far below readable — over the shipped theme set,
 * that choice bottoms out near 1.7:1 on a primary fill, while black-or-white
 * never drops below 4.66:1.
 *
 * @param fill Background fill the content sits on
 * @return Black or white, whichever reads better on @p fill
 */
lv_color_t theme_manager_get_readable_on(lv_color_t fill);

namespace helix {
/// WCAG contrast ratio between two colors (1.0 = identical, 21 = black on white).
double contrast_ratio(lv_color_t a, lv_color_t b);

/// Contrast a field outline must reach on every surface a field can sit on:
/// WCAG 1.4.11 non-text contrast for a component boundary.
inline constexpr double kFieldOutlineContrastThreshold = 3.0;

/// Contrast a chart's data curve must reach on its plot: WCAG 1.4.11 non-text
/// contrast for a graphical object.
inline constexpr double kChartCurveContrastThreshold = 3.0;

/// Outline colour for unfilled input fields. Starts from the palette's
/// text_subtle and shifts it the least amount needed to clear 3:1 against the
/// screen, overlay, card and elevated (dialog) surfaces, since a field has no
/// fill of its own and shows whichever one is behind it.
lv_color_t field_outline_color(lv_color_t text_subtle, lv_color_t screen_bg, lv_color_t overlay_bg,
                               lv_color_t card_bg, lv_color_t elevated_bg);

/// Color of switch and slider handles: the palette color the active theme's `handle_color`
/// names, primary when it names none.
lv_color_t handle_color(lv_color_t primary, lv_color_t secondary, lv_color_t tertiary,
                        lv_color_t text);

/// A slider's track: the elevated surface leaning toward the border color, so it reads on
/// a card and in a dialog, yet never as bright as the filled part under a vivid border.
lv_color_t slider_track_color(lv_color_t border, lv_color_t elevated_bg);

/// Contrast an accent-coloured label must reach on a button fill (WCAG AA body text).
inline constexpr double kAccentTextContrastThreshold = 4.5;

/// @p accent as button text on @p fill: unchanged when it already reaches
/// kAccentTextContrastThreshold, else blended the least amount toward white
/// (@p dark) or black (light mode) that does, else whichever pure pole reads best.
lv_color_t readable_accent_text(lv_color_t accent, lv_color_t fill, bool dark);

/// What a theme's button_style draws for one button variant. A shared variant
/// style applies it; ui_button reads the text colour back for its labels.
struct ButtonLook {
    lv_color_t fill{};
    lv_opa_t fill_opa = LV_OPA_COVER;
    /// The label and icon colour; unset, ui_button picks one readable on the fill.
    std::optional<lv_color_t> text;
    /// A border the look draws; unset, the button keeps the theme's border.
    std::optional<lv_color_t> border;
    int border_width = 0;
};

/// The look of a button variant under @p palette's button_style. @p accent is the
/// variant's colour (danger, primary, ...); a @p neutral variant (secondary) is
/// drawn without it in every style but solid.
ButtonLook button_look(const ThemePalette& palette, lv_color_t accent, bool neutral);

/// A shared variant style: button_look() for @p accent, written into @p style.
void apply_button_look(lv_style_t* style, const ThemePalette& palette, lv_color_t accent,
                       bool neutral = false);

/// The solid twin of an accent variant's style (ui_button solid="true"): filled
/// with the palette's @p Accent colour whatever the theme's button_style.
template <lv_color_t ThemePalette::*Accent>
void configure_button_solid(lv_style_t* style, const ThemePalette& palette) {
    ThemePalette solid = palette;
    solid.button_style = ButtonStyle::Solid;
    apply_button_look(style, solid, palette.*Accent);
}

/// What moves on a progress_bar with sheen="true" while it is part-way done.
enum class ProgressMotion {
    Still, ///< nothing moves
    Sheen, ///< a soft light band glides along the fill
    Pulse, ///< the leading-edge cap breathes
};

/// What a theme's progress_style draws for a progress_bar. The ProgressTrack and
/// ProgressIndicator styles carry what a style can hold; the progress bar draws
/// the rest (the fill's run from start to leading edge, the sheen, the cap).
struct ProgressLook {
    /// Spacing token for the bar's height.
    const char* height_token = "progress_bar_height";
    lv_color_t track{};
    lv_opa_t track_opa = LV_OPA_COVER;
    /// An inner shadow: this colour at the top of the track, fading out by its middle.
    std::optional<lv_color_t> track_shade;
    lv_opa_t track_shade_opa = LV_OPA_TRANSP;
    /// The fill's colour at the start of the bar and at its leading edge, over
    /// the filled length.
    lv_color_t fill_start{};
    lv_color_t fill_end{};
    /// A fill lit from above: its colour along the top and bottom edges, with
    /// fill_end across the middle.
    struct Lit {
        lv_color_t top;
        lv_color_t bottom;
    };
    std::optional<Lit> fill_lit;
    /// The fill's glow, in px; 0 draws none.
    int glow_width = 0;
    /// A bright round cap on the fill's leading edge, in this colour.
    std::optional<lv_color_t> cap;
    ProgressMotion motion = ProgressMotion::Still;
};

/// The look of a progress bar under @p palette's progress_style.
ProgressLook progress_look(const ThemePalette& palette);

/// The ProgressTrack and ProgressIndicator roles: progress_look() written into @p style.
void configure_progress_track(lv_style_t* style, const ThemePalette& palette);
void configure_progress_indicator(lv_style_t* style, const ThemePalette& palette);

/// The Paper role (theme_paper.h): the tile as a repeated background image, or nothing for
/// a plain theme.
void configure_paper(lv_style_t* style, const ThemePalette& palette);
} // namespace helix

/// Contrast a text colour must reach on its fill: 4:1, between WCAG AA
/// large-text (3:1) and AA body text (4.5:1). Around fill luminance 0.18 no
/// colour at all reaches 4.5, and light text is capped below 4.5 on every fill
/// above 0.183, so a 4.5 bar would leave a light palette no way to keep its
/// tint on its accents.
// NAMESPACE_OK: joins this header's global theme_manager_* free-function API
inline constexpr double kThemeTextContrastThreshold = 4.0;

/**
 * @brief Shift a palette text colour just enough to read on a fill
 *
 * Keeps the theme's own text colour wherever it already clears a 4:1 WCAG
 * contrast ratio against @p fill (returned byte-for-byte). Otherwise blends
 * @p text toward the pole on its own side of the fill — light text toward
 * white, dark text toward black — by the smallest amount that reaches 4:1,
 * so the theme's tint survives instead of snapping to pure black or white.
 * When no colour on the text's own side can reach 4:1, falls back to
 * theme_manager_get_readable_on().
 *
 * Use this for text and text-coloured glyphs on an accent fill where the
 * palette's text colour is the intended starting point.
 *
 * @param text Palette text colour intended for this context
 * @param fill Background fill the text sits on
 * @return @p text unchanged, or the nearest tint toward its pole that clears 4:1
 */
// NAMESPACE_OK: joins this header's global theme_manager_* free-function API
lv_color_t theme_manager_get_contrast_adjusted_text(lv_color_t text, lv_color_t fill);

/**
 * @brief Contrast helper for a fill drawn below full opacity
 *
 * A translucent fill lands on screen as a mix of its own colour and whatever
 * is behind it, so contrast must be judged against that composite, not the
 * raw fill colour. Composites @p fill over @p backing at @p fill_opa and
 * hands the result to the opaque-fill overload.
 *
 * Use this wherever an object's bg_opa sits below LV_OPA_COVER (chrome
 * pills, scrims, badges). Contrast computed against the raw fill of a
 * translucent object answers a colour that never reaches the screen.
 *
 * @param text Palette text colour intended for this context
 * @param fill Fill colour as set on the object
 * @param backing Colour the fill is drawn over
 * @param fill_opa Opacity the fill is drawn at
 * @param min_ratio WCAG ratio the result must reach on the composited fill
 * @return Colour readable on the fill as it actually renders
 */
// NAMESPACE_OK: joins this header's global theme_manager_* free-function API
lv_color_t theme_manager_get_contrast_adjusted_text(lv_color_t text, lv_color_t fill,
                                                    lv_color_t backing, lv_opa_t fill_opa,
                                                    double min_ratio = kThemeTextContrastThreshold);

/**
 * @brief Apply palette colors to a single widget based on its type
 *
 * Styles the widget appropriately for its class type using colors from the
 * provided ModePalette. This enables preview panels to show colors from a
 * different palette than the app's current active theme.
 *
 * Widget types handled:
 * - Labels: text color
 * - Buttons: background color (accent), text contrast
 * - Switches: track (border), indicator (secondary), knob (brighter of primary/tertiary)
 * - Sliders: track (border), indicator (secondary), knob (brighter of primary/tertiary)
 * - Dropdowns: background (elevated_bg), border, text
 * - Textareas: background (elevated_bg), text
 *
 * @param obj Widget to style
 * @param palette Colors to apply
 */
void theme_apply_palette_to_widget(lv_obj_t* obj, const helix::ModePalette& palette);

/**
 * @brief Apply palette colors to all widgets in a tree
 *
 * Recursively walks the widget tree and applies palette colors to each
 * widget based on its type. Handles backgrounds, text, and input widgets.
 *
 * @param root Root widget of the tree to style
 * @param palette Colors to apply
 */
void theme_apply_palette_to_tree(lv_obj_t* root, const helix::ModePalette& palette);

/**
 * @brief Apply palette to any open dropdown lists on the screen
 *
 * Dropdown lists are created as screen-level popups, not children of their
 * dropdown widget. This function finds and styles any open dropdown lists.
 *
 * @param palette Color palette to apply
 */
void theme_apply_palette_to_screen_dropdowns(const helix::ModePalette& palette);

/**
 * @brief Apply current theme palette to a widget tree
 *
 * Convenience wrapper that applies the currently active theme palette
 * to a widget tree. Use this when showing new UI elements (like modals)
 * that need context-aware styling.
 *
 * @param root Root object to apply palette to (recurses into children)
 */
void theme_apply_current_palette_to_tree(lv_obj_t* root);

/**
 * @brief Get themed color by base name
 *
 * Retrieves color from globals.xml with automatic _light/_dark
 * variant selection based on current theme mode.
 *
 * Example: base_name="card_bg" → "card_bg_light" or "card_bg_dark"
 *
 * @param base_name Base color name (without _light/_dark suffix)
 * @return Themed color for current mode
 */
lv_color_t theme_manager_get_color(const char* base_name);

/**
 * @brief Whether a color token resolves
 *
 * True when theme_manager_get_color would find the token: both _light and _dark
 * variants, or a plain constant. Plugin canvas code uses this to reject an
 * unknown token before committing a display list.
 *
 * @param base_name Color constant base name (e.g., "screen_bg", "warning")
 * @return True when the token exists in the loaded theme
 */
// NAMESPACE_OK: joins this header's global theme_manager_* free-function API
bool theme_manager_has_color(const char* base_name);

/**
 * @brief Look up the Nth color from the rotating `object_color_1..8` palette.
 *
 * Cycles every 8 (`(index % 8) + 1`). Used by exclude-object visuals so the
 * map view's rect colors, the side list's badge colors, and the 3D selection
 * brackets stay consistent for the same object index.
 */
lv_color_t theme_manager_get_object_palette_color(int index);

/**
 * @brief Apply themed background color to widget
 *
 * Sets widget background color using theme-aware color lookup.
 * Automatically selects _light or _dark variant.
 *
 * @param obj Widget to style
 * @param base_name Base color name (without _light/_dark suffix)
 * @param part Widget part to style (default: LV_PART_MAIN)
 */
void theme_manager_apply_bg_color(lv_obj_t* obj, const char* base_name,
                                  lv_part_t part = LV_PART_MAIN);

/**
 * @brief Get font height in pixels
 *
 * Returns the line height of the font, useful for layout calculations.
 *
 * @param font LVGL font pointer
 * @return Font height in pixels
 */
int32_t theme_manager_get_font_height(const lv_font_t* font);

namespace helix::ui {

/**
 * @brief Whether a font is one of the compiled MDI icon faces
 *
 * Icons carry their colour through the variant styles, so the theme walk and
 * the button contrast pass both use this to leave them alone; a face it does
 * not recognise falls through into code that writes inline colours over the
 * variant and over HeatingIconAnimator's tint.
 *
 * Which faces exist is a build-time question — HELIX_MAX_FONT_TIER says how
 * far up the ladder this build linked, and the faces above 64px are absent
 * below tier 5.
 *
 * @param font Font pointer to test; nullptr is not an icon font
 * @return true if the font is an MDI icon face linked into this build
 */
bool is_icon_font(const lv_font_t* font);

} // namespace helix::ui

/**
 * @brief Apply an overlay's navigation geometry at push time.
 *
 * Sets width always. In portrait also sets height and top alignment, because
 * navigation_bar.xml's portrait style makes it a bottom strip that a full-height
 * overlay would cover. Landscape leaves height and alignment to the XML.
 *
 * The sole writer of overlay geometry — see OverlayClass for why the class is
 * resolved at push time rather than baked into XML.
 */
void ui_set_overlay_geometry(lv_obj_t* obj, bool is_destination);

namespace helix {
/**
 * @brief The content width cap for @p obj's screen (content_max_width const)
 *
 * Falls back to content_max_width() of the screen height when the theme
 * has not registered the const yet. See include/content_width_cap.h.
 */
int32_t live_content_max_width(lv_obj_t* obj);

/**
 * @brief The style that marks a view's chrome for the content cap
 *
 * Chrome is a header or footer that spans the whole view while the content
 * between them is capped. A component declares the role in XML with
 * <style name="styles.cap_chrome"/>; header_bar and the setup wizard's header and
 * footer do. Null before ui_xml/styles.xml is registered.
 */
const lv_style_t* cap_chrome_style();

/// The right padding @p root was built with: what apply_content_cap() adds to.
int32_t content_cap_base_pad(lv_obj_t* root);

/**
 * @brief Cap a view's content at content_max_width, kept at its leading edge
 *
 * The one place the cap is written, for overlays, the main panel container
 * and the wizard alike. @p root keeps its full width, so an overlay still
 * occludes the backdrop, and whatever overshoots the cap becomes extra right
 * padding on top of @p base_pad_right (content_cap_base_pad() of the freshly
 * built root, remembered by the caller so a resize can shrink or remove the
 * overflow). Direct children carrying cap_chrome_style() keep the full width.
 * With @p capped false the root and its chrome return to their built geometry.
 */
void apply_content_cap(lv_obj_t* root, int32_t base_pad_right, bool capped);
} // namespace helix

/**
 * @brief Get spacing value from unified space_* system
 *
 * Reads the registered space_* constant value from LVGL's XML constant registry.
 * The value returned is responsive - it depends on what breakpoint was used
 * during theme initialization (small/medium/large).
 *
 * This function is the C++ interface to the unified spacing system. All spacing
 * in C++ code should use this function to stay consistent with XML layouts.
 *
 * Available tokens: space_xxs, space_xs, space_sm, space_md, space_lg, space_xl
 *
 * Values live in ui_xml/globals.xml, not here - see the spacing-token comment
 * near the breakpoint defines above for why they are deliberately not restated.
 *
 * @param token Spacing token name (e.g., "space_lg", "space_md", "space_xs")
 * @return Spacing value in pixels, or 0 if token not found
 */
int32_t theme_manager_get_spacing(const char* token);

/**
 * @brief Get responsive font by token name
 *
 * Retrieves font pointer from globals.xml based on current display breakpoint.
 * The font returned is responsive - it depends on the breakpoint used during
 * theme initialization (small/medium/large).
 *
 * Available tokens:
 *   font_heading: 20/26/28px (small/medium/large breakpoints)
 *   font_body:    14/18/20px
 *   font_small:   12/16/18px
 *
 * @param token Font token name (e.g., "font_small", "font_body", "font_heading")
 * @return Font pointer, or nullptr if token not found
 */
const lv_font_t* theme_manager_get_font(const char* token);

/**
 * @brief Convert semantic size name to font token
 *
 * Maps semantic size names (xs, sm, md, lg) to font tokens (font_xs, font_small, etc.)
 * This provides a consistent size vocabulary across widgets.
 *
 * Mapping:
 *   "xs" → "font_xs"
 *   "sm" → "font_small"
 *   "md" → "font_body"
 *   "lg" → "font_heading"
 *
 * @param size Size name (xs, sm, md, lg), or NULL for default
 * @param default_size Default size to use if size is NULL (defaults to "sm")
 * @return Font token string (e.g., "font_small"). Never returns NULL.
 */
const char* theme_manager_size_to_font_token(const char* size, const char* default_size = "sm");

// Multi-File Responsive Constants API
// These functions extend the responsive constant system to work with ALL XML
// files, not just globals.xml. Component-local constants are aggregated with
// last-wins precedence (alphabetical order, so component files can override
// globals.xml values).

#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief Parse an XML file and extract constants with a specific suffix
 *
 * Extracts name→value pairs for elements of the given type that end with
 * the specified suffix. The base name (suffix stripped) is used as the key.
 *
 * Example: For suffix="_small", element <px name="button_height_small" value="32"/>
 * produces entry {"button_height", "32"} in the results map.
 *
 * @param filepath Path to the XML file to parse
 * @param element_type Element type to match ("px", "color", "string")
 * @param suffix Suffix to match ("_small", "_medium", "_large", "_light", "_dark")
 * @param token_values Output map: base_name → value (last-wins if duplicate)
 */
void theme_manager_parse_xml_file_for_suffix(
    const char* filepath, const char* element_type, const char* suffix,
    std::unordered_map<std::string, std::string>& token_values);

/**
 * @brief Find all XML files in a directory
 *
 * Returns a sorted list of *.xml file paths in the given directory.
 * Files are sorted alphabetically to ensure deterministic processing order
 * (important for last-wins precedence).
 *
 * Recurses into subdirectories only when @p recursive is set. Token discovery
 * never does: it is last-wins across files, so a variant directory's token
 * would shadow the base one globally.
 *
 * @param directory Directory path to search
 * @param recursive Also collect *.xml from every subdirectory
 * @return Sorted vector of full file paths, empty if directory doesn't exist
 */
std::vector<std::string> theme_manager_find_xml_files(const char* directory,
                                                      bool recursive = false);

/**
 * @brief How many times token discovery has parsed an XML file's contents
 *
 * Discovery reuses a file's parse while its stat is unchanged, so a pass over
 * an unchanged directory adds nothing. Exists so tests can pin that reuse
 * without timing anything.
 */
int theme_manager_token_file_parse_count();

/**
 * @brief Parse all XML files in a directory for constants with a specific suffix
 *
 * Aggregates constants from all XML files in the directory. Files are processed
 * in alphabetical order, so later files (by name) override earlier ones.
 * This allows component files to override globals.xml values.
 *
 * @param directory Directory containing XML files
 * @param element_type Element type to match ("px", "color", "string")
 * @param suffix Suffix to match ("_small", "_medium", "_large", "_light", "_dark")
 * @return Map of base_name → value for all matching constants
 */
std::unordered_map<std::string, std::string>
theme_manager_parse_all_xml_for_suffix(const char* directory, const char* element_type,
                                       const char* suffix);

/**
 * @brief Parse all XML files in a directory for ALL elements of a given type
 *
 * Aggregates constants from all XML files in the directory. Files are processed
 * in alphabetical order, so later files (by name) override earlier ones.
 * Unlike theme_manager_parse_all_xml_for_suffix(), this returns ALL elements regardless
 * of suffix, with the full name as the key.
 *
 * @param directory Directory containing XML files
 * @param element_type Element type to match ("px", "color", "string")
 * @return Map of name → value for all matching constants
 */
std::unordered_map<std::string, std::string>
theme_manager_parse_all_xml_for_element(const char* directory, const char* element_type);

/**
 * @brief Validate that responsive/themed constant sets are complete
 *
 * Checks for incomplete sets:
 * - Responsive px: If ANY of foo_small, foo_medium, foo_large exist but NOT ALL -> warn
 * - Themed colors: If ONLY bar_light OR ONLY bar_dark exists -> warn
 *
 * Undefined `#name` references are `make lint-xml`'s check (unknown-const-ref),
 * which also knows the theme tokens and the constants registered from C++.
 *
 * This function is useful for:
 * - Unit tests to catch incomplete constant sets
 * - Pre-commit hooks to validate XML files before committing
 *
 * @param directory Directory containing XML files to validate
 * @return Vector of warning messages (empty if all valid)
 */
std::vector<std::string> theme_manager_validate_constant_sets(const char* directory);
