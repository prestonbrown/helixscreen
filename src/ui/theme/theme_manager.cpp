// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_manager.h"

#include "ui_error_reporting.h"
#include "ui_gradient_canvas.h"

#include "border_radius_sizes.h"
#include "config.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_psram_attr.h"
#include "layout_manager.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/display/lv_display_private.h" // screens[]: LVGL has no screen iterator
#include "render_theme.h"
#include "theme_loader.h"
#include "theme_manager_internal.h"
#include "theme_token_table.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef __ANDROID__
#include "system/android_jni.h"

#include <SDL_system.h>
#include <jni.h>

/// Push the theme's screen_bg color to Android's window background so the area
/// behind transparent system bars matches the app theme (dark or light).
static void android_set_window_bg_color(lv_color_t color) {
    JNIEnv* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
    if (!env)
        return;

    // Cached global ref owned by helix_activity_class() — never released here.
    jclass cls = helix::android::helix_activity_class(env);
    if (!cls)
        return;

    jmethodID method = env->GetStaticMethodID(cls, "setWindowBackgroundColor", "(I)V");
    if (!method) {
        env->ExceptionClear();
        return;
    }

    // Pack as 0xFFRRGGBB (fully opaque)
    uint32_t rgb = lv_color_to_u32(color);
    jint argb = static_cast<jint>(0xFF000000u | rgb);
    env->CallStaticVoidMethod(cls, method, argb);
}
#endif // __ANDROID__

using namespace helix;

namespace helix::theme::detail {

ThemeRuntime& runtime() {
    static ThemeRuntime rt;
    return rt;
}

ThemeSubjects& subjects() {
    static HELIX_PSRAM_BSS ThemeSubjects subs;
    return subs;
}

void ThemeSubjects::deinit() {
    changed.reset();
    breakpoint.reset();
    breakpoint_v.reset();
    is_portrait.reset();
    is_ultrawide.reset();
    for (auto& subject : swatch_desc) {
        subject.reset();
    }
}

} // namespace helix::theme::detail

using helix::theme::detail::build_palette_from_mode;
using helix::theme::detail::get_current_mode_palette;
using helix::theme::detail::register_color_pairs;
using helix::theme::detail::register_object_colors;
using helix::theme::detail::register_semantic_colors;
using helix::theme::detail::register_static_constants;
using helix::theme::detail::register_theme_properties;
using helix::theme::detail::resync_palette_manager;
using helix::theme::detail::runtime;
using helix::theme::detail::subjects;
using helix::theme::detail::theme_init_lvgl;
using helix::theme::detail::theme_palette_t;
using helix::theme::detail::theme_update_colors;
using helix::theme::detail::ThemeSubjects;

/**
 * @brief Load active theme from config
 *
 * Reads /display/theme from config, loads corresponding JSON file.
 * Falls back to the compiled-in HelixScreen theme if not found.
 *
 * HELIX_THEME env var overrides config (useful for testing/screenshots).
 */
static helix::ThemeData theme_manager_load_active_theme() {
    std::string themes_dir = helix::get_themes_directory();

    // Ensure the user themes directory exists (shipped themes live in defaults/)
    helix::ensure_themes_directory(themes_dir);

    std::string theme_name;
    const char* env_theme = std::getenv("HELIX_THEME");
    if (env_theme && env_theme[0] != '\0') {
        theme_name = env_theme;
        spdlog::info("[Theme] Using HELIX_THEME override: {}", theme_name);
    } else {
        Config* config = Config::get_instance();
        theme_name = config->get<std::string>("/display/theme", helix::kDefaultTheme);
    }

    // Load theme file (supports fallback from user themes to defaults)
    auto theme = helix::load_theme_from_file(theme_name);

    if (!theme.is_valid()) {
        spdlog::warn("[Theme] Theme '{}' not found or invalid, using built-in {}", theme_name,
                     helix::kDefaultTheme);
        theme = helix::get_builtin_fallback_theme();
    }

    spdlog::info("[Theme] Loaded theme: {} ({})", theme.name, theme.filename);
    return theme;
}

