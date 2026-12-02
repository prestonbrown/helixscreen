// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <optional>
#include <string>

/// Web Setup's label printer and barcode scanner settings
/// (docs/devel/plans/2026-12-01-web-setup-phase3-design.md, "Slice 6"): what Label Printer
/// and Barcode Scanner settings store, stored through the functions those pages run.
/// Picking a USB or Bluetooth device, discovery, pairing and Test Print stay on the screen.
namespace helix::web_setup {

/// The longest address a POST may carry: a hostname's limit.
inline constexpr size_t kMaxLabelPrinterAddress = 253;

/**
 * @brief The label printer routes, run on the UI thread (same handoff as the other routes).
 *
 * All or nothing: a POST is checked against what the pages would offer once its own type
 * change is made (the sizes that printer takes, QR Only for a small label, labels per sheet
 * only for an IPP printer) before anything is stored. One-deep revert.
 */
class LabelsEndpoint {
  public:
    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return revert_.has_value();
    }
    /// Drops the pending revert: the server stopped, the printer changed, or every paired
    /// browser was forgotten.
    void forget_revert() {
        revert_.reset();
    }

    /// What the two pages store, as one value a revert compares field by field.
    struct Stored {
        std::string type;
        std::string protocol;
        std::string resource_path;
        std::string address;
        int port = 0;
        int size = 0;
        int preset = 0;
        int label_count = 0;
        std::string keymap; ///< as stored, which the page's list may not hold
    };

  private:
    SetupReply get() const;
    SetupReply apply(const std::string& body);
    SetupReply revert();

    struct Revert {
        std::string printer;
        Stored before;
        Stored after;
    };
    std::optional<Revert> revert_;
};

} // namespace helix::web_setup
