// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "plugin_host_api.h"

namespace helix::plugin {

namespace {

PluginHostApi* g_live = nullptr;

} // namespace

PluginHostApi* PluginHostApi::live() {
    return g_live;
}

void PluginHostApi::set_live(PluginHostApi* host) {
    g_live = host;
}

} // namespace helix::plugin
