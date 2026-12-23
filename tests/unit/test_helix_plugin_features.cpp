// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_plugin_overview_overlay.h"

#include "helix_plugin_features.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::plugin_overview_row;

TEST_CASE("an overview row groups by status and gives only an unavailable feature a reason",
          "[plugin_feature]") {
    PluginFeatureMap features;
    auto entry = [](bool available, bool enabled, std::string reason) {
        PluginFeatureEntry e;
        e.version = 1;
        e.available = available;
        e.enabled = enabled;
        e.reason = std::move(reason);
        return e;
    };
    features["photos"] = entry(false, false, "snapshot_unreachable: /webcam/?action=snapshot");
    features["plr"] = entry(false, false, "not_listed");
    features["print_hooks"] = entry(true, false, "");
    features["file_analysis"] = entry(true, true, "");
    features["mystery"] = entry(false, false, "");

    const std::vector<PluginFeatureLine> lines = plugin_feature_lines(features);
    auto row = [&](const std::string& name) {
        const auto it = std::find_if(lines.begin(), lines.end(),
                                     [&](const PluginFeatureLine& l) { return l.name == name; });
        REQUIRE(it != lines.end());
        return plugin_overview_row(*it);
    };

    CHECK(row("photos").status == PluginFeatureStatus::Unavailable);
    CHECK(row("photos").reason ==
          "The plugin can't reach the camera, so this screen takes the photos.");
    CHECK(row("plr").status == PluginFeatureStatus::Unavailable);
    CHECK(row("plr").reason == "Not set up for this printer model yet.");
    CHECK(row("print_hooks").status == PluginFeatureStatus::Off);
    CHECK(row("print_hooks").reason.empty());
    CHECK(row("file_analysis").status == PluginFeatureStatus::Active);
    CHECK(row("file_analysis").reason.empty());
    // Unavailable with no reason given still says something in plain words.
    CHECK(row("mystery").status == PluginFeatureStatus::Unavailable);
    CHECK(row("mystery").reason == "The plugin didn't say why.");

    // A reason on a feature that can run is never shown.
    PluginFeatureLine off;
    off.name = "print_hooks";
    off.status = PluginFeatureStatus::Off;
    off.reason = "load_failed";
    CHECK(plugin_overview_row(off).reason.empty());
}
