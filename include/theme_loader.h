// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file theme_loader.h
 * @brief Data structures for JSON-based dynamic theming system
 *
 * @pattern POD structs with accessor methods; used by ThemeLoader
 * @threading Main thread only
 */

#pragma once

#include "json_fwd.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/// Default theme filename (without .json extension)
constexpr const char* kDefaultTheme = "helixscreen";

/**
 * @brief Mode support for themes
 */
enum class ThemeModeSupport {
    DUAL_MODE, // Theme has both dark and light palettes
    DARK_ONLY, // Theme only has dark palette
    LIGHT_ONLY // Theme only has light palette
};

/**
 * @brief 16-color mode-specific palette with semantic names
 *
 * New format using semantic color names that map directly to UI purpose.
 */
/// A temperature color a palette may set. The first three are also the temperature
/// graph's palette slots, so their order is fixed.
enum class TempColor : size_t {
    Nozzle,  // "temp_nozzle"
    Bed,     // "temp_bed"
    Chamber, // "temp_chamber"
    Cool,    // "temp_cool": the Cool Down and heater-off buttons
};

struct ModePalette {
    std::string screen_bg;   // 0: Main app background
    std::string overlay_bg;  // 1: Sidebar/panel background
    std::string card_bg;     // 2: Card surfaces
    std::string elevated_bg; // 3: Elevated/alternate surfaces
    std::string border;      // 4: Borders and dividers
    std::string text;        // 5: Primary text
    std::string text_muted;  // 6: Secondary text
    std::string text_subtle; // 7: Hint/tertiary text
    std::string primary;     // 8: Primary accent
    std::string secondary;   // 9: Secondary accent
    std::string tertiary;    // 10: Tertiary accent
    std::string info;        // 11: Info states
    std::string success;     // 12: Success states
    std::string warning;     // 13: Warning states
    std::string danger;      // 14: Error/danger states
    std::string focus;       // 15: Focus ring color

    /// Temperature colors, by TempColor. Optional: an empty one is the stock color
    /// (temp_series_<n> and temp_gradient_cold in globals.xml).
    std::array<std::string, 4> temps;

    /// The JSON keys of `temps`, in its order.
    static const std::array<const char*, 4>& temp_color_names();

    /** @brief Access color by index (0-15) */
    const std::string& at(size_t index) const;
    std::string& at(size_t index);

    /** @brief Get array of all color names for iteration */
    static const std::array<const char*, 16>& color_names();

    /** @brief Check if all colors are valid (non-empty, start with #) */
    bool is_valid() const;
};

/// How the home grid backs its widgets: one card behind each run of touching
/// widgets, or a card of its own for every widget. JSON key `card_style`.
enum class CardStyle {
    Fused,    // "fused"
    Separate, // "separate"
};

/// How accent buttons (primary, danger, success, ...) are drawn. JSON key `button_style`.
enum class ButtonStyle {
    Solid,   // "solid": the accent fills the button
    Tonal,   // "tonal": an elevated fill with accent-coloured text
    Tinted,  // "tinted": a wash of the accent over the card with accent text
    Outline, // "outline": no fill, an accent border and accent text
};

/// The `button_style` keyword for @p style, and the style a keyword names; an
/// unknown or missing keyword is Solid.
const char* button_style_keyword(ButtonStyle style);
ButtonStyle button_style_from_keyword(const std::string& keyword);

/// How progress bars are drawn. JSON key `progress_style`.
enum class ProgressStyle {
    Sweep, // "sweep": one hue, deepening from a muted start to the accent at the leading edge
    Flat,  // "flat": a solid accent fill
    Glow,  // "glow": a thin bar with a glowing fill and a bright cap at the leading edge
    Glass, // "glass": a translucent track and a fill lit from above
};

/// The `progress_style` keyword for @p style, and the style a keyword names; an
/// unknown or missing keyword is Sweep.
const char* progress_style_keyword(ProgressStyle style);
ProgressStyle progress_style_from_keyword(const std::string& keyword);

/// What the screen shows behind the cards. JSON key `background_style`.
enum class BackgroundStyle {
    Plain, // "plain": the flat screen_bg color
    Paper, // "paper": screen_bg with an uneven wash and paper fiber (theme_paper.h)
};

/// How a card's outline meets at its corners. JSON key `card_corners`.
enum class CardCorners {
    Plain,   // "plain": the border alone
    Crossed, // "crossed": the lines run past each other, as on a drafted drawing
};

/// The typeface of small text (font_small and font_xs). JSON key `small_text`.
enum class SmallTextFace {
    Standard,  // "standard": the UI typeface
    Technical, // "technical": a monospaced face, on screens with room for it
};

/// The keyword for each value, and the value a keyword names; an unknown or
/// missing keyword is the first value of the enum.
const char* background_style_keyword(BackgroundStyle style);
BackgroundStyle background_style_from_keyword(const std::string& keyword);
const char* card_corners_keyword(CardCorners corners);
CardCorners card_corners_from_keyword(const std::string& keyword);
const char* small_text_keyword(SmallTextFace face);
SmallTextFace small_text_from_keyword(const std::string& keyword);

/// Highest `widget_spacing` step. Step 0 is the standard home grid gap; each step
/// above it widens the gap between widgets by one `space_xs`.
inline constexpr int kMaxWidgetSpacing = 2;

