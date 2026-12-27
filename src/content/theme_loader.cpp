// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_loader.h"

#include "border_radius_sizes.h"
#include "color_utils.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "exception_policy.h"
#include "helix_fs.h"
#include "json_utils.h"
#include "sort_small.h"
#include "system/sha256_util.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <set>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <utility>

#include "hv/json.hpp"

namespace helix {

namespace hfs = fs;
namespace tio = text_io;

// ModePalette implementation (new dual-palette system)

const std::array<const char*, 16>& ModePalette::color_names() {
    static const std::array<const char*, 16> names = {
        "screen_bg",  "overlay_bg",  "card_bg", "elevated_bg", "border",   "text",
        "text_muted", "text_subtle", "primary", "secondary",   "tertiary", "info",
        "success",    "warning",     "danger",  "focus"};
    return names;
}

const std::array<const char*, 4>& ModePalette::temp_color_names() {
    static const std::array<const char*, 4> names = {"temp_nozzle", "temp_bed", "temp_chamber",
                                                     "temp_cool"};
    return names;
}

const std::string& ModePalette::at(size_t index) const {
    switch (index) {
    case 0:
        return screen_bg;
    case 1:
        return overlay_bg;
    case 2:
        return card_bg;
    case 3:
        return elevated_bg;
    case 4:
        return border;
    case 5:
        return text;
    case 6:
        return text_muted;
    case 7:
        return text_subtle;
    case 8:
        return primary;
    case 9:
        return secondary;
    case 10:
        return tertiary;
    case 11:
        return info;
    case 12:
        return success;
    case 13:
        return warning;
    case 14:
        return danger;
    case 15:
        return focus;
    default:
        helix::throw_or_abort(std::out_of_range("ModePalette index out of range"));
    }
}

std::string& ModePalette::at(size_t index) {
    return const_cast<std::string&>(static_cast<const ModePalette*>(this)->at(index));
}

bool ModePalette::is_valid() const {
    for (size_t i = 0; i < 16; ++i) {
        const auto& color = at(i);
        if (color.empty() || color[0] != '#' || color.size() != 7) {
            return false;
        }
    }
    return true;
}

bool ThemeData::is_valid() const {
    if (name.empty()) {
        return false;
    }
    return dark.is_valid() || light.is_valid();
}

bool ThemeData::supports_dark() const {
    return dark.is_valid();
}

bool ThemeData::supports_light() const {
    return light.is_valid();
}

ThemeModeSupport ThemeData::get_mode_support() const {
    bool has_dark = dark.is_valid();
    bool has_light = light.is_valid();

    if (has_dark && has_light) {
        return ThemeModeSupport::DUAL_MODE;
    } else if (has_dark) {
        return ThemeModeSupport::DARK_ONLY;
    } else {
        return ThemeModeSupport::LIGHT_ONLY;
    }
}

ThemeData get_builtin_fallback_theme() {
    ThemeData theme;
    theme.name = "HelixScreen";
    theme.filename = kDefaultTheme;

    // Mirrors assets/config/themes/defaults/helixscreen.json. Kept in sync by
    // hand: this copy is what runs when that file cannot be read at all.
    theme.dark.screen_bg = "#111113";
    theme.dark.overlay_bg = "#2A2A2E";
    theme.dark.card_bg = "#1F1F22";
    theme.dark.elevated_bg = "#38383D";
    theme.dark.border = "#55555D";
    theme.dark.text = "#F0F0F2";
    theme.dark.text_muted = "#B8B8C0";
    theme.dark.text_subtle = "#787882";
    theme.dark.primary = "#2F7BE4";
    theme.dark.secondary = "#78ACE4";
    theme.dark.tertiary = "#7C6CC8";
    theme.dark.info = "#2F7BE4";
    theme.dark.success = "#5CB85C";
    theme.dark.warning = "#E8A83A";
    theme.dark.danger = "#DC4640";
    theme.dark.focus = "#2F7BE4";

    theme.light.screen_bg = "#EDF0F5";
    theme.light.overlay_bg = "#E1E6EE";
    theme.light.card_bg = "#FFFFFF";
    theme.light.elevated_bg = "#DCE3EC";
    theme.light.border = "#B4BFCD";
    theme.light.text = "#1B222C";
    theme.light.text_muted = "#465262";
    theme.light.text_subtle = "#6A7787";
    theme.light.primary = "#1A66C9";
    theme.light.secondary = "#336AA8";
    theme.light.tertiary = "#5B49C2";
    theme.light.info = "#1A66C9";
    theme.light.success = "#1D7043";
    theme.light.warning = "#B96A00";
    theme.light.danger = "#C43030";
    theme.light.focus = "#1A66C9";

    theme.properties.border_radius_size = 4;
    theme.properties.border_width = 1;
    theme.properties.border_opacity = 45;
    theme.properties.shadow_intensity = 0;
    theme.properties.shadow_opa = 0;
    theme.properties.shadow_offset_y = 2;
    theme.properties.button_style = ButtonStyle::Tinted;
    theme.properties.progress_style = ProgressStyle::Sweep;

    return theme;
}

/**
 * @brief Helper to parse a ModePalette from a JSON object
 *
 * A key that is missing OR present-but-empty falls back to the corresponding
 * color from the built-in default theme, so no palette field is ever left empty.
 * An empty field reaching the color parser would flood the log with
 * "[Theme] Invalid hex color string:" (one per widget, per redraw) and render
 * those widgets black (prestonbrown/helixscreen#989).
 */
static void parse_mode_palette(const nlohmann::json& palette_json, ModePalette& palette,
                               const std::string& filename, const std::string& mode_name) {
    auto& names = ModePalette::color_names();
    const ThemeData defaults = get_builtin_fallback_theme();
    const ModePalette& default_palette = (mode_name == "light") ? defaults.light : defaults.dark;

    // A palette key present as null (or any non-object) resolves to the same
    // all-defaults result via the contains() checks below, but doing it here
    // costs one log line instead of sixteen.
    if (!palette_json.is_object()) {
        spdlog::warn("[ThemeLoader] '{}' palette in {} is not an object, using defaults", mode_name,
                     filename);
        for (size_t i = 0; i < 16; ++i) {
            palette.at(i) = default_palette.at(i);
        }
        return;
    }

    for (size_t i = 0; i < palette.temps.size(); ++i) {
        const char* name = ModePalette::temp_color_names()[i];
        const std::string value = helix::json_util::safe_string(palette_json, name);
        if (helix::parse_hex_color(value)) {
            palette.temps[i] = value;
        } else if (!value.empty()) {
            spdlog::warn("[ThemeLoader] '{}' in {}.{} is not a color, using the stock one", name,
                         filename, mode_name);
        }
    }

    for (size_t i = 0; i < 16; ++i) {
        const char* name = names[i];
        std::string value =
            helix::json_util::read_field<std::string>(palette_json, name).value_or("");
        if (value.empty()) {
            spdlog::warn("[ThemeLoader] Missing/empty '{}' in {}.{}, using default", name, filename,
                         mode_name);
            value = default_palette.at(i);
        }
        palette.at(i) = value;
    }
}

namespace {
/// A keyword table's first row is the style a missing or unknown keyword names.
template <typename Style, size_t N>
using KeywordTable = std::array<std::pair<Style, const char*>, N>;

constexpr KeywordTable<ButtonStyle, 4> kButtonStyleKeywords = {{
    {ButtonStyle::Solid, "solid"},
    {ButtonStyle::Tonal, "tonal"},
    {ButtonStyle::Tinted, "tinted"},
    {ButtonStyle::Outline, "outline"},
}};

constexpr KeywordTable<ProgressStyle, 4> kProgressStyleKeywords = {{
    {ProgressStyle::Sweep, "sweep"},
    {ProgressStyle::Flat, "flat"},
    {ProgressStyle::Glow, "glow"},
    {ProgressStyle::Glass, "glass"},
}};

constexpr KeywordTable<BackgroundStyle, 2> kBackgroundStyleKeywords = {{
    {BackgroundStyle::Plain, "plain"},
    {BackgroundStyle::Paper, "paper"},
}};

constexpr KeywordTable<CardCorners, 2> kCardCornersKeywords = {{
    {CardCorners::Plain, "plain"},
    {CardCorners::Crossed, "crossed"},
}};

constexpr KeywordTable<SmallTextFace, 2> kSmallTextKeywords = {{
    {SmallTextFace::Standard, "standard"},
    {SmallTextFace::Technical, "technical"},
}};

template <typename Style, size_t N>
const char* keyword_of(const KeywordTable<Style, N>& table, Style style) {
    for (const auto& [s, word] : table) {
        if (s == style) {
            return word;
        }
    }
    return table.front().second;
}

template <typename Style, size_t N>
Style style_of(const KeywordTable<Style, N>& table, const std::string& keyword) {
    for (const auto& [s, word] : table) {
        if (keyword == word) {
            return s;
        }
    }
    return table.front().first;
}
} // namespace

const char* button_style_keyword(ButtonStyle style) {
    return keyword_of(kButtonStyleKeywords, style);
}

ButtonStyle button_style_from_keyword(const std::string& keyword) {
    return style_of(kButtonStyleKeywords, keyword);
}

const char* progress_style_keyword(ProgressStyle style) {
    return keyword_of(kProgressStyleKeywords, style);
}

ProgressStyle progress_style_from_keyword(const std::string& keyword) {
    return style_of(kProgressStyleKeywords, keyword);
}

const char* background_style_keyword(BackgroundStyle style) {
    return keyword_of(kBackgroundStyleKeywords, style);
}

BackgroundStyle background_style_from_keyword(const std::string& keyword) {
    return style_of(kBackgroundStyleKeywords, keyword);
}

const char* card_corners_keyword(CardCorners corners) {
    return keyword_of(kCardCornersKeywords, corners);
}

CardCorners card_corners_from_keyword(const std::string& keyword) {
    return style_of(kCardCornersKeywords, keyword);
}

const char* small_text_keyword(SmallTextFace face) {
    return keyword_of(kSmallTextKeywords, face);
}

SmallTextFace small_text_from_keyword(const std::string& keyword) {
    return style_of(kSmallTextKeywords, keyword);
}

ThemeData parse_theme_json(const std::string& json_str, const std::string& filename) {
    ThemeData theme;
    theme.filename = filename;

    if (theme.filename.size() > 5 && theme.filename.substr(theme.filename.size() - 5) == ".json") {
        theme.filename = theme.filename.substr(0, theme.filename.size() - 5);
    }

    // Only the parse falls back to the built-in theme wholesale, deliberately.
    // Syntactically broken JSON is the one failure where "this file is not a
    // theme" is true. Every read below degrades on
    // its own instead: they go through the safe_* helpers, because .value()
    // throws type_error.302 on a key that is PRESENT with a null value (a
    // missing key is fine) and type_error.306 when the receiver is not an
    // object. With the reads inside one wide try, a single `"shadow_intensity": null`
    // reaching the catch would replace the user's ENTIRE theme, both palettes and
    // every property, with the built-in theme. A bad property is worth exactly that
    // property.
    nlohmann::json json = nlohmann::json::parse(json_str, nullptr, false);
    if (json.is_discarded()) {
        spdlog::error("[ThemeLoader] Failed to parse {}", filename);
        return get_builtin_fallback_theme();
    }

    if (!json.is_object()) {
        spdlog::error("[ThemeLoader] {} is not a JSON object", filename);
        return get_builtin_fallback_theme();
    }

    theme.name = helix::json_util::safe_string(json, "name", "Unnamed Theme");

    const nlohmann::json* dark = helix::json_util::find_member(json, "dark");
    const nlohmann::json* light = helix::json_util::find_member(json, "light");
    bool has_dark = dark != nullptr;
    bool has_light = light != nullptr;

    if (!has_dark && !has_light) {
        spdlog::error("[ThemeLoader] No 'dark' or 'light' palette in {}", filename);
        return get_builtin_fallback_theme();
    }

    spdlog::trace("[ThemeLoader] Parsing {} with dark={}, light={}", filename, has_dark, has_light);

    if (dark) {
        parse_mode_palette(*dark, theme.dark, filename, "dark");
    }
    if (light) {
        parse_mode_palette(*light, theme.light, filename, "light");
    }

    // Parse properties with defaults
    // New format: border_radius_size (0-7 index)
    // Old format: border_radius (raw pixels) — auto-migrate
    //
    // Note the migration branch keys off contains(), so a null border_radius
    // _size takes the new-format branch and safe_int yields 3 ("Soft"). It does
    // NOT fall through to the legacy border_radius migration, which is correct:
    // the key is present, so this is a new-format theme with one unreadable field.
    if (json.contains("border_radius_size")) {
        theme.properties.border_radius_size =
            std::clamp(helix::json_util::safe_int(json, "border_radius_size", 3), 0,
                       helix::BorderRadiusSizes::count() - 1);
    } else {
        int raw = helix::json_util::safe_int(json, "border_radius", 12);
        theme.properties.border_radius_size = helix::BorderRadiusSizes::nearest_size_index(raw);
        spdlog::info("[ThemeLoader] Migrated border_radius={} -> border_radius_size={} ({})", raw,
                     theme.properties.border_radius_size,
                     helix::BorderRadiusSizes::name(theme.properties.border_radius_size));
    }
    theme.properties.border_width = helix::json_util::safe_int(json, "border_width", 1);
    theme.properties.border_opacity = helix::json_util::safe_int(json, "border_opacity", 40);
    theme.properties.shadow_intensity = helix::json_util::safe_int(json, "shadow_intensity", 0);
    theme.properties.shadow_opa = helix::json_util::safe_int(json, "shadow_opa", 0);
    theme.properties.shadow_offset_y = helix::json_util::safe_int(json, "shadow_offset_y", 2);
    theme.properties.handle_style = helix::json_util::safe_string(json, "handle_style", "round");
    theme.properties.handle_color = helix::json_util::safe_string(json, "handle_color", "primary");
    theme.properties.widget_spacing = std::clamp(
        helix::json_util::safe_int(json, "widget_spacing", 0), 0, helix::kMaxWidgetSpacing);
    // Anything but "separate", a missing key included, is the fused card.
    theme.properties.card_style =
        helix::json_util::safe_string(json, "card_style", "fused") == "separate"
            ? helix::CardStyle::Separate
            : helix::CardStyle::Fused;
    theme.properties.button_style = helix::button_style_from_keyword(
        helix::json_util::safe_string(json, "button_style", "solid"));
    theme.properties.progress_style = helix::progress_style_from_keyword(
        helix::json_util::safe_string(json, "progress_style", "sweep"));
    theme.properties.background_style = helix::background_style_from_keyword(
        helix::json_util::safe_string(json, "background_style", "plain"));
    theme.properties.card_corners = helix::card_corners_from_keyword(
        helix::json_util::safe_string(json, "card_corners", "plain"));
    theme.properties.small_text = helix::small_text_from_keyword(
        helix::json_util::safe_string(json, "small_text", "standard"));
    if (json.contains("button_radius_size")) {
        theme.properties.button_radius_size =
            std::clamp(helix::json_util::safe_int(json, "button_radius_size",
                                                  theme.properties.border_radius_size),
                       0, helix::BorderRadiusSizes::count() - 1);
    }

    return theme;
}

ThemeData load_theme_from_file(const std::string& filepath_or_name) {
    std::string filepath = filepath_or_name;
    std::string filename;

    if (filepath_or_name.find('/') == std::string::npos) {
        std::string themes_dir = get_themes_directory();
        std::string defaults_dir = get_default_themes_directory();

        std::string name_with_ext = filepath_or_name;
        if (name_with_ext.size() < 5 || name_with_ext.substr(name_with_ext.size() - 5) != ".json") {
            name_with_ext += ".json";
        }

        // Check user themes directory first
        std::string user_path = themes_dir + "/" + name_with_ext;
        struct stat st;
        if (stat(user_path.c_str(), &st) == 0) {
            filepath = user_path;
            spdlog::debug("[ThemeLoader] Loading user theme from {}", filepath);
        } else {
            std::string defaults_path = defaults_dir + "/" + name_with_ext;
            if (stat(defaults_path.c_str(), &st) == 0) {
                filepath = defaults_path;
                spdlog::debug("[ThemeLoader] Loading default theme from {}", filepath);
            } else {
                spdlog::error("[ThemeLoader] Theme '{}' not found in themes or defaults",
                              filepath_or_name);
                return {};
            }
        }
    }

    auto buffer = tio::read_file(filepath);
    if (!buffer) {
        spdlog::error("[ThemeLoader] Failed to open {}", filepath);
        return {};
    }

    filename = filepath;
    size_t slash = filepath.rfind('/');
    if (slash != std::string::npos) {
        filename = filepath.substr(slash + 1);
    }

    return parse_theme_json(*buffer, filename);
}

/**
 * @brief Helper to serialize a ModePalette to JSON
 */
static nlohmann::json serialize_mode_palette(const ModePalette& palette) {
    nlohmann::json result;
    auto& names = ModePalette::color_names();
    for (size_t i = 0; i < 16; ++i) {
        result[names[i]] = palette.at(i);
    }
    for (size_t i = 0; i < palette.temps.size(); ++i) {
        if (!palette.temps[i].empty()) {
            result[ModePalette::temp_color_names()[i]] = palette.temps[i];
        }
    }
    return result;
}

nlohmann::json theme_to_json(const ThemeData& theme) {
    nlohmann::json json;

    json["name"] = theme.name;

    if (theme.dark.is_valid()) {
        json["dark"] = serialize_mode_palette(theme.dark);
    }
    if (theme.light.is_valid()) {
        json["light"] = serialize_mode_palette(theme.light);
    }

    json["border_radius_size"] = theme.properties.border_radius_size;
    json["border_width"] = theme.properties.border_width;
    json["border_opacity"] = theme.properties.border_opacity;
    json["shadow_intensity"] = theme.properties.shadow_intensity;
    json["shadow_opa"] = theme.properties.shadow_opa;
    json["shadow_offset_y"] = theme.properties.shadow_offset_y;
    json["handle_style"] = theme.properties.handle_style;
    json["handle_color"] = theme.properties.handle_color;
    json["widget_spacing"] = theme.properties.widget_spacing;
    json["card_style"] =
        theme.properties.card_style == helix::CardStyle::Separate ? "separate" : "fused";
    json["button_style"] = helix::button_style_keyword(theme.properties.button_style);
    json["progress_style"] = helix::progress_style_keyword(theme.properties.progress_style);
    json["background_style"] = helix::background_style_keyword(theme.properties.background_style);
    json["card_corners"] = helix::card_corners_keyword(theme.properties.card_corners);
    json["small_text"] = helix::small_text_keyword(theme.properties.small_text);
    if (theme.properties.button_radius_size) {
        json["button_radius_size"] = *theme.properties.button_radius_size;
    }
    return json;
}

bool save_theme_to_file(const ThemeData& theme, const std::string& filepath) {
    const nlohmann::json json = theme_to_json(theme);

    // Ensure parent directory exists — writable config dir may not yet have
    // a themes/ subdir on a fresh HELIX_CONFIG_DIR baseline.
    {
        std::string parent{hfs::parent_path(filepath)};
        if (!parent.empty()) {
            hfs::create_directories(parent);
        }
    }

    // Write with pretty formatting
    // Whole or not at all: a theme file cut short by a crash or a full disk is not a theme.
    if (!tio::write_file_atomic(filepath, helix::json_util::safe_dump(json, 2))) {
        spdlog::error("[ThemeLoader] Failed to write {}", filepath);
        return false;
    }

    return true;
}

std::string get_themes_directory() {
    return writable_path("themes");
}

std::string get_default_themes_directory() {
#if defined(HELIX_PLATFORM_ESP32)
    // Firmware: read-only theme defaults ship in the packed /assets container.
    // The staged tree keeps the SAME layout as desktop's data dir — config lives
    // under assets/config/ — and asset_root is the "/assets" mount, so the full
    // path is /assets/assets/config/themes/defaults (the doubled "assets" is
    // mount-point + staged dir, NOT a typo). The relpath here must match desktop's
    // "assets/config/themes/defaults"; dropping the leading "assets/" points one
    // level short (/assets/config/...), finds no JSON, and silently falls back to
    // the compiled-in HelixScreen palette.
    return asset_path("assets/config/themes/defaults");
#else
    return get_data_dir() + "/assets/config/themes/defaults";
#endif
}

bool has_default_theme(const std::string& filename) {
    std::string defaults_dir = get_default_themes_directory();

    std::string name_with_ext = filename;
    if (name_with_ext.size() < 5 || name_with_ext.substr(name_with_ext.size() - 5) != ".json") {
        name_with_ext += ".json";
    }

    std::string defaults_path = defaults_dir + "/" + name_with_ext;
    struct stat st;
    return stat(defaults_path.c_str(), &st) == 0;
}

std::optional<ThemeData> reset_theme_to_default(const std::string& filename) {
    if (!has_default_theme(filename)) {
        spdlog::debug("[ThemeLoader] No default theme for '{}', cannot reset", filename);
        return std::nullopt;
    }

    std::string themes_dir = get_themes_directory();
    std::string defaults_dir = get_default_themes_directory();

    std::string name_with_ext = filename;
    if (name_with_ext.size() < 5 || name_with_ext.substr(name_with_ext.size() - 5) != ".json") {
        name_with_ext += ".json";
    }

    std::string user_path = themes_dir + "/" + name_with_ext;
    struct stat st;
    if (stat(user_path.c_str(), &st) == 0) {
        if (std::remove(user_path.c_str()) != 0) {
            spdlog::error("[ThemeLoader] Failed to delete user theme override: {}", user_path);
            return std::nullopt;
        }
        spdlog::info("[ThemeLoader] Deleted user theme override: {}", user_path);
    }

    std::string defaults_path = defaults_dir + "/" + name_with_ext;
    return load_theme_from_file(defaults_path);
}

namespace {

// SHA-256 of every config/themes/nord.json a release put into the user layer.
// Those bytes are nobody's edit; the file only shadows the shipped default.
constexpr std::array<std::string_view, 10> kShippedNordOverrides = {
    "225cbd74a58793f15b8dc01b8ce7aa239c1dbf03a61f411249c2559f71670124",
    "42474ef18f9c606e77a7622ca4bec346da0bb54c3d48db76e76226dfd7a3692b",
    "535124b7c2fe3e9bd727a0de79c0686a1a50f7a14f830248ed1cf2a4c9f6c1c7",
    "5cdcaf9183a42d09b3c7a13e284fa45836b8d8e2856a6967395e579861286205",
    "66a0a1be7501cc3f9a17ef18a66f23b27a5f610dc398768e4ea4bb33df80c4f1",
    "af4568955c4016a47697b92010fc7de578a9d06dacfd86e928cbb5840b2d0e40",
    "e47e13c0fe7655a322838f31d2edf1f881b11e90431d5ce298f59834a23622d6",
    "e75c2cea3c64e89b4b1e0aad661e9129eff3a19d7cc9343c793fbbb2fe5379f5",
    "eb7350023524381332fabcd05756ad4fed4ed0c9f41f7f74e4b31833210de1cb",
    "f03ddc8bd9494f56a91ea51d8358addd675b2c96d4008672037289f3c4bccbbe",
};

} // namespace

bool remove_shipped_theme_override(const std::string& themes_dir) {
    const std::string path = themes_dir + "/nord.json";
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        return false;
    }
    const std::string digest = compute_file_sha256(path);
    if (std::find(kShippedNordOverrides.begin(), kShippedNordOverrides.end(), digest) ==
        kShippedNordOverrides.end()) {
        return false;
    }
    if (std::remove(path.c_str()) != 0) {
        spdlog::warn("[ThemeLoader] Failed to remove shipped theme copy {}: {}", path,
                     strerror(errno));
        return false;
    }
    spdlog::info("[ThemeLoader] Removed shipped copy {} so the default Nord applies", path);
    return true;
}

