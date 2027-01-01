// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Declarations shared between the src/ui/theme_*.cpp files that implement
// theme_manager.h. Nothing here is public API: callers outside those files go
// through include/theme_manager.h.

#include "active_theme.h"
#include "core/breakpoint.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "theme_loader.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace helix::theme::detail {

/// Canonical ui_xml directory for token discovery, resolved once through the
/// asset-root seam. On CWD-less targets (ESP-IDF VFS) this is an absolute path
/// under the mount the firmware configured via helix::set_asset_root().
const char* ui_xml_dir();

/// Set how old a file's last change must be, when token discovery parses it,
/// before its stat is trusted to detect the next change; returns the previous
/// window. A file changed more recently is re-parsed on every lookup, since a
/// same-size rewrite inside one timestamp tick leaves its stat unchanged. A
/// negative window trusts a file the moment it is written, which is how a test
/// pins parse reuse on files it just created.
int64_t set_token_racy_window_ns(int64_t ns);

/// The size ladder in tier order (index == UiBreakpoint tier, Micro..XXLarge).
/// Every place that names a tier suffix derives from this one list.
inline constexpr const char* kSizeSuffixes[] = {"_micro", "_tiny",   "_small",  "_medium",
                                                "_large", "_xlarge", "_xxlarge"};
inline constexpr int kSizeSuffixCount = sizeof(kSizeSuffixes) / sizeof(kSizeSuffixes[0]);

/// Drop the live recolor's memo of the faces the muted text tokens name, so the
/// next recolor reads them again; called whenever those tokens are re-pointed.
void invalidate_muted_text_fonts();

/// The temp_cool color constant: the active theme's, or temp_gradient_cold, which has
/// to be registered first.
void register_temp_cool(lv_xml_component_scope_t* scope, bool dark_mode);

/// Give a small text token (font_small, font_xs) the face the theme asks for: returns
/// the registered name of the one font object that token always points at, holding
/// @p standard_face or its technical counterpart. Any other token, or a face that is
/// not registered, returns @p standard_face. @p tier is the cramped-axis breakpoint.
const char* bind_small_text_face(const std::string& token, const char* standard_face,
                                 UiBreakpoint tier);

/// Refill both small text fonts for the active theme. Text already on screen
/// follows at the next style report, since its styles hold the same objects.
void refresh_small_text_faces();

/// Tier number of a size suffix, or -1 when `suffix` is not on the ladder.
int tier_for_suffix(const char* suffix);

/// True when `name` ends in a size suffix, `_light` or `_dark`: a token that has
/// a variant-selected base name, so it is not registered as a static constant.
/// A name that is only the suffix does not count.
bool has_dynamic_suffix(const std::string& name);

/// The face a font token holding @p face resolves to under the UI scale: the
/// tier's face stepped up by DisplayMetrics::scaled_font_name() when that face is
/// linked, else @p face itself. Every path that turns a tier's font name into a
/// font goes through here, so none is left at the authored size.
std::string scaled_linked_face(lv_xml_component_scope_t* scope, const char* face);

/// @p display, or the default LVGL display when @p display is null; nullptr when
/// neither exists. The one place the "null means default" rule for display
/// arguments is written.
lv_display_t* display_or_default(lv_display_t* display);

/// Emit the trace line that reports a registration pass: the kind of token
/// registered ("fonts", "spacing"), the tier label picked, the cramped-axis
/// dimension that picked it and how many tokens were auto-registered.
void trace_tier_registration(const char* kind, const char* tier_label, int32_t cramped_px,
                             int registered);

/// Apply the high-DPI UI scale to one authored px token. Opacities (`*_opacity`,
/// `*_opa`), zero and anything that is not a bare integer pass through unchanged.
/// Shared by the responsive resolver and the static-constant registration so a
/// fixed-size box and the scaled glyph inside it cannot disagree.
std::string scale_px_token(const std::string& name, const std::string& value, double scale);

/// Core theme state: which display, which mode, and what the repeat guard in
/// theme_manager_init() last built; the applied theme is helix::active_theme().
/// Main-thread only.
struct ThemeRuntime {
    lv_theme_t* current_theme = nullptr;
    bool dark = true;
    lv_display_t* display = nullptr;
    /// The theme on screen came from theme_manager_preview() and is not yet applied.
    bool previewing = false;
    /// Applies and previews that reached the screen. The change notification
    /// also fires when a preview ends, so it cannot count applies.
    int apply_count = 0;

    // Repeat-guard state for theme_manager_init(): the display pointer, its
    // resolution and the mode of the last FULL rebuild, plus a count of
    // rebuilds. A repeat call for an unchanged target skips the whole
    // registration pass, which otherwise re-parses ui_xml/ from scratch.
    bool fully_initialized = false;
    int32_t init_h_res = 0;
    int32_t init_v_res = 0;
    int full_init_count = 0;
};