/**
 * @brief Non-color theme properties
 */
struct ThemeProperties {
    int border_radius_size = 3;           // Size index (0-7) into BorderRadiusSizes table
    int border_width = 1;                 // Default border width
    int border_opacity = 40;              // Border opacity (0-255)
    int shadow_intensity = 0;             // Shadow blur radius in px (0 = disabled)
    int shadow_opa = 0;                   // Shadow opacity (0-255, default 0 = no shadow)
    int shadow_offset_y = 2;              // Shadow vertical offset in px
    std::string handle_style = "round";   // Slider/arc knob shape: "round" or "bar"
    std::string handle_color = "primary"; // Slider/arc knob color token: "primary", "text", etc.
    int widget_spacing = 0;               // Home grid gap step (0 to kMaxWidgetSpacing)
    CardStyle card_style = CardStyle::Fused;
    ButtonStyle button_style = ButtonStyle::Solid;
    ProgressStyle progress_style = ProgressStyle::Sweep;
    BackgroundStyle background_style = BackgroundStyle::Plain;
    CardCorners card_corners = CardCorners::Plain;
    SmallTextFace small_text = SmallTextFace::Standard;
    /// Button corner size index (0-7); unset, buttons follow border_radius_size.
    std::optional<int> button_radius_size;

    /// The corner size index buttons are drawn with.
    int effective_button_radius_size() const {
        return button_radius_size.value_or(border_radius_size);
    }
};

/**
 * @brief Complete theme definition
 */
struct ThemeData {
    std::string name;     // Display name (shown in UI)
    std::string filename; // Source filename (without .json)

    // Dual palette system
    ModePalette dark;  // Dark mode colors
    ModePalette light; // Light mode colors

    ThemeProperties properties;

    /** @brief Check if theme is valid (has name and at least one valid palette) */
    bool is_valid() const;

    /** @brief Check if dark mode is supported */
    bool supports_dark() const;

    /** @brief Check if light mode is supported */
    bool supports_light() const;

    /** @brief Get mode support type */
    ThemeModeSupport get_mode_support() const;
};

/**
 * @brief Theme file info for discovery listing
 */
struct ThemeInfo {
    std::string filename;     // e.g., "nord"
    std::string display_name; // e.g., "Nord"
};

/**
 * @brief Load theme from JSON file
 * @param filepath Full path to theme JSON file
 * @return ThemeData with parsed values, or empty ThemeData on error
 */
ThemeData load_theme_from_file(const std::string& filepath);

/**
 * @brief Parse theme from JSON string
 * @param json_str JSON content
 * @param filename Source filename for error messages
 * @return ThemeData with parsed values
 */
ThemeData parse_theme_json(const std::string& json_str, const std::string& filename);

/// A theme in the theme file format: what save_theme_to_file writes and parse_theme_json
/// reads back.
nlohmann::json theme_to_json(const ThemeData& theme);

/**
 * @brief Save theme to JSON file
 * @param theme Theme data to save
 * @param filepath Full path to output file
 * @return true on success, false on error
 */
bool save_theme_to_file(const ThemeData& theme, const std::string& filepath);

/**
 * @brief Get the compiled-in fallback theme, used when no theme JSON can be read
 * @return ThemeData carrying the HelixScreen palette, mirroring
 *         assets/config/themes/defaults/helixscreen.json
 */
ThemeData get_builtin_fallback_theme();

/**
 * @brief Discover all theme files in directory
 * @param themes_dir Path to themes directory
 * @return List of theme info (filename, display_name)
 */
std::vector<ThemeInfo> discover_themes(const std::string& themes_dir);

/**
 * @brief Ensure the user themes directory exists
 *
 * Shipped themes live in the defaults directory and are not copied here; a file
 * in this directory is a user override that shadows the shipped theme of the
 * same name.
 *
 * @param themes_dir Path to themes directory
 * @return true if directory is ready, false on error
 */
bool ensure_themes_directory(const std::string& themes_dir);

/**
 * @brief Delete a nord.json in the user themes directory that a release shipped there
 *
 * Matched by content hash against every copy a release put in the user layer, so a
 * user's own Nord edit is kept. ensure_themes_directory() calls this.
 *
 * @param themes_dir Path to the user themes directory
 * @return true if the file was a shipped copy and was removed
 */
bool remove_shipped_theme_override(const std::string& themes_dir);

/**
 * @brief Get themes directory path (user overrides)
 * @return Full path to config/themes/
 */
std::string get_themes_directory();

/**
 * @brief Get default themes directory path (shipped themes)
 * @return Full path to config/themes/defaults/
 */
std::string get_default_themes_directory();

/**
 * @brief Check if a theme exists in the defaults directory
 * @param filename Theme filename (without .json extension)
 * @return true if the theme is a shipped default theme
 */
bool has_default_theme(const std::string& filename);

/**
 * @brief Reset a theme to its default state
 *
 * For built-in themes: Deletes the user override file and returns the default theme.
 * For user-created themes: Returns nullopt (no default to reset to).
 *
 * @param filename Theme filename (without .json extension)
 * @return The default ThemeData if reset succeeded, nullopt if theme has no default
 */
std::optional<ThemeData> reset_theme_to_default(const std::string& filename);

} // namespace helix
