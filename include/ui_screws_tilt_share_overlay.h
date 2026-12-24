// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "calibration_types.h"
#include "core/static_panel_registry.h"
#include "overlay_base.h"

#include <cstddef>
#include <string>
#include <vector>

namespace helix::ui {

/**
 * @brief "Share results" slide-in panel for the screws tilt panel
 *
 * Shows one row per bed screw (name, probed Z, adjustment) plus a QR code
 * encoding the same values as plain text, so a user can pull the numbers onto
 * a phone. There is no OS clipboard on a printer: the QR is the transport.
 *
 * Read-only, so Back is the only way out and nothing is answered. The screws tilt
 * panel is told Suspended while this is over it: its results stay on the screen it
 * comes back to.
 */
class ScrewsTiltShareOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(ScrewsTiltShareOverlay)

    /// Rows the XML component can render; results beyond this are QR-only.
    static constexpr size_t kMaxRows = 8;

    const char* get_name() const override {
        return "Screws Tilt Share";
    }
    const char* xml_component() const override {
        return "screws_tilt_share_overlay";
    }
    /// The rows and the QR are built from the results each open names.
    bool keep_tree_when_closed() const override {
        return false;
    }
    /// Opened from the screws tilt panel's own button, and resumed by it.
    bool keeps_covered_view_running() const override {
        return true;
    }

    /// Show @p results. Returns false if the panel could not be built or is already open.
    bool open(std::vector<ScrewTiltResult> results);

    /// Plain-text payload encoded into the QR (exposed for logging/tests).
    [[nodiscard]] const std::string& share_text() const {
        return share_text_;
    }

  protected:
    void before_show() override;
    /// An XML hot reload rebuilds the tree: fill it as a fresh open does.
    void repopulate() override {
        before_show();
    }
    void on_activate() override;

  private:
    std::vector<ScrewTiltResult> results_;
    std::string share_text_;

    /// Draw the QR at the size the panel's content area allows, replacing a smaller one.
    void fit_qr();
    static void fit_qr_cb(lv_event_t* e);
};

/// The one share panel the screws tilt panel opens.
inline ScrewsTiltShareOverlay& get_screws_tilt_share_overlay() {
    return lazy_global<ScrewsTiltShareOverlay>("ScrewsTiltShareOverlay");
}

} // namespace helix::ui
