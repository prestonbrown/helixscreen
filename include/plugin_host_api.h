// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"
#include "plugin_menu.h"

#include <string>
#include <string_view>
#include <vector>

namespace helix::plugin {

/// What code below the UI asks of the plugin host: rescan named plugins and
/// reach their menu items. The UI's PluginHost implements it, so the directory
/// watcher, the sync driver and plugin_menu depend on this interface rather
/// than on the host. Main thread only.
class PluginHostApi {
  public:
    virtual ~PluginHostApi() = default;

    /// Reloads, adds or removes only the named plugins (PluginHost::rescan).
    virtual void rescan(const std::vector<std::string>& ids) = 0;
    /// plugin_menu::any_declared over the loaded, unfaulted plugins.
    virtual bool menu_declared(MenuKind kind, std::string_view plugin_id) const = 0;
    /// plugin_menu::resolve: runs each item's check, applies plugin_menu::row_cap.
    virtual std::vector<plugin_menu::Entry>
    resolve_menu(MenuKind kind, const nlohmann::json& context, std::string_view only_plugin) = 0;
    /// plugin_menu::activate: runs the item's handler when `e.gen` is still loaded.
    virtual void activate_menu(const plugin_menu::Entry& e, const nlohmann::json& context) = 0;

    /// The host the app runs, or nullptr.
    static PluginHostApi* live();

  protected:
    /// The running host registers itself on construction and clears itself on
    /// destruction; `host` null clears. Only PluginHost registers, which is what
    /// lets PluginHost::live() hand back its own type.
    static void set_live(PluginHostApi* host);
};

} // namespace helix::plugin
