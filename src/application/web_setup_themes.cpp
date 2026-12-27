// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_themes.h"

#include "ui_theme_editor_overlay.h"

#include "border_radius_sizes.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "display_settings_manager.h"
#include "helix_fs.h"
#include "json_utils.h"
#include "theme_loader.h"
#include "theme_manager.h"
#include "web_setup_settings.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <vector>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

/// The editor's property sliders, by row (theme_editor_overlay.xml), and the theme file key
/// each edits. The XML gives their labels and bounds.
const std::vector<std::pair<const char*, const char*>> kPropertyRows = {
    {"row_border_radius", "border_radius_size"}, {"row_border_width", "border_width"},
    {"row_border_opacity", "border_opacity"},    {"row_shadow_intensity", "shadow_intensity"},
    {"row_widget_spacing", "widget_spacing"},
};
constexpr const char* kEditorPage = "theme_editor_overlay";

/// Bounds for the file's properties the editor has no slider for: the ranges the
/// renderer reads them in (`shadow_opa` an LVGL opacity, the offset a few pixels).
constexpr int kMaxShadowOpa = 255;
constexpr int kMaxShadowOffset = 64;
constexpr size_t kMaxKeywordChars = 16;

SetupReply json_reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

struct Bound {
    std::string label, description;
    int min = 0, max = 0;
};

/// The editor's property sliders as its XML declares them, keyed by theme file key.
std::map<std::string, Bound> property_bounds(const ThemesEndpoint::Env& env) {
    std::map<std::string, Bound> out;
    for (const XmlSettingRow& row : scan_page_rows(env.read_xml, kEditorPage)) {
        const auto key = std::find_if(kPropertyRows.begin(), kPropertyRows.end(),
                                      [&row](const auto& p) { return row.row == p.first; });
        if (key == kPropertyRows.end()) {
            continue;
        }
        const auto min = text_io::parse_int<int>(row.min);
        const auto max = text_io::parse_int<int>(row.max);
        if (!min || !max || *min > *max) {
            spdlog::warn("[WebSetup] Theme property row {} has no usable bounds", row.row);
            continue;
        }
        out[key->second] = {row.label, row.description, *min, *max};
    }
    return out;
}

bool is_hex_color(const nlohmann::json& v) {
    const std::string s = json_util::read_scalar<std::string>(v).value_or("");
    return s.size() == 7 && s[0] == '#' && std::all_of(s.begin() + 1, s.end(), [](char c) {
               return std::isxdigit(static_cast<unsigned char>(c));
           });
}

bool is_keyword(const nlohmann::json& v) {
    const std::string s = json_util::read_scalar<std::string>(v).value_or("");
    return !s.empty() && s.size() <= kMaxKeywordChars &&
           std::all_of(s.begin(), s.end(),
                       [](char c) { return (c >= 'a' && c <= 'z') || c == '_'; });
}

