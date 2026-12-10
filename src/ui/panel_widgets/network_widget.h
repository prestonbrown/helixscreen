// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "src/ui/panel_widgets/tiled_panel_widget.h"

#include <memory>

namespace helix {
class WiFiManager;

class NetworkWidget : public TiledPanelWidget {
  public:
    /// @param wifi_manager The manager the connection watch reads Wi-Fi status
    ///        through while this copy is the first to hold it. Null, the
    ///        default, means the global one (get_wifi_manager()), taken then.
    NetworkWidget(const std::string& instance_id,
                  std::shared_ptr<WiFiManager> wifi_manager = nullptr);
    ~NetworkWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;

    /// The tile is on screen again: it counts toward network_model's poll.
    void on_activate() override;
    /// The tile left the screen: the poll stops once no tile is on screen.
    void on_deactivate() override;

    // XML event callback (public for early registration in register_network_widget)
    static void network_clicked_cb(lv_event_t* e);

  protected:
    /// Let go of the connection watch when the tile tree dies without a
    /// detach() (screen teardown).
    void on_hooked_root_deleted() override;

  private:
    friend class NetworkWidgetTestAccess;

    lv_obj_t* widget_obj_ = nullptr;
    lv_obj_t* parent_screen_ = nullptr;

    // Set by the constructor; kept across detach(), since tiles are recycled.
    // The connection watch reads through it when this copy is the first to hold it.
    std::shared_ptr<WiFiManager> injected_wifi_manager_;
    bool held_ = false;   // Holds network_model's watch: between attach and detach
    bool active_ = false; // Counts as on screen: attach/on_activate until on_deactivate

    void set_active(bool active);
    /// Deactivate, release the watch and drop the tile pointers.
    void let_go();
    void handle_network_clicked();
};

} // namespace helix