/// Publish an int subject: the first call initializes it, a repeat call that did
/// not pass through theme_manager_deinit() just moves its value. The subject
/// outlives widget teardown, so observer guards on it are exempt; a non-null
/// `xml_name` makes it bindable from XML.
static void publish_int_subject(helix::Subject& subject, int32_t value, const char* xml_name) {
    subject.publish_int(value);
    ObserverGuard::mark_subject_teardown_exempt(&subject);
    if (xml_name) {
        lv_xml_register_subject(nullptr, xml_name, &subject);
    }
}

/// The theme's default text font: font_body at the display's breakpoint, never null.
static const lv_font_t* resolve_base_font(lv_display_t* display) {
    // Read responsive font based on current breakpoint
    // NOTE: We read the variant directly because base constants are removed to enable
    // responsive overrides (LVGL ignores lv_xml_register_const for existing constants)

    // The cramped axis picks the tier, so a portrait screen reads its width.
    const int32_t resp_res = responsive_dimension(display);
    const char* size_suffix = theme_manager_get_breakpoint_suffix(resp_res);

    char font_variant_name[64];
    snprintf(font_variant_name, sizeof(font_variant_name), "font_body%s", size_suffix);
    const char* font_body_name = lv_xml_get_const(nullptr, font_variant_name);

    // An absent tier falls back the way responsive spacing/font tokens do.
    if (!font_body_name && strcmp(size_suffix, "_xxlarge") == 0) {
        font_body_name = lv_xml_get_const(nullptr, "font_body_xlarge");
        if (!font_body_name)
            font_body_name = lv_xml_get_const(nullptr, "font_body_large");
    } else if (!font_body_name && strcmp(size_suffix, "_xlarge") == 0) {
        font_body_name = lv_xml_get_const(nullptr, "font_body_large");
    } else if (!font_body_name && strcmp(size_suffix, "_micro") == 0) {
        font_body_name = lv_xml_get_const(nullptr, "font_body_tiny");
        if (!font_body_name)
            font_body_name = lv_xml_get_const(nullptr, "font_body_small");
    } else if (!font_body_name && strcmp(size_suffix, "_tiny") == 0) {
        font_body_name = lv_xml_get_const(nullptr, "font_body_small");
    }

    // The reads above resolve the suffixed variant const (e.g. font_body_medium),
    // which is supplied by globals.xml's component consts. On the firmware
    // release path that nullptr-scope read can miss it, but the responsive font
    // registrar (theme_manager_register_responsive_fonts, run before this) always
    // registers the breakpoint-selected BASE name "font_body" into this same
    // scope — so fall back to it. Desktop resolves the variant directly and
    // never reaches this line.
    if (!font_body_name) {
        font_body_name = lv_xml_get_const(nullptr, "font_body");
    }

    const lv_font_t* base_font =
        font_body_name ? helix::theme_scaled_face(font_body_name) : nullptr;
    if (!base_font) {
        // Resolve the fallback through the font REGISTRY (returns NULL if the
        // face isn't linked/registered — e.g. a pruned firmware tier has no
        // "noto_sans_16"), NOT via the &noto_sans_16 symbol: on such builds that
        // symbol can resolve to a NULL/weak address and theme_init_lvgl would
        // dereference it (Guru Meditation, PC=0). If even that misses, use
        // LVGL's built-in default, which is always valid. NEVER hand a NULL font
        // to LVGL.
        const lv_font_t* fallback = lv_xml_get_font(nullptr, "noto_sans_16");
        if (fallback) {
            spdlog::warn("[Theme] Failed to get font '{}', using noto_sans_16", font_variant_name);
            base_font = fallback;
        } else {
            spdlog::error("[Theme] Failed to get font '{}' and fallback noto_sans_16 is not "
                          "registered; using lv_font_get_default()",
                          font_variant_name);
            base_font = lv_font_get_default();
        }
    }

    return base_font;
}

/// The theme change subject starts at generation 0 and, once live, keeps its value.
static void publish_changed_subject() {
    if (!subjects().changed.is_live()) {
        publish_int_subject(subjects().changed, 0, nullptr);
    }
}

