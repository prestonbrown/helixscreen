// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_widget_ref.h"

#include "ams_state.h"
#include "core/observer_guard.h"
#include "panel_widget.h"

#include <memory>
#include <string>

#include "hv/json.hpp" // JSON_HPP_OK: config_ held by value

class ClogDetectionConfigModal;

namespace helix {
namespace ui {
class UiClogBar;
} // namespace ui

/// Panel widget for clog detection on the home panel: the FlowGuard bar.
///
/// A bar rather than an arc (#1017): the widget is authored wide and short,
/// the shape a horizontal scale wants, and both ends can carry a label, so a
/// Flowguard reading says which fault it is leaning toward. UiClogMeter's arc
/// is what the AMS sidebar and loaded card use.
///
/// Each copy shows the reading under its own source and danger threshold
/// (its config), published onto its own subjects, which clog_bar_body binds as
/// `${meter}_<name>`. AmsState's clog_meter_* subjects stay the unconfigured
/// reading the other clog surfaces show.
class ClogDetectionWidget : public PanelWidget {
  public:
    explicit ClogDetectionWidget(const std::string& instance_id);
    ~ClogDetectionWidget() override;

    void set_config(const nlohmann::json& config) override;
    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;

    bool has_edit_configure() const override {
        return true;
    }
    bool on_edit_configure() override;

  private:
    void apply_config();
    /// Publish this copy's reading from AmsState's last clog sync.
    void publish_reading();

    nlohmann::json config_;
    int source_ = 0;           ///< 0=auto, 1=encoder, 2=flowguard, 3=buffer fault
    int danger_threshold_ = 0; ///< 0=the source's own
    /// This copy's reading, owned by instance_subjects().
    AmsState::ClogMeterSubjects meter_{};
    ObserverGuard revision_obs_;
    helix::ui::WidgetRef widget_obj_;
    std::unique_ptr<ui::UiClogBar> clog_bar_;
    std::unique_ptr<ClogDetectionConfigModal> config_modal_;
};

} // namespace helix
