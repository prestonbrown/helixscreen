// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
#include "remote_screen_http_server.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

/// Web Setup's icon routes, the Files tab's custom icons
/// (docs/devel/WEB_SETUP.md, "Custom icons"; prestonbrown/helixscreen#939).
namespace helix::web_setup {

/**
 * @brief List, upload, download and delete the user's icons, and revert the last change
 *
 * The folder is the one the device's pickers read (`helix::writable_path("icons")`). An
 * upload is checked and converted in full before it is moved into place, never replaces
 * a file, and is refused for a name the folder already has. A delete is refused while a
 * tile on any printer shows the icon. handle() runs on the UI thread.
 */
class IconsEndpoint {
  public:
    struct Env {
        std::string icons_dir;
        std::string cache_dir;
        /// Free bytes on the disk holding a directory.
        std::function<uint64_t(const std::string& dir)> free_bytes;
        /// The tiles that show `custom:<name>`, on any printer, each as "Printer: Tile".
        /// UI thread.
        std::function<std::vector<std::string>(const std::string& name)> used_by;
        /// The folder changed (an upload landed, an icon was deleted or restored). Any
        /// thread.
        std::function<void()> icons_changed;
    };

    explicit IconsEndpoint(Env env);

    /// For UploadIcon, @p body is the request's Content-Length.
    SetupReply handle(SetupRoute route, const std::string& body, const std::string& query);

    /// Drops the pending revert (server stopped, browsers forgotten).
    void forget();

  private:
    struct Last;
    SetupReply upload(const std::string& length, const std::string& query);
    SetupReply remove(const std::string& body);
    SetupReply revert();
    Env env_;
    /// The last upload or delete, shared with an upload that finishes on the server's
    /// event loop.
    std::shared_ptr<Last> last_;
};

/// The ids of the widgets in one printer's `panel_widgets` settings whose config shows
/// icon @p source, in layout order.
std::vector<std::string> widgets_showing(const nlohmann::json& panel_widgets,
                                         const std::string& source);

/// The endpoint's Env in the app: the icon folder and cache, the widgets of every
/// printer's layouts, and the pickers' refresh.
IconsEndpoint::Env app_icons_env();

} // namespace helix::web_setup