/// A theme from the browser, rebuilt in the file format from its known fields only;
/// nullopt with @p why when a field is missing or out of bounds.
std::optional<nlohmann::json> rebuild_theme(const nlohmann::json& t,
                                            const std::map<std::string, Bound>& bounds,
                                            std::string& why) {
    if (!t.is_object()) {
        why = "theme needs to be an object";
        return std::nullopt;
    }
    nlohmann::json out = nlohmann::json::object();
    const auto name = json_util::read_field<std::string>(t, "name");
    if (!name) {
        why = "theme needs a name";
        return std::nullopt;
    }
    const std::string& n = *name;
    if (!is_display_name(n, kMaxThemeNameChars)) {
        why = "theme name needs 1 to " + std::to_string(kMaxThemeNameChars) +
              " characters, none of them control or direction characters";
        return std::nullopt;
    }
    out["name"] = n;

    bool any_mode = false;
    for (const char* mode : {"dark", "light"}) {
        const auto p = t.find(mode);
        if (p == t.end() || p->is_null()) {
            continue;
        }
        if (!p->is_object()) {
            why = std::string(mode) + " needs to be an object";
            return std::nullopt;
        }
        nlohmann::json palette = nlohmann::json::object();
        for (const char* token : ModePalette::color_names()) {
            const auto c = p->find(token);
            if (c == p->end() || !is_hex_color(*c)) {
                why = std::string(mode) + "." + token + " needs a #RRGGBB color";
                return std::nullopt;
            }
            palette[token] = *c;
        }
        for (const char* token : ModePalette::temp_color_names()) {
            const auto c = p->find(token);
            if (c == p->end()) {
                continue; // the stock color
            }
            if (!is_hex_color(*c)) {
                why = std::string(mode) + "." + token + " needs a #RRGGBB color";
                return std::nullopt;
            }
            palette[token] = *c;
        }
        out[mode] = std::move(palette);
        any_mode = true;
    }
    if (!any_mode) {
        why = "theme needs a dark or a light palette";
        return std::nullopt;
    }

    auto int_in = [&t, &out, &why](const std::string& key, int lo, int hi) {
        const nlohmann::json* f = json_util::find_member(t, key);
        if (!f) {
            return true; // the file format's default
        }
        const auto v =
            f->is_number_integer() ? json_util::read_scalar<long long>(*f) : std::nullopt;
        if (!v || *v < lo || *v > hi) {
            why =
                key + " needs an integer from " + std::to_string(lo) + " to " + std::to_string(hi);
            return false;
        }
        out[key] = static_cast<int>(*v);
        return true;
    };
    for (const auto& [key, b] : bounds) {
        if (!int_in(key, b.min, b.max)) {
            return std::nullopt;
        }
    }
    if (!int_in("shadow_opa", 0, kMaxShadowOpa) ||
        !int_in("shadow_offset_y", -kMaxShadowOffset, kMaxShadowOffset) ||
        !int_in("button_radius_size", 0, BorderRadiusSizes::count() - 1)) {
        return std::nullopt;
    }
    for (const char* key : {"handle_style", "handle_color", "card_style", "button_style",
                            "progress_style", "background_style", "card_corners", "small_text"}) {
        const auto v = t.find(key);
        if (v == t.end()) {
            continue;
        }
        if (!is_keyword(*v)) {
            why = std::string(key) + " needs a lower-case word";
            return std::nullopt;
        }
        out[key] = *v;
    }
    return out;
}

} // namespace

std::optional<std::string> unreadable_text_pair(const nlohmann::json& theme,
                                                const std::vector<nlohmann::json>& unchanged_from) {
    for (const char* mode : {"dark", "light"}) {
        const nlohmann::json* p = json_util::find_member(theme, mode);
        if (!p) {
            continue;
        }
        const auto color = [](const nlohmann::json& palette, const char* role) {
            return json_util::safe_string(palette, role);
        };
        for (const char* fg : {"text", "text_muted"}) {
            for (const char* bg : {"screen_bg", "overlay_bg", "card_bg", "elevated_bg"}) {
                const std::string f = color(*p, fg);
                const std::string b = color(*p, bg);
                // A pair the edit did not change is never refused: shipped themes keep
                // their own choices.
                // Compared as colors, not text: "#1a1b26" and "#1A1B26" are one color.
                const auto same = [](const std::string& x, const std::string& y) {
                    return lv_color_to_u32(theme_manager_parse_hex_color(x.c_str())) ==
                           lv_color_to_u32(theme_manager_parse_hex_color(y.c_str()));
                };
                const bool unchanged = std::any_of(
                    unchanged_from.begin(), unchanged_from.end(), [&](const nlohmann::json& base) {
                        const nlohmann::json* bp = json_util::find_member(base, mode);
                        return bp && same(color(*bp, fg), f) && same(color(*bp, bg), b);
                    });
                if (unchanged) {
                    continue;
                }
                const double ratio = contrast_ratio(theme_manager_parse_hex_color(f.c_str()),
                                                    theme_manager_parse_hex_color(b.c_str()));
                if (ratio < kMinTextContrast) {
                    return std::string(mode) + " " + fg + " on " + bg;
                }
            }
        }
    }
    return std::nullopt;
}