/// The breakpoint and orientation subjects, published from the display's geometry.
static void publish_layout_subjects(lv_display_t* display) {
    {
        const int32_t resp_res = responsive_dimension(display);
        UiBreakpoint bp = breakpoint_for(resp_res);

        publish_int_subject(subjects().breakpoint, to_int(bp), helix::kBreakpointSubjectName);
        spdlog::debug("[Theme] Registered ui_breakpoint subject: {} (min_dim={})", to_int(bp),
                      resp_res);
    }

    // Vertical companion. ui_breakpoint deliberately keeps the cramped tier --
    // every ref_value in ui_xml/ is written against it -- so height-aware layout
    // binds to this instead of changing what the old subject means.
    {
        int32_t vert_res = responsive_vertical_dimension(display);
        UiBreakpoint vbp = breakpoint_for(vert_res);

        publish_int_subject(subjects().breakpoint_v, to_int(vbp), "ui_breakpoint_v");
        spdlog::debug("[Theme] Registered ui_breakpoint_v subject: {} (vert_dim={})", to_int(vbp),
                      vert_res);
    }

    // Startup SEED only. LayoutManager (Phase 8b) is not initialized yet, so
    // the override-aware value cannot be computed here; detect_layout_type() of
    // the live display gives the right physical answer, and Application
    // republishes via theme_manager_refresh_orientation() once LayoutManager
    // resolves any --layout override (#1255). The rotation path
    // (theme_manager_refresh_layout_constants) goes through the same helper.
    {
        int32_t hor_res = lv_display_get_horizontal_resolution(display);
        int32_t ver_res = lv_display_get_vertical_resolution(display);
        const LayoutType type = detect_layout_type(hor_res, ver_res);
        int is_portrait = is_portrait_layout(type) ? 1 : 0;
        int is_ultrawide = type == LayoutType::ULTRAWIDE ? 1 : 0;

        publish_int_subject(subjects().is_portrait, is_portrait, "ui_is_portrait");
        publish_int_subject(subjects().is_ultrawide, is_ultrawide, "ui_is_ultrawide");
        spdlog::debug("[Theme] Registered ui_is_portrait/ui_is_ultrawide subjects: {}/{} ({}x{})",
                      is_portrait, is_ultrawide, hor_res, ver_res);
    }
}

void helix::theme_manager_init_subjects(lv_display_t* display) {
    publish_changed_subject();
    publish_layout_subjects(display);
}

bool theme_manager_init_is_current(lv_display_t* display, bool use_dark_mode) {
    const int32_t h_res = display ? lv_display_get_horizontal_resolution(display) : 0;
    const int32_t v_res = display ? lv_display_get_vertical_resolution(display) : 0;
    return runtime().fully_initialized && runtime().display == display &&
           use_dark_mode == runtime().dark && h_res == runtime().init_h_res &&
           v_res == runtime().init_v_res && subjects().changed.is_live() &&
           helix::active_theme().is_valid();
}