bool ensure_themes_directory(const std::string& themes_dir) {
    struct stat st;

    // First ensure parent config directory exists. Use the writable config dir
    // (honors $HELIX_CONFIG_DIR — e.g. /config on ESP32) rather than a literal
    // relative "config", which fails when the CWD isn't the config root.
    std::string config_dir = get_user_config_dir();
    if (stat(config_dir.c_str(), &st) != 0) {
        if (mkdir(config_dir.c_str(), 0750) != 0) {
            spdlog::error("[ThemeLoader] Failed to create config directory {}: {}", config_dir,
                          strerror(errno));
            return false;
        }
        spdlog::info("[ThemeLoader] Created config directory: {}", config_dir);
    }

    if (stat(themes_dir.c_str(), &st) != 0) {
        if (mkdir(themes_dir.c_str(), 0750) != 0) {
            spdlog::error("[ThemeLoader] Failed to create themes directory {}: {}", themes_dir,
                          strerror(errno));
            return false;
        }
        spdlog::info("[ThemeLoader] Created themes directory: {}", themes_dir);
    }

    // No theme file is seeded here. Shipped themes are read from the defaults
    // directory, which discover_themes() scans alongside this one; a file written
    // here would be a user override and would shadow the shipped theme of the
    // same name forever, freezing it at the version current when it was written.
    remove_shipped_theme_override(themes_dir);

    return true;
}