ThemesEndpoint::ThemesEndpoint(Env env) : env_(std::move(env)) {}

SetupReply ThemesEndpoint::handle(SetupRoute route, const std::string& body) {
    switch (route) {
    case SetupRoute::GetThemes:
        return get_themes();
    case SetupRoute::SaveTheme:
        return save(body);
    case SetupRoute::RevertTheme:
        return revert();
    default:
        return {404, {}};
    }
}

SetupReply ThemesEndpoint::get_themes() const {
    const std::string dir = get_themes_directory();
    nlohmann::json themes = nlohmann::json::array();
    for (const ThemeInfo& info : discover_themes(dir)) {
        const ThemeData data = load_theme_from_file(info.filename);
        if (!data.is_valid()) {
            continue;
        }
        themes.push_back({{"filename", info.filename},
                          {"shipped", has_default_theme(info.filename)},
                          {"user_file", fs::exists(dir + "/" + info.filename + ".json")},
                          {"theme", theme_to_json(data)}});
    }
    nlohmann::json tokens = nlohmann::json::array();
    const auto& names = ModePalette::color_names();
    for (size_t i = 0; i < names.size(); ++i) {
        tokens.push_back(
            {{"key", names[i]}, {"label", env_.translate(settings::theme_role_label(i))}});
    }
    nlohmann::json properties = nlohmann::json::array();
    // In the editor's order.
    const auto bounds = property_bounds(env_);
    for (const auto& [row, key] : kPropertyRows) {
        const auto b = bounds.find(key);
        if (b == bounds.end()) {
            continue;
        }
        properties.push_back(
            {{"key", key},
             {"label", env_.translate(b->second.label)},
             {"description", b->second.description.empty() ? std::string()
                                                           : env_.translate(b->second.description)},
             {"min", b->second.min},
             {"max", b->second.max}});
    }
    return json_reply(200, {{"title", env_.translate("Edit Theme Colors")},
                            {"max_name", kMaxThemeNameChars},
                            {"themes", std::move(themes)},
                            {"active", DisplaySettingsManager::instance().get_theme_name()},
                            {"dark_mode", theme_manager_is_dark_mode()},
                            {"tokens", std::move(tokens)},
                            {"properties", std::move(properties)},
                            {"editing", env_.editing && env_.editing()},
                            {"can_revert", can_revert()}});
}