void theme_manager_init(lv_display_t* display, bool use_dark_mode_param) {
    auto tm_init_start = std::chrono::steady_clock::now();

    // Repeat guard: the same display at the same size in the same mode, with
    // the theme still initialized, needs nothing re-registered. theme_manager_
    // apply_theme() owns mode changes and theme_manager_refresh_*() owns
    // republishing, and theme_manager_deinit() clears theme_subject_initialized,
    // so every path that actually changes the state re-runs. A theme is applied
    // too: the skip below resyncs the palette manager from the active theme,
    // and with nothing applied that publishes empty palettes.
    if (theme_manager_init_is_current(display, use_dark_mode_param)) {
        // The registration pass can stay skipped, but two pieces of mutable
        // state still have to come back in line, because this call is the
        // boundary that restores them.
        //
        // The palette manager, because theme previews and dark-mode toggles
        // flip it in place. A no-op flip is cheap (the setters early-return).
        resync_palette_manager(use_dark_mode_param);

        // The responsive state, because ui_breakpoint is process-global and
        // helix::widget_size::current_breakpoint() reads it rather than the
        // display — so a value left disagreeing with the display decides
        // layout for every widget that asks afterwards, not just the caller
        // that moved it. This resolves px tokens and republishes the three
        // subjects from the display without re-reading ui_xml/, which is where
        // the cost this guard exists to skip actually lives.
        theme_manager_refresh_layout_constants(display);

        spdlog::debug("[Theme] theme_manager_init: unchanged target ({}x{} {}), reusing",
                      runtime().init_h_res, runtime().init_v_res, use_dark_mode_param);
        return;
    }

    runtime().display = display;
    runtime().dark = use_dark_mode_param;
    runtime().init_h_res = display ? lv_display_get_horizontal_resolution(display) : 0;
    runtime().init_v_res = display ? lv_display_get_vertical_resolution(display) : 0;
    runtime().full_init_count++;

    publish_changed_subject();

    // Override runtime theme constants based on light/dark mode preference
    lv_xml_component_scope_t* scope = lv_xml_component_get_scope("globals");
    if (!scope) {
        spdlog::critical(
            "[Theme] FATAL: Failed to get globals scope for runtime constant registration");
        std::exit(EXIT_FAILURE);
    }

    helix::set_active_theme(theme_manager_load_active_theme());

    // Register semantic colors from dual-palette system (includes _light/_dark variants and base
    // names). The legacy palette registration is left out: it collides with tokens
    // (text_light).
    register_semantic_colors(scope, helix::active_theme(), runtime().dark);

    // Register theme properties (border_radius, etc.) - must be before static constants
    // so theme values override globals.xml defaults (first registration wins in LVGL)
    register_theme_properties(scope, helix::active_theme(), runtime().dark);

    // Register static constants (colors, px, strings without dynamic suffixes)
    register_static_constants(scope);
    theme::detail::register_temp_cool(scope, runtime().dark);

    // Register fixed object color palette tokens (theme-invariant, hard-coded)
    register_object_colors(scope);

    // Auto-register all color pairs from globals.xml (xxx_light/xxx_dark -> xxx)
    // This handles screen_bg, text, header_text, elevated_bg, card_bg, etc.
    register_color_pairs(scope, runtime().dark);

    // Register responsive constants (must be before theme init so fonts are available)
    theme_manager_register_responsive_spacing(display);
    theme_manager_register_responsive_fonts(display);

    publish_layout_subjects(display);

    static const char* required_colors[] = {"screen_bg", "text", "text_muted", nullptr};
    for (const char** name = required_colors; *name != nullptr; ++name) {
        if (!lv_xml_get_const(nullptr, *name)) {
            spdlog::critical(
                "[Theme] FATAL: Missing required color pair {}_light/{}_dark in globals.xml", *name,
                *name);
            std::exit(EXIT_FAILURE);
        }
    }

    spdlog::trace("[Theme] Runtime constants set for {} mode", runtime().dark ? "dark" : "light");

    const lv_font_t* base_font = resolve_base_font(display);

    const helix::ModePalette& mode_palette = get_current_mode_palette();
    theme_palette_t palette = build_palette_from_mode(mode_palette);

    // Initialize custom HelixScreen theme (wraps LVGL default theme)
    runtime().current_theme = theme_init_lvgl(display, &palette, runtime().dark, base_font);

    if (runtime().current_theme) {
        lv_display_set_theme(display, runtime().current_theme);
        spdlog::debug("[Theme] Initialized HelixScreen theme: {} mode",
                      runtime().dark ? "dark" : "light");
        spdlog::trace("[Theme] Colors: primary={}, screen={}, card={}", mode_palette.primary,
                      mode_palette.screen_bg, mode_palette.card_bg);
    } else {
        spdlog::error("[Theme] Failed to initialize HelixScreen theme");
    }

#ifdef __ANDROID__
    // Set Android window background to match theme so transparent system bars
    // don't reveal a white window background on startup
    android_set_window_bg_color(theme_manager_parse_hex_color(mode_palette.screen_bg.c_str()));
#endif

    spdlog::debug("[Theme] theme_manager_init took {} ms (token table {})",
                  std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - tm_init_start)
                      .count(),
                  helix::theme_tokens::enabled() ? "on" : "off");
    runtime().fully_initialized = true;
}

