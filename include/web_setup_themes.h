// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <functional>
#include <optional>
#include <string>

/// Web Setup's theme editor (docs/devel/plans/2026-12-01-web-setup-phase3-design.md,
/// "Slice 3"): every theme in the theme file format, saved through the functions the
/// screen's theme editor saves with, so the browser's export and import are theme files.
namespace helix::web_setup {

/// The most characters a theme name may have.
inline constexpr size_t kMaxThemeNameChars = 48;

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
    };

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
