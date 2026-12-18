// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_modal.h"

#include <functional>
#include <string>

namespace helix::ui {

/// Reusable info modal with icon, description text, and adaptive QR code.
class InfoQrModal : public Modal {
  public:
    struct Config {
        std::string icon;
        std::string title;
        std::string message;
        std::string url;
        std::string url_text;
        /// A light border around the code, for a code a camera must read off the
        /// panel with nothing light around it.
        bool quiet_zone = false;
        /// Ignore backdrop taps and ESC, so only the button, or the caller's own
        /// hide, closes it: for a step that a stray touch must not end.
        bool stays_open = false;
        /// The button's label; empty is "OK".
        std::string ok_text;
        /// Runs when the button is pressed, before the modal closes. A close by
        /// any other route (backdrop tap, ESC, a sweep of the stack) skips it.
        std::function<void()> on_ok;
    };

    explicit InfoQrModal(Config config);

    const char* get_name() const override {
        return "Info QR";
    }
    const char* component_name() const override {
        return "info_qr_modal";
    }

    bool show_modal(lv_obj_t* parent);

    /// One-shot owned show: create, show on the active screen, and hand the
    /// instance to ModalStack, which frees it when its entry goes (#1382).
    /// Returns false if the XML failed to create; the instance is not leaked.
    static bool show_owned(Config config);

  protected:
    void on_show() override;
    void on_ok() override;
    void on_escape() override;
    void on_backdrop_tap() override;

  private:
    Config config_;

    void create_qr_code();
};

} // namespace helix::ui