void theme_manager_refresh_base_font(lv_display_t* display) { // NAMESPACE_OK: theme_manager C API
    if (!runtime().current_theme)
        return;
    helix::theme::detail::theme_set_base_font(display, resolve_base_font(display));
}

// NAMESPACE_OK: joins the global theme_manager_init/deinit family
int theme_manager_full_init_count() {
    return runtime().full_init_count;
}

void theme_manager_deinit() {
    // Deinitialize subjects BEFORE lv_deinit() to prevent crash in lv_observer_delete().
    // reset() removes all observers from each subject AND removes the
    // unsubscribe_on_delete_cb from widgets. Without this, lv_deinit() -> obj_delete_core()
    // fires stale callbacks that try to remove from corrupted observer linked lists.
    subjects().deinit();
    spdlog::trace("[Theme] Deinitialized theme subjects");
}

/// Named <style> token colors, then every tree on the display that can hold
/// XML-built widgets: each screen, loaded or not. The bottom, top and sys
/// layers are screens[] entries too.
static void reapply_xml_token_colors(lv_display_t* disp) {
    if (!disp)
        return;
    lv_xml_reapply_style_tokens();
    for (uint32_t i = 0; i < disp->screen_cnt; i++) {
        lv_xml_reapply_token_styles(disp->screens[i]);
    }
}

namespace {

void apply_theme_as(const helix::ThemeData& theme, bool dark_mode, bool preview) {
    if (!runtime().display) {
        spdlog::error("[Theme] Cannot apply theme: theme not initialized");
        return;
    }

    bool effective_dark = dark_mode;
    auto mode_support = theme.get_mode_support();
    if (mode_support == helix::ThemeModeSupport::DARK_ONLY) {
        effective_dark = true;
    } else if (mode_support == helix::ThemeModeSupport::LIGHT_ONLY) {
        effective_dark = false;
    }

    // Capture old palette colors before overwriting, for swap map (copy, not ref!)
    const helix::ModePalette old_mp =
        runtime().dark ? helix::active_theme().dark : helix::active_theme().light;
    bool have_old = !old_mp.screen_bg.empty();

    helix::set_active_theme(theme);
    runtime().dark = effective_dark;

    // The repeat guard keys on the display, its resolution and the mode, none of
    // which name the theme. Replacing active_theme here would otherwise leave a
    // later theme_manager_init() free to skip its registration pass and keep
    // serving whatever was applied, instead of reloading the configured theme.
    runtime().fully_initialized = false;

    spdlog::info("[Theme] Applying theme '{}' in {} mode", theme.name,
                 effective_dark ? "dark" : "light");

    const helix::ModePalette& mode_palette = get_current_mode_palette();
    spdlog::debug("[Theme] Colors: screen={}, card={}, text={}", mode_palette.screen_bg,
                  mode_palette.card_bg, mode_palette.text);

    theme::detail::set_swap_maps(have_old ? &old_mp : nullptr, mode_palette);

    theme::detail::refresh_small_text_faces();
    theme_update_colors(effective_dark);

    register_semantic_colors(nullptr, helix::active_theme(), effective_dark);
    register_theme_properties(nullptr, helix::active_theme(), effective_dark);
    theme::detail::register_temp_cool(nullptr, effective_dark);

    // Update border_radius constant for live preview (register_const is first-wins,
    // so we need update_const for subsequent changes)
    {
        const int radius_px = helix::theme_border_radius_px(
            runtime().display, helix::active_theme().properties.border_radius_size);
        char radius_buf[16];
        snprintf(radius_buf, sizeof(radius_buf), "%d", radius_px);
        lv_xml_update_const(nullptr, "border_radius", radius_buf);
    }

    // Same first-wins caveat as border_radius above: the shadow opacity differs
    // between light and dark, so a live mode flip has to update it. #1178
    lv_xml_update_const(nullptr, "overlay_shadow_opa", effective_dark ? "200" : "100");
    const auto floating = theme::detail::float_shadow(helix::active_theme(), effective_dark);
    lv_xml_update_const(nullptr, "float_shadow_width", std::to_string(floating.width).c_str());
    lv_xml_update_const(nullptr, "float_shadow_opa", std::to_string(floating.opa).c_str());

    register_color_pairs(nullptr, effective_dark);

    // Update screen background directly (XML inline styles are baked at parse time)
    lv_color_t screen_bg = theme_manager_parse_hex_color(mode_palette.screen_bg.c_str());
    lv_obj_set_style_bg_color(lv_screen_active(), screen_bg, LV_PART_MAIN);

#ifdef __ANDROID__
    // Sync Android window background so area behind transparent system bars matches
    android_set_window_bg_color(screen_bg);
#endif

    // XML token colors re-resolve against the consts registered above before the
    // walker runs, so it sees the new values and leaves authored colors alone.
    reapply_xml_token_colors(lv_display_get_default());

    // Refresh widget tree: shared styles + local/inline styles + palette-styled widgets
    theme_manager_refresh_widget_tree(lv_screen_active());
    theme_apply_current_palette_to_tree(lv_screen_active());

    ui_gradient_canvas_theme_update(lv_screen_active());

    lv_obj_invalidate(lv_screen_active());
    runtime().previewing = preview;
    runtime().apply_count++;
    theme_manager_notify_change();

    spdlog::info("[Theme] Theme apply complete (generation={})",
                 lv_subject_get_int(&subjects().changed));
}

} // namespace

