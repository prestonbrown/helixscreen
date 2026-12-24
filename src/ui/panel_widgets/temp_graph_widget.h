// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_breakpoint.h"
#include "ui_widget_ref.h"

#include "async_lifetime_guard.h"
#include "panel_widget.h"
#include "temp_graph_controller.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "hv/json.hpp" // JSON_HPP_OK: config_ held by value

namespace helix {

// Test-only access shim (L065 friend pattern). Defined in tests.
class TempGraphWidgetTestAccess;

/// Dashboard widget displaying a real-time temperature graph.
/// Sizes adaptively based on grid span, showing more features at larger sizes.
/// Click opens the full TempGraphOverlay in GraphOnly mode.
class TempGraphWidget : public PanelWidget {
  public:
    friend class TempGraphWidgetTestAccess;

    explicit TempGraphWidget(const std::string& instance_id);
    ~TempGraphWidget() override;

    // PanelWidget interface
    void set_config(const nlohmann::json& config) override;
    void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) override;
    void detach() override;
    void on_size_changed(int colspan, int rowspan, int width_px, int height_px) override;
    void on_activate() override;
    void on_deactivate() override;
    bool has_edit_configure() const override {
        return true;
    }
    OverlayBase* edit_settings_overlay() override;
    bool supports_reuse() const override {
        return true;
    }

    /// Map physical widget size (gutter-correct pixels) to feature flags,
    /// judged against the size bands of the tier now on screen.
    static uint32_t features_for_size(int width_px, int height_px);

    /// Same mapping against an explicit tier's bands. A measured extent only
    /// means something next to the bands of the panel it was measured on, so a
    /// caller reasoning about a panel other than the live one names its tier.
    static uint32_t features_for_size(int width_px, int height_px, UiBreakpoint bp);

    /// Static click callback (XML-registered)
    static void on_temp_graph_widget_clicked(lv_event_t* e);

    /// The config key and value that make a graph follow the active tool: the Print
    /// Status widget's nozzle choice.
    static constexpr const char* kNozzleToolKey = "nozzle_tool_override";
    static constexpr const char* kFollowActiveTool = "auto";

    /// One entry of the config's `sensors` array.
    static nlohmann::json sensor_row(const std::string& name, bool enabled, uint32_t color);
    /// Whether @p config makes the graph follow the active tool.
    static bool config_follows_active_tool(const nlohmann::json& config);

    /// Map a Klipper object key to its user-facing label. The settings panel labels its
    /// rows with the same names the graph's series carry.
    static std::string sensor_display_name(const std::string& klipper_name);

    /// Append any discovered extruders not yet present in config["sensors"].
    /// Returns true if any rows were added (caller can decide whether to
    /// persist). New rows use the provided enabled flag.
    static bool merge_discovered_extruders(nlohmann::json& config, bool enabled);

  private:
    void build_default_config();
    std::vector<TempGraphSeriesSpec> build_series_from_config() const;

    /// Stable signature of the visibility set most recently applied to the
    /// controller. Used by on_activate() to detect when the overlay snapshot
    /// has drifted and a rebuild is needed (follow mode only).
    std::string current_visibility_signature() const;
    /// The nozzle a follow-active-tool graph draws: the extruder the mounted
    /// tool heats; with the carriage empty, the one it drew last; before any,
    /// the printer's active extruder.
    std::string followed_extruder() const;
    /// Draw the followed nozzle's series and hide the other nozzles'; each
    /// keeps recording its own history.
    void apply_followed_tool();
    /// Following the active tool takes effect only with several nozzles.
    bool follows_active_tool() const;
    /// A config this widget built follows the active tool once the printer has
    /// several nozzles; returns true when it just started to.
    bool adopt_follow_default();

    /// Tear down and rebuild the controller against the current config_,
    /// snapshotting the container pointers first (detach() nulls them).
    /// Shared by on_activate() and the discovery rebuild.
    void rebuild_in_place();

    /// Queue a discovery-driven rebuild for the next LVGL async slot.
    ///
    /// Never rebuilds inline: the observer callback runs inside an UpdateQueue
    /// batch, and TempGraphController::detach() drains that same queue —
    /// re-entrant process_pending is the #732 crash. run_next_tick runs from
    /// lv_timer_handler, outside the batch.
    void schedule_discovery_rebuild();

    /// Body of the rebuild schedule_discovery_rebuild() queues.
    void run_discovery_rebuild();

    /// Cancel a queued discovery rebuild. Runs from detach(), so a recycled
    /// instance does not rebuild on behalf of its previous attach.
    void cancel_discovery_rebuild();

    nlohmann::json config_;

    helix::ui::WidgetRef widget_obj_;
    helix::ui::WidgetRef parent_screen_;

    std::unique_ptr<TempGraphController> controller_;

    bool active_ = false; ///< between on_activate() and on_deactivate()

    /// When true, the card mirrors whatever curves the user last left visible
    /// on the full-screen TempGraphOverlay. When false, the card uses the
    /// per-sensor `enabled` flags from `config_["sensors"]`.
    bool follow_overlay_ = false;
    /// config "nozzle_tool_override" is "auto": of the nozzles, only the active
    /// tool's draws (the Print Status widget's key and choice). Otherwise the
    /// sensor list's own on/off choices decide.
    bool follow_active_tool_ = false;
    std::string followed_extruder_;
    /// config_ is the default this widget built, not one saved or chosen.
    bool default_config_built_ = false;
    ObserverGuard active_tool_observer_;

    /// Signature applied during the most recent attach(); compared in
    /// on_activate() to decide whether to rebuild.
    std::string applied_visibility_signature_;

    /// Rebuilds the series list when discovery adds extruders the config has
    /// never seen. A widget attached at app startup (before the WebSocket
    /// connects) otherwise renders with no nozzle series until the next launch.
    ObserverGuard extruder_version_observer_;
    ObserverGuard language_observer_;
    ObserverGuard tool_number_style_observer_;
    ObserverGuard tools_version_observer_;

    /// Rename every series to its display name in the current language.
    void refresh_series_names();

    /// Coalesces repeated version bumps into a single queued rebuild.
    bool discovery_rebuild_pending_ = false;
    helix::AsyncLifetimeGuard discovery_rebuild_guard_;
};

} // namespace helix
