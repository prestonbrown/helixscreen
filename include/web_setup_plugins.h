// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <functional>
#include <string>

/// Web Setup's plugin routes (docs/devel/plans/2026-12-01-web-setup-phase4-design.md, slice 2).
namespace helix::plugin {
class PluginHost;
}

namespace helix::web_setup {

/**
 * @brief List, enable, disable and configure Lua plugins, and read their output
 *
 * Every action calls what Settings > Plugins calls: PluginHost::enable_plan decides
 * what turning one on takes, enable()/disable() do it, and set_setting() writes a value
 * through the plugin's own declaration. UI thread, like PluginHost. Without plugin
 * support in the build, GET answers `{"available": false}` and the rest 404.
 */
class PluginsEndpoint {
  public:
    struct Env {
        /// The app's plugin host, or null when none is running. UI thread.
        std::function<plugin::PluginHost*()> host;
        /// The newest @p lines lines this process logged, unredacted. Download worker.
        std::function<std::string(int lines)> ring_tail;
        /// Redacts one log line. Download worker.
        std::function<std::string(const std::string& line)> redact_line;
    };

    explicit PluginsEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body, const std::string& query);

  private:
    Env env_;
};

/// The newest @p max_lines lines of @p log tagged `[plugin <id>]`, each through @p redact.
std::string plugin_log_lines(const std::string& log, const std::string& id, int max_lines,
                             const std::function<std::string(const std::string&)>& redact);

/// The endpoint's Env in the app: PluginHost::live(), the log ring, the bundle's redaction.
PluginsEndpoint::Env app_plugins_env();

} // namespace helix::web_setup