void theme_manager_apply_theme(const helix::ThemeData& theme, bool dark_mode) {
    apply_theme_as(theme, dark_mode, /*preview=*/false);
}

bool helix::theme_preview_active() {
    return runtime().previewing;
}

void helix::theme_end_preview() {
    if (!runtime().previewing) {
        return;
    }
    runtime().previewing = false;
    theme_manager_notify_change();
}

void theme_manager_toggle_dark_mode() {
    theme_manager_apply_theme(helix::active_theme(), !runtime().dark);
}

bool theme_manager_is_dark_mode() {
    return runtime().dark;
}

const helix::ThemeData& theme_manager_get_active_theme() {
    return helix::active_theme();
}

helix::ThemeModeSupport theme_manager_get_mode_support() {
    return helix::active_theme().get_mode_support();
}

bool theme_manager_supports_dark_mode() {
    return helix::active_theme().supports_dark();
}

bool theme_manager_supports_light_mode() {
    return helix::active_theme().supports_light();
}

lv_subject_t* theme_manager_get_changed_subject() {
    return &subjects().changed;
}

lv_subject_t* theme_manager_get_breakpoint_subject() {
    return &subjects().breakpoint;
}

void theme_manager_notify_change() {
    if (!subjects().changed.is_live())
        return;
    // The subject's own value is the generation: a change always moves it,
    // whatever else last wrote it.
    const int32_t generation = lv_subject_get_int(&subjects().changed) + 1;
    lv_subject_set_int(&subjects().changed, generation);
    spdlog::debug("[Theme] Notified theme change (generation={})", generation);
}

void theme_manager_preview(const helix::ThemeData& theme) {
    apply_theme_as(theme, runtime().dark, /*preview=*/true);
}

void theme_manager_preview(const helix::ThemeData& theme, bool is_dark) {
    apply_theme_as(theme, is_dark, /*preview=*/true);
}

void theme_apply_current_palette_to_tree(lv_obj_t* root) {
    if (!root)
        return;

    const helix::ModePalette& palette =
        runtime().dark ? helix::active_theme().dark : helix::active_theme().light;

    const char* root_name = lv_obj_get_name(root);
    spdlog::debug("[Theme] Applying current palette to tree root={}",
                  root_name ? root_name : "(screen)");
    theme_apply_palette_to_tree(root, palette);
}

// One lookup for every color-token question: which hex string does the base
// name resolve to in the current mode? Callers own logging and the fallback
// color, so an existence probe stays silent. *partial is set when only one of
// the _light/_dark variants exists.
static const char* lookup_color_token(const char* base_name, bool* partial) {
    *partial = false;
    char light_name[128];
    char dark_name[128];
    snprintf(light_name, sizeof(light_name), "%s_light", base_name);
    snprintf(dark_name, sizeof(dark_name), "%s_dark", base_name);

    // Use silent lookups to avoid LVGL warnings when probing for variants
    // Pattern 1: Theme-aware color with _light/_dark variants
    const char* light_str = lv_xml_get_const_silent(nullptr, light_name);
    const char* dark_str = lv_xml_get_const_silent(nullptr, dark_name);

    if (light_str && dark_str) {
        return runtime().dark ? dark_str : light_str;
    }

    // Pattern 2: Static color with just base name (no variants)
    const char* base_str = lv_xml_get_const_silent(nullptr, base_name);
    if (base_str) {
        return base_str;
    }

    // Pattern 3: Partial variants (error case)
    if (light_str || dark_str)
        *partial = true;
    return nullptr;
}

