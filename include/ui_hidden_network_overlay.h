// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/subject.h"
#include "form_panel_overlay.h"
#include "subject_managed_panel.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace helix {
class WiFiManager;
}

namespace helix::ui {

/// What a hidden-network join reports to the screen that opened the panel.
enum class HiddenJoin {
    Started, ///< The typed SSID passed the form's checks and the join is sent
    Joined,  ///< The join succeeded; the panel has closed
    Failed,  ///< The join failed; the panel shows why and stays open
};

/// Called on the main thread with the event and the typed SSID. A join that ends after
/// the panel closed still reports Joined or Failed.
using HiddenJoinCallback = std::function<void(HiddenJoin event, const std::string& ssid)>;

/// Shows "Add Hidden Network": a typed SSID, its security and password, joined through
/// @p wifi as a hidden network (the backend must not look for it in its scan cache).
/// One shared instance serves the network settings overlay and the setup wizard.
/// Returns false when the panel could not be built.
bool show_hidden_network_overlay(std::shared_ptr<helix::WiFiManager> wifi,
                                 HiddenJoinCallback on_event);

/**
 * Slide-in form for joining a hidden WiFi network. Connect is the header action; while a
 * join runs the form gives way to a spinner and Back leaves the join running. A join that
 * succeeds closes the panel; one that fails keeps what was typed and says why.
 *
 * The password lives only in its text field and the WiFi backend call; nothing here logs it.
 */
class HiddenNetworkOverlay : public FormPanelOverlay {
  public:
    HiddenNetworkOverlay() = default;
    ~HiddenNetworkOverlay() override;

    bool open(std::shared_ptr<helix::WiFiManager> wifi, HiddenJoinCallback on_event);

    [[nodiscard]] const char* get_name() const override {
        return "Hidden Network";
    }
    [[nodiscard]] const char* xml_component() const override {
        return "hidden_network_overlay";
    }
    /// The typed fields live only in the widgets, so every open builds a fresh tree.
    bool keep_tree_when_closed() const override {
        return false;
    }
    /// Opened from the host's own button. The network settings overlay keeps the scan and
    /// the observers its join result lands on.
    bool keeps_covered_view_running() const override {
        return true;
    }
    void init_subjects() override;
    void register_callbacks() override;
    HELIX_KIND_TAG(HiddenNetworkOverlay)

  protected:
    void before_show() override;
    void repopulate() override {
        before_show();
    }
    void on_activate() override;
    void on_dismissed() override;
    [[nodiscard]] bool form_dirty() const override;

  private:
    void show_error(const std::string& message);
    void handle_connect();
    [[nodiscard]] lv_obj_t* find_widget(const char* name) const;

    SubjectManager subjects_;
    /// 1 while a join runs: the form and Connect give way to a spinner.
    helix::Subject connecting_{};
    /// The form's error line; hidden while empty.
    helix::Subject error_{};
    helix::Subject has_error_{};
    char error_buf_[256] = {0};

    std::shared_ptr<helix::WiFiManager> wifi_;
    HiddenJoinCallback on_event_;
    /// Numbers each join, so one that ends after a later one started leaves the form alone.
    uint32_t join_generation_ = 0;
    /// Outlives the panel: a join keeps running when it closes, and still reports.
    helix::AsyncLifetimeGuard join_lifetime_;
};

} // namespace helix::ui
