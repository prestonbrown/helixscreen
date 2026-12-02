// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
#include "remote_screen_http_server.h"

#include <functional>
#include <optional>
#include <string>
#include <vector>

/// Web Setup's theme editor (docs/devel/WEB_SETUP.md,
/// "Themes"): every theme in the theme file format, saved through the functions the
/// screen's theme editor saves with, so the browser's export and import are theme files.
namespace helix::web_setup {

/// The most characters a theme name may have.
inline constexpr size_t kMaxThemeNameChars = 48;

/// The least contrast a text role keeps against a surface it sits on (WCAG's large-text
/// floor) in a theme a browser saves. The screen's editor shows its result live; a browser
/// save applies unseen, and an unreadable screen is recovered only over SSH.
inline constexpr double kMinTextContrast = 3.0;

/// The first pair of @p theme (file format), as "dark text on card_bg", whose text or
/// text_muted is under kMinTextContrast against screen_bg, overlay_bg, card_bg or
/// elevated_bg, counting only pairs no theme in @p unchanged_from has with the same two
/// colors in the same mode. nullopt when none.
std::optional<std::string> unreadable_text_pair(const nlohmann::json& theme,
                                                const std::vector<nlohmann::json>& unchanged_from);

/**
 * @brief The theme routes, run on the UI thread (same handoff as the other routes).
 *
 * A theme from the browser is rebuilt from the file format's known fields, every field
 * checked (both palettes complete `#RRGGBB`, the editor's properties inside its sliders'
 * bounds) before anything is written. One-deep revert of the file the last save wrote and
 * of the active theme, restored exactly.
 */
class ThemesEndpoint {
  public:
    struct Env {
        /// The XML of a component stem (the editor's property sliders).
        std::function<std::optional<std::string>(const std::string& stem)> read_xml;
        /// The screen's language for an English string.
        std::function<std::string(const std::string&)> translate;
        /// The on-screen theme editor is open: a browser save would be overwritten by it.
        std::function<bool()> editing;
        /// Puts a theme file back as a revert does (restore_theme_file); unset, that.
        std::function<bool(const std::string& path, const std::optional<std::string>& before)>
            restore;
    };

    /// Writes @p before to @p path whole, or removes the file when @p before is nullopt;
    /// false when the file could not be put back.
    static bool restore_theme_file(const std::string& path,
                                   const std::optional<std::string>& before);

    explicit ThemesEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return revert_.has_value();
    }
    /// Drops the pending revert: the server stopped, or every paired browser was forgotten.
    void forget_revert() {
        revert_.reset();
    }

  private:
    SetupReply get_themes() const;
    SetupReply save(const std::string& body);
    SetupReply revert();

    struct Revert {
        std::string filename;              ///< The user theme file the save wrote
        std::optional<std::string> before; ///< Its bytes before, nullopt when it was new
        std::string active;                ///< The active theme before
        std::string written;               ///< The file's bytes as the save left them
    };

    Env env_;
    std::optional<Revert> revert_;
};

/// The endpoint's Env in the app: files from the asset root, lv_tr, the editor overlay.
ThemesEndpoint::Env app_themes_env();

} // namespace helix::web_setup
