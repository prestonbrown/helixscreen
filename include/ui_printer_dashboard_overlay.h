// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/static_panel_registry.h"
#include "core/timer_guard.h"
#include "overlay_base.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace helix {
class PrinterPeek;
#if HELIX_HAS_CAMERA
class CameraView;
#endif
} // namespace helix

namespace helix::ui {

/**
 * @brief Every configured printer at a glance: the Printers dashboard
 *
 * One tile (or, in the dense view, one row) per printer, each fed by its own
 * PrinterPeek watch connection while the dashboard is on screen, the active
 * printer included. Printers that need attention sort first. A tile shows the
 * printer's camera when it has one and the tile is on screen, else its picture.
 * Tapping a tile switches to that printer.
 *
 * The tile subjects (dash_tile_<slot>_*) are per screen position: slot i shows
 * entries_[order_[i]].
 */
class PrinterDashboardOverlay : public OverlayBase {
  public:
    PrinterDashboardOverlay();
    ~PrinterDashboardOverlay() override;

    const char* get_name() const override {
        return "Printer Dashboard";
    }
    const char* xml_component() const override {
        return "printer_dashboard_overlay";
    }
    bool destroy_on_close() const override {
        return true;
    }
    [[nodiscard]] bool is_destination() const override {
        return true;
    }

    void init_subjects() override;
    void register_callbacks() override;
    void on_activate() override;

    void handle_tile_clicked(int slot);
    void handle_view_toggled();
    void handle_manage_clicked();

  protected:
    void on_deactivating(DeactivateReason reason) override;
    void on_ui_destroyed() override;

  private:
    struct Entry;

    void start_watching();
    void stop_watching();
    void populate_cells();
    void layout_cells();
    void refresh();
    void tick();
    void update_cameras();
    void stop_camera(size_t entry_index);
    /// Stores when @p entry last answered, so the next session can say.
    void remember_last_seen(Entry& entry, bool save);
    [[nodiscard]] lv_obj_t* grid() const;
    [[nodiscard]] lv_obj_t* camera_image_for(size_t entry_index) const;
    [[nodiscard]] int slot_of(size_t entry_index) const;
    [[nodiscard]] bool tiles_view() const;

    static void on_grid_size_changed(lv_event_t* e);

    std::vector<std::unique_ptr<Entry>> entries_;
    /// order_[slot] is the entries_ index shown in that slot.
    std::vector<size_t> order_;
    LvglTimerGuard tick_timer_;
    int tile_w_ = 0;
    int tile_h_ = 0;
};

/// Makes the watch on one configured printer: its own connection, with @p on_changed
/// called on the main thread whenever what it reports changes. @p index is the
/// printer's position in the configuration, which tells mock printers apart.
using PrinterPeekFactory = std::function<std::unique_ptr<PrinterPeek>(
    const std::string& printer_id, int index, std::function<void()> on_changed)>;

/// Installs the factory the dashboard watches printers with. Unset, every printer
/// shows as offline.
void set_printer_peek_factory(PrinterPeekFactory factory);

PrinterDashboardOverlay& get_printer_dashboard_overlay();

/// Opens the Printers dashboard over the current screen.
void open_printer_dashboard();

} // namespace helix::ui
