// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl.h"

#if HELIX_HAS_CAMERA

#include "camera_settings_overlay.h"

#include <vector>

namespace helix {

/// Friend access to CameraSettingsOverlay's inputs, so its data contract is
/// reachable without a widget tree or a printer that lists cameras.
class CameraSettingsOverlayTestAccess {
  public:
    static void load_config(CameraSettingsOverlay& o, const nlohmann::json& config) {
        o.load_config(config);
    }
    static void publish_sources(CameraSettingsOverlay& o, const std::vector<WebcamInfo>& cams) {
        o.publish_sources(cams);
    }
    static bool has_stream(const CameraSettingsOverlay& o) {
        return o.view_.has_stream();
    }
    static void select_source(CameraSettingsOverlay& o, int index) {
        o.select_source(index);
    }
};

} // namespace helix

#endif // HELIX_HAS_CAMERA