std::vector<ThemeInfo> discover_themes(const std::string& themes_dir) {
    std::vector<ThemeInfo> themes;
    std::set<std::string> seen_filenames;

    auto scan_directory = [&](const std::string& dir_path, bool is_defaults) {
        DIR* dir = opendir(dir_path.c_str());
        if (!dir) {
            if (!is_defaults) {
                // User themes dir not existing is fine
                spdlog::debug("[ThemeLoader] Themes directory doesn't exist yet: {}", dir_path);
            }
            return;
        }

        struct dirent* entry;
        while ((entry = readdir(dir)) != nullptr) {
            std::string filename = entry->d_name;

            if (filename.size() <= 5 || filename.substr(filename.size() - 5) != ".json") {
                continue;
            }

            if (filename[0] == '.') {
                continue;
            }

            std::string base_name = filename.substr(0, filename.size() - 5); // Remove .json

            // Skip if we've already seen this theme (user overrides take precedence)
            if (seen_filenames.count(base_name) > 0) {
                continue;
            }

            std::string filepath = dir_path + "/" + filename;
            auto theme = load_theme_from_file(filepath);

            if (theme.is_valid()) {
                ThemeInfo info;
                info.filename = base_name;
                info.display_name = theme.name;
                themes.push_back(info);
                seen_filenames.insert(base_name);
            }
        }

        closedir(dir);
    };

    // First scan user themes directory (takes precedence)
    scan_directory(themes_dir, false);

    std::string defaults_dir = get_default_themes_directory();
    scan_directory(defaults_dir, true);

    helix::sort_small(themes.begin(), themes.end(), [](const ThemeInfo& a, const ThemeInfo& b) {
        return a.display_name < b.display_name;
    });

    spdlog::debug("[ThemeLoader] Discovered {} themes (user + defaults)", themes.size());
    return themes;
}

} // namespace helix