ThemeRuntime& runtime();

/**
 * @brief 16-color semantic palette for theme initialization (internal use)
 */
struct theme_palette_t {
    lv_color_t screen_bg;   // 0: Main app background
    lv_color_t overlay_bg;  // 1: Sidebar/panel background
    lv_color_t card_bg;     // 2: Card surfaces
    lv_color_t elevated_bg; // 3: Elevated/control surfaces (buttons, inputs)
    lv_color_t border;      // 4: Borders and dividers
    lv_color_t text;        // 5: Primary text
    lv_color_t text_muted;  // 6: Secondary text
    lv_color_t text_subtle; // 7: Hint/tertiary text
    lv_color_t primary;     // 8: Primary accent
    lv_color_t secondary;   // 9: Secondary accent
    lv_color_t tertiary;    // 10: Tertiary accent
    lv_color_t info;        // 11: Info states
    lv_color_t success;     // 12: Success states
    lv_color_t warning;     // 13: Warning states
    lv_color_t danger;      // 14: Error/danger states
    lv_color_t focus;       // 15: Focus ring color
};

/// Palette of the active theme for the current mode, falling back to whichever
/// mode the theme supports.
const helix::ModePalette& get_current_mode_palette();

theme_palette_t build_palette_from_mode(const helix::ModePalette& mode_palette);

/// Rebuild the ThemeManager palettes from the active theme and sync its mode.
void resync_palette_manager(bool is_dark);

/// Create the helix_theme (over lv_theme_default) and its shared styles.
lv_theme_t* theme_init_lvgl(lv_display_t* display, const theme_palette_t* palette, bool is_dark,
                            const lv_font_t* base_font);

/// Make @p font the theme's default text font, restyling every widget that
/// inherits it. No-op when it already is.
void theme_set_base_font(lv_display_t* display, const lv_font_t* font);

/// Re-point the ThemeManager palettes and the handle styles at the active
/// theme without rebuilding the LVGL theme.
void theme_update_colors(bool is_dark);

/// The shadow under what floats over the screen, such as a toast.
struct FloatShadow {
    int width;
    int opa;
};

/// The theme's own shadow, or a soft one where the theme draws none: a floating card needs some
/// depth to stand off the cards behind it.
FloatShadow float_shadow(const helix::ThemeData& theme, bool dark_mode);

/// XML constant registration into `scope` (null is the global scope). Constants
/// are first-wins, so callers register theme-dependent values before the static
/// ones discovered in ui_xml/.
void register_semantic_colors(lv_xml_component_scope_t* scope, const helix::ThemeData& theme,
                              bool dark_mode);
void register_theme_properties(lv_xml_component_scope_t* scope, const helix::ThemeData& theme,
                               bool dark_mode);
void register_static_constants(lv_xml_component_scope_t* scope);
void register_object_colors(lv_xml_component_scope_t* scope);
void register_color_pairs(lv_xml_component_scope_t* scope, bool dark_mode);

/// Replace the colour-swap maps used to recolour inline-styled containers:
/// every surface and border colour of `old_palette` maps to its `new_palette`
/// counterpart. A null `old_palette` leaves both maps empty.
void set_swap_maps(const helix::ModePalette* old_palette, const helix::ModePalette& new_palette);

/// The subjects the theme publishes to XML. deinit() tears them all down before
/// lv_deinit() so no widget deletion fires a stale observer callback.
struct ThemeSubjects {
    static constexpr size_t kSwatchCount = 16;
    static constexpr size_t kSwatchBufSize = 32;

    /// The theme generation, moved by every theme change; observers re-read
    /// colours when it moves.
    helix::Subject changed{};

    /// Cramped-axis tier (0=MICRO..6=XXLARGE) for reactive responsive visibility.
    helix::Subject breakpoint{};

    /// Vertical-axis tier, for height-aware layout that ui_breakpoint cannot
    /// express because its tier follows the cramped axis.
    helix::Subject breakpoint_v{};

    /// 1 for any portrait class, 0 otherwise. A tier cannot answer "is this
    /// portrait": 480x800 and 800x480 can land on the same one.
    helix::Subject is_portrait{};

    /// 1 for the ultrawide class (wider than 2.5:1), 0 otherwise. Its tier
    /// follows the short axis, so ui_breakpoint calls a 1920x440 panel small.
    helix::Subject is_ultrawide{};

    /// Theme-editor swatch descriptions, bound by name from XML.
    helix::Subject swatch_desc[kSwatchCount]{};
    char swatch_bufs[kSwatchCount][kSwatchBufSize]{};

    /// The swatches are initialized and reset together, so the first one speaks for all.
    [[nodiscard]] bool swatches_live() const noexcept {
        return swatch_desc[0].is_live();
    }

    void deinit();
};

ThemeSubjects& subjects();

} // namespace helix::theme::detail
