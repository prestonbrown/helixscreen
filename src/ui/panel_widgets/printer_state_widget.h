// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "panel_widget.h"
#include "src/ui/panel_widgets/printer_state_layout.h"

namespace helix {

class PrinterState;

/// Home widget: a colored dot and one word for what the machine is doing (Printing, Paused,
/// Idle, Offline, ...). The state is printer_state_model's `printer_machine_status`, shared by
/// every copy; panel_widget_printer_state.xml maps it to the dot's color and the word. This
/// class only decides, per tile size, whether the word fits beside the dot, and publishes that
/// as this copy's `${inst}_show_word`. A tap opens the Print Status overlay while a job runs.
class PrinterStateWidget : public PanelWidget {
  public:
    PrinterStateWidget(const std::string& instance_id, PrinterState& printer_state);
    ~PrinterStateWidget() override;

    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    bool fits_at(int width_px, int height_px) const override;

    static void clicked_cb(lv_event_t* e);

  private:
    PrinterStateVerdict decide(int width_px, int height_px) const;
    /// The width of the word the tile shows now, 0 before the tree exists.
    int shown_word_px() const;

    PrinterState& printer_state_;
    helix::ui::WidgetRef parent_screen_;
    lv_subject_t* show_word_ = nullptr;
    ObserverGuard status_observer_;
    ObserverGuard language_observer_;
    AsyncLifetimeGuard lifetime_;
};

void register_printer_state_widget();

} // namespace helix