/**
 * Get theme-appropriate color variant with fallback for static colors
 *
 * First attempts to look up {base_name}_light and {base_name}_dark from globals.xml,
 * selecting the appropriate one based on current theme mode. If the theme variants
 * don't exist, falls back to {base_name} directly (for static colors like
 * warning, danger that are the same in both themes).
 *
 * @param base_name Color constant base name (e.g., "screen_bg", "warning")
 * @return Parsed color, or black (0x000000) if not found
 *
 * Example:
 *   lv_color_t bg = theme_manager_get_color("screen_bg");
 *   // Returns screen_bg_light in light mode, screen_bg_dark in dark mode
 *
 *   lv_color_t warn = theme_manager_get_color("warning");
 *   // Returns warning directly (static, no theme variants)
 */
lv_color_t theme_manager_get_color(const char* base_name) {
    if (!base_name) {
        spdlog::error("[Theme] theme_manager_get_color: NULL base_name");
        return lv_color_hex(0x000000);
    }

    bool partial = false;
    const char* hex = lookup_color_token(base_name, &partial);
    if (hex)
        return theme_manager_parse_hex_color(hex);
    if (partial) {
        spdlog::error("[Theme] Color {} has only one variant (_light or _dark), need both",
                      base_name);
        return lv_color_hex(0x000000);
    }

    // Nothing found — only log error if theme is initialized (otherwise this is
    // benign, e.g. tests or early init before theme_manager_init() is called)
    if (runtime().current_theme) {
        spdlog::error("[Theme] Color not found: {} (no base, no _light/_dark variants)", base_name);
    } else {
        spdlog::trace("[Theme] Color not found (theme not initialized): {}", base_name);
    }
    return lv_color_hex(0x000000);
}

namespace {
// Installed at load rather than in theme_manager_init(): theme_manager_get_color()
// answers from the XML token registry before init too (tests, early boot), and
// the renderers must resolve exactly what it does in every state.
[[maybe_unused]] const bool g_render_theme_installed =
    (helix::render_theme::set_color_source(&theme_manager_get_color),
     helix::render_theme::set_font_source(&helix::theme_scaled_face), true);
} // namespace

// NAMESPACE_OK: joins this header's global theme_manager_* free-function API
bool theme_manager_has_color(const char* base_name) {
    if (!base_name)
        return false;
    bool partial = false;
    return lookup_color_token(base_name, &partial) != nullptr;
}

lv_color_t theme_manager_get_object_palette_color(int index) {
    constexpr int kObjectPaletteSize = 8;
    char token[32];
    snprintf(token, sizeof(token), "object_color_%d", (index % kObjectPaletteSize) + 1);
    return theme_manager_get_color(token);
}

/**
 * Apply theme-appropriate background color to object
 *
 * Convenience wrapper that gets the color variant and applies it to the object.
 *
 * @param obj LVGL object to apply color to
 * @param base_name Color constant base name (e.g., "screen_bg", "card_bg")
 * @param part Style part to apply to (default: LV_PART_MAIN)
 *
 * Example:
 *   theme_manager_apply_bg_color(screen, "screen_bg", LV_PART_MAIN);
 *   // Applies screen_bg_light/dark depending on theme mode
 */
void theme_manager_apply_bg_color(lv_obj_t* obj, const char* base_name, lv_part_t part) {
    if (!obj) {
        spdlog::error("[Theme] theme_manager_apply_bg_color: NULL object");
        return;
    }

    lv_color_t color = theme_manager_get_color(base_name);
    lv_obj_set_style_bg_color(obj, color, part);
}