SetupReply ThemesEndpoint::save(const std::string& body) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        return json_reply(400, {{"error", "body needs to be an object"}});
    }
    if (env_.editing && env_.editing()) {
        return json_reply(409, {{"reason", "editing"}});
    }
    std::string why;
    const auto theme_it = j.find("theme");
    const auto rebuilt = theme_it == j.end() ? std::optional<nlohmann::json>()
                                             : rebuild_theme(*theme_it, property_bounds(env_), why);
    if (!rebuilt) {
        return json_reply(400, {{"error", why.empty() ? "body needs a theme" : why}});
    }

    const std::string dir = get_themes_directory();
    const auto listed_themes = discover_themes(dir);
    // What the edit started from (the theme the page opened), else any theme the device
    // has: an import of a file exported from one keeps that theme's pairs.
    std::vector<nlohmann::json> bases;
    const auto base_name = json_util::read_field<std::string>(j, "base");
    for (const ThemeInfo& info : listed_themes) {
        if (!base_name || *base_name == info.filename) {
            bases.push_back(theme_to_json(load_theme_from_file(info.filename)));
        }
    }
    if (const auto pair = unreadable_text_pair(*rebuilt, bases)) {
        return json_reply(
            400, {{"error", *pair + ": text under " + json_util::safe_dump(kMinTextContrast) +
                                ":1 contrast cannot be read"}});
    }
    std::string filename;
    const nlohmann::json* target = json_util::find_member(j, "filename");
    if (target && !target->is_null()) {
        // Over an existing theme, as the editor's Save: only a name the device lists.
        const auto wanted = json_util::read_scalar<std::string>(*target);
        const auto& themes = listed_themes;
        const bool listed =
            wanted && std::any_of(themes.begin(), themes.end(),
                                  [&wanted](const ThemeInfo& t) { return t.filename == *wanted; });
        if (!listed) {
            return json_reply(400, {{"error", "not a theme on this screen"}});
        }
        filename = *wanted;
    } else {
        // A new theme, as the editor's Save As: named from the theme's own name.
        filename = settings::new_theme_filename(json_util::safe_string(*rebuilt, "name"), dir);
    }

    ThemeData theme = parse_theme_json(json_util::safe_dump(*rebuilt), filename);
    theme.filename = filename;
    if (!theme.is_valid()) {
        return json_reply(400, {{"error", "not a usable theme"}});
    }

    const std::string path = dir + "/" + filename + ".json";
    Revert before{filename, std::nullopt, DisplaySettingsManager::instance().get_theme_name(), {}};
    if (fs::exists(path)) {
        // A file there that cannot be read cannot be put back: write nothing over it.
        before.before = text_io::read_file(path);
        if (!before.before) {
            return json_reply(500, {{"error", "the theme file there could not be read"}});
        }
    }
    if (!settings::save_and_apply_theme(theme)) {
        return json_reply(500, {{"error", "the theme file could not be written"}});
    }
    // What this save left, so a revert can tell when the screen has changed it since.
    before.written = text_io::read_file(path).value_or("");
    revert_ = std::move(before);
    spdlog::info("[WebSetup] Theme {} saved from the browser", filename);
    return json_reply(
        200, {{"filename", filename}, {"theme", theme_to_json(theme)}, {"active", filename}});
}

SetupReply ThemesEndpoint::revert() {
    if (!revert_) {
        return json_reply(404, {{"reason", "nothing_to_revert"}});
    }
    if (env_.editing && env_.editing()) {
        return json_reply(409, {{"reason", "editing"}});
    }
    const std::string path = get_themes_directory() + "/" + revert_->filename + ".json";
    // A save or a theme change on the screen since then is newer than this revert.
    if (text_io::read_file(path).value_or("") != revert_->written ||
        DisplaySettingsManager::instance().get_theme_name() != revert_->filename) {
        revert_.reset();
        return json_reply(409, {{"reason", "changed_on_screen"}});
    }
    const bool restored = env_.restore ? env_.restore(path, revert_->before)
                                       : restore_theme_file(path, revert_->before);
    if (!restored) {
        // Kept: the next try may succeed.
        spdlog::warn("[WebSetup] Theme revert could not restore {}", path);
        return json_reply(500, {{"error", "the theme file could not be restored"}});
    }
    const Revert r = std::move(*revert_);
    revert_.reset();
    ThemeData active = load_theme_from_file(r.active);
    if (!active.is_valid()) {
        active = load_theme_from_file(kDefaultTheme);
    }
    settings::apply_as_active_theme(active);
    spdlog::info("[WebSetup] Theme {} reverted from the browser", r.filename);
    return json_reply(200, {{"active", active.filename}});
}

bool ThemesEndpoint::restore_theme_file(const std::string& path,
                                        const std::optional<std::string>& before) {
    return before ? text_io::write_file_atomic(path, *before)
                  : (!fs::exists(path) || fs::remove(path));
}

ThemesEndpoint::Env app_themes_env() {
    ThemesEndpoint::Env env;
    env.read_xml = read_ui_xml;
    env.translate = [](const std::string& s) { return std::string(lv_tr(s.c_str())); };
    env.editing = [] { return get_theme_editor_overlay().is_visible(); };
    return env;
}

} // namespace helix::web_setup
