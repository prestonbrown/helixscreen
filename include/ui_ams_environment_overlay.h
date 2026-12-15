// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_environment_overlay.h
 * @brief AMS Environment overlay — full temperature/humidity detail and dryer controls
 *
 * Opened from the compact environment indicator on the AMS panel.
 * Shows large readouts, material comfort ranges, and dryer controls
 * (when the backend supports drying).
 *
 * @pattern Overlay (lazy init, singleton)
 * @threading Main thread only
 */

#pragma once

#include "ui_dryer_halo.h"
#include "ui_dryer_spool_menu.h"

#include "ams_environment_zone.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "display_numbering.h"
#include "helix/xml/indexed_subject_pool.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <lvgl/lvgl.h>

#include <string>
#include <vector>

namespace helix {
class AmsBackend;
struct AmsSystemInfo;
class IZoneHost;
struct DryingPreset;
struct DryingRequest;
} // namespace helix

namespace helix::ui {

struct AmsEnvironmentOverlayTestAccess;

/**
 * @class AmsEnvironmentOverlay
 * @brief Full environment detail overlay with dryer controls
 *
 * Two layouts based on backend capability:
 * - Passive (no dryer): Readouts + material comfort ranges + storage advice
 * - Active (dryer): Readouts + preset/temp/duration controls + start/stop
 */
class AmsEnvironmentOverlay : public OverlayBase {
  public:
    ~AmsEnvironmentOverlay() override;

    // === OverlayBase Interface ===

    void init_subjects() override;
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;

    const char* xml_component() const override {
        return "ams_environment_overlay";
    }

    /// Subscribe to live AMS state changes and pull current data.
    void on_activate() override;

    /// Drop the live-update subscription.
    void on_deactivating(DeactivateReason reason) override;

  protected:
    void before_show() override;

    /// Drop the cached widgets and reclaim the three zone-tab pools. Zones,
    /// selection and dryer readouts live in members and subjects; the dryer inputs
    /// are re-derived from config on every open.
    void on_ui_destroyed() override;

  public:
    /// Freed on close; the next open rebuilds it.
    bool destroy_on_close() const override {
        return true;
    }

    const char* get_name() const override {
        return "AMS Environment";
    }

    // === Public API ===

    /**
     * @brief Show the overlay over a set of zones.
     *
     * @param zones         The zones this view covers, ordered as the selector shows them
     * @param selected      Index into @p zones to open on
     * @param with_selector Whether to offer the tab strip. False when one zone was drilled
     *                      into from the overview, where Back is the way between zones.
     * @param scope_unit    The unit @p zones were drawn from, or -1 for every unit. Refreshes
     *                      stay within it, so a unit with no zones keeps its empty state.
     * @param scope_host    The host @p scope_unit belongs to; an empty refresh asks it.
     */
    void show_zone(
        lv_obj_t* parent_screen, std::vector<helix::printer::EnvironmentZone> zones,
        size_t selected, bool with_selector, int scope_unit = -1,
        helix::printer::ZoneHostKind scope_host = helix::printer::ZoneHostKind::FilamentSystem);

    /// Switch the shown zone without rebuilding the detail widgets.
    void select_zone(size_t index);

    [[nodiscard]] size_t selected_zone_index() const {
        return selected_zone_;
    }
    /// Zones the selector offers; 0 when no selector is shown.
    [[nodiscard]] size_t zone_count() const;

    /// Toggle the gate chip at @p index in or out of the drying selection. The last
    /// selected chip stays selected: a cycle needs at least one gate.
    void toggle_dry_gate(size_t index);
    /// Toggle spool rotation for the next start.
    void toggle_dry_rotate();

    /// The breathing glow behind the unit's picture.
    [[nodiscard]] const DryerHalo& dryer_halo() const {
        return dryer_halo_;
    }

    void refresh();

    /// Materials shown in the comfort table when no AMS slot is loaded.
    /// Falls back to the user's configured quick-preset materials rather than a
    /// private hardcoded list, so this surface names the same materials as every
    /// other preset surface in the app.
    static std::vector<std::string> fallback_comfort_materials();

  private:
    friend struct AmsEnvironmentOverlayTestAccess;

    // === Internal Methods ===

    /// Update all subjects from backend state
    void update_from_backend();

    /// Build the material comfort ranges text from current humidity
    void update_comfort_text(float humidity_pct);

    /// Populate the preset dropdown from backend presets
    void populate_presets();

    /// Apply a preset to the spinboxes
    void apply_preset(int index);

    /// Auto-select preset based on loaded materials
    void auto_select_preset();

    /// Start or stop drying on the shown zone's unit.
    void handle_start_stop();

    /// Turn the shown dryer's keep-dry mode on or off. Off while a cycle runs and the dryer
    /// stops it too asks first.
    void handle_keep_dry(bool on);
    /// Send keep-dry to the shown dryer; a refusal puts the switch back.
    void apply_keep_dry(int unit, bool on);

    /// The host that reported the shown zone, nullptr when none is shown or it is gone.
    [[nodiscard]] helix::IZoneHost* shown_host() const;
    /// Whether the shown zone belongs to the filament system. The per-unit AMS subjects,
    /// unit art, slot materials and gate chips exist for that host only; a standalone
    /// zone's unit_index is a registry handle and must never index them.
    [[nodiscard]] bool shown_zone_is_filament_system() const;

    /// Apply the edited fields to the running cycle: in place where the dryer can change
    /// what was edited while it runs, otherwise after a confirmation, by stopping the
    /// cycle and starting it again with the new values.
    void handle_apply();

    /// Stop the running cycle and start @p request in its place.
    void restart_cycle(const DryingRequest& request);

    /// The start the fields describe, clamped to @p dryer's limits, for @p unit.
    [[nodiscard]] DryingRequest request_from_inputs(const DryerInfo& dryer, int unit) const;

    /// Show @p dryer's running cycle in the fields and the preset list: its target, the
    /// time it has left and the preset that runs those values. Remembers what it showed,
    /// so a change the user makes afterward is told apart from a refresh.
    void show_cycle_in_inputs(const DryerInfo& dryer);

    /// Publish whether the fields differ from the running cycle they were filled from.
    void publish_cycle_edited();

    /// Which dryer input a keypad session is filling.
    enum class DryerField { Temperature, Duration, HumidityTarget };

    /// Open the numeric keypad over one input, ranged by what the shown box accepts.
    void show_dryer_keypad(DryerField field);
    /// Show, in the blank humidity target field, the target a start without one gets.
    void publish_humidity_target_placeholder(const DryerInfo& dryer);
    /// The text field @p field edits.
    [[nodiscard]] lv_obj_t* dryer_input(DryerField field) const;
    /// Write a confirmed keypad value back into its input.
    void apply_dryer_keypad_value(DryerField field, float value);
    static void on_dryer_keypad_confirmed(float value, void* user_data);

    /// Field the open keypad is filling. Read by the confirm callback, which the
    /// keypad hands only a value and this overlay.
    DryerField keypad_field_ = DryerField::Temperature;

    /// The temperature, duration and humidity text the fields were filled with from the running
    /// cycle, and whether a cycle was running at the last publish. A cycle that starts
    /// fills the fields; one that is running refills them until the user edits one.
    std::string cycle_temp_text_;
    std::string cycle_duration_text_;
    std::string cycle_humidity_text_;
    bool cycle_was_active_ = false;

    /// Set once the user types a dryer value, cleared when the overlay is shown again
    /// or a preset is picked by hand. Presets are a starting point, so the
    /// auto-selection stands down for the rest of a showing in which the user set a
    /// value themselves.
    bool dryer_inputs_edited_ = false;

    /// Push the selected zone's values into the detail subjects.
    void publish_selected_zone();
    /// Shows @p zone's drawing in the picture, as large as its frame allows.
    void show_art(const helix::printer::EnvironmentZone& zone, const AmsSystemInfo* info);
    /// Fits the shown drawing again after its frame changed size.
    void refit_art();
    void refit_art_now();
    /// A tap on the drawing: a standalone dryer opens its spool places.
    void handle_art_clicked();
    /// Watch the filament system's lanes while the shown zone is a standalone dryer, whose
    /// places can follow them; stop otherwise.
    void follow_lanes_for_shown_zone();
    /// Offer a chip per heated gate on the acting unit when its dryer takes a gate
    /// selection, and the rotate chip when it can turn spools; none otherwise.
    void publish_dry_gates();
    /// The gates a start or stop names: empty while every offered gate is selected, so
    /// the dryer gets exactly the command it gets with no selection at all.
    [[nodiscard]] std::vector<int> selected_dry_gates() const;
    /// Fill the tab pools and publish the count, populate-before-count.
    void rebuild_tabs();
    /// Reset the dryer inputs to the default temp and duration and a blank humidity
    /// target, and clear dryer_inputs_edited_.
    void reset_dryer_inputs();
    /// The unit the on-screen zone belongs to, for the dryer-control call sites that
    /// command a specific box. -1 when no zone is shown, or the shown zone spans
    /// several units and cannot be attributed to one (HappyHare can report this for a
    /// gate outside every known unit's slot range). A read that only shapes a display
    /// value may treat -1 as "no data for this unit"; a call that would command the
    /// backend must refuse rather than guess which box to act on.
    [[nodiscard]] int acting_unit_index() const;

    // === State ===

    /// Alias for overlay_root_ to match existing pattern
    helix::ui::WidgetRef& overlay_ = overlay_root_;

    /// Cached dryer presets
    std::vector<DryingPreset> cached_presets_;

    /// Zones this instance is currently showing.
    std::vector<helix::printer::EnvironmentZone> zones_;
    /// Index into zones_ the detail subjects currently reflect.
    size_t selected_zone_ = 0;
    /// Whether the tab strip is offered for the current zones_.
    bool with_selector_ = false;
    /// The unit zones_ was drawn from, or -1 for every unit.
    int scope_unit_ = -1;
    /// The host scope_unit_ belongs to.
    helix::printer::ZoneHostKind scope_host_ = helix::printer::ZoneHostKind::FilamentSystem;

    /// Live-update observers. Environment temperature/humidity and dryer state do
    /// NOT bump AmsState's slots_version (that tracks slot data only), so the
    /// overlay observes the per-unit environment indicator text subjects and the
    /// system dryer subjects directly and re-pulls via refresh() on change. All
    /// are singleton subjects, so no paired SubjectLifetime is needed.
    ObserverGuard env_temp_observer_;
    ObserverGuard env_humidity_observer_;
    ObserverGuard dryer_active_observer_;
    ObserverGuard dryer_temp_observer_;
    /// The standalone-dryer registry's version subject: any change a surface shows.
    ObserverGuard registry_observer_;
    /// The filament system's lanes, while a standalone dryer shows places that follow one.
    ObserverGuard lanes_observer_;
    /// What the user said each of the shown standalone dryer's spool places holds.
    DryerSpoolPlaces spool_places_;

    /// Widget pointers (found after create)
    lv_obj_t* temp_input_ = nullptr;
    lv_obj_t* duration_input_ = nullptr;
    lv_obj_t* humidity_target_input_ = nullptr; ///< Blank = the printer's default target

    /// The breathing glow behind the unit's picture while it dries.
    DryerHalo dryer_halo_;

    // === Subjects (managed by SubjectManager) ===

    SubjectManager subjects_;

    helix::Subject temp_text_subject_{};
    char temp_text_buf_[64] = {};

    helix::Subject target_temp_text_subject_{};
    char target_temp_text_buf_[32] = {};

    helix::Subject humidity_text_subject_{};
    char humidity_text_buf_[32] = {};

    /// 1 when the shown unit has a humidity sensor. Gates the humidity readout
    /// and the Material Comfort strip, both of which need a real reading to say
    /// anything true. Per-overlay rather than the shown unit's
    /// ams_env_ind_<i>_humidity_visible so it cannot answer for the wrong unit.
    helix::Subject humidity_subject_{}; ///< tenths of %RH for the drop; -1 = no reading
    helix::Subject humidity_visible_subject_{};

    helix::Subject title_text_subject_{};
    char title_text_buf_[96] = {};

    helix::Subject dryer_visible_subject_{};
    /// 1 when the shown zone's dryer takes a humidity target
    helix::Subject humidity_target_visible_subject_{};
    helix::Subject no_dryer_visible_subject_{};
    helix::Subject drying_active_subject_{};

    helix::Subject drying_text_subject_{};
    char drying_text_buf_[64] = {};

    helix::Subject drying_progress_subject_{};

    /// 0 while the shown zone has no reading to show: an offline dryer's values are stale.
    helix::Subject temp_visible_subject_{};

    /// Keep dry: the row shows only for a dryer that holds its box dry on its own.
    helix::Subject keep_dry_visible_subject_{};
    helix::Subject keep_dry_on_subject_{};
    helix::Subject keep_dry_label_subject_{};
    helix::Subject slots_visible_subject_{};
    char keep_dry_label_buf_[32] = {};
    /// The line under the controls: the offline setup hint, or the faults the dryer reports.
    helix::Subject notice_text_subject_{};
    char notice_text_buf_[192] = {};
    helix::Subject notice_visible_subject_{};
    /// 0 while the dryer cannot be started (offline, or a fault that makes heating unsafe):
    /// Start, the preset list and the fields disable.
    helix::Subject controls_enabled_subject_{};
    /// 0 while the dryer is offline: Stop disables.
    helix::Subject stop_enabled_subject_{};

    /// The shown unit's picture: its logo art, whether it is full colour (drawn as
    /// is) or a mono mark (tinted), and whether there is one at all.
    helix::Subject unit_logo_subject_{};
    char unit_logo_buf_[128] = {};
    helix::Subject unit_logo_color_subject_{};
    helix::Subject unit_logo_visible_subject_{};
    helix::Subject unit_art_visible_subject_{};

    static constexpr int kMaxComfortRows = 4;
    helix::Subject comfort_visible_[kMaxComfortRows] = {};
    helix::Subject comfort_status_[kMaxComfortRows] = {}; ///< 0=OK, 1=Marginal, 2=Too humid
    helix::Subject comfort_text_[kMaxComfortRows] = {};
    char comfort_text_buf_[kMaxComfortRows][96] = {};

    /// The preset list's options (one label per line) and the selected index.
    helix::Subject preset_options_subject_{};
    char preset_options_buf_[1024] = {};
    helix::Subject preset_selected_subject_{};

    /// 1 while a cycle runs and the fields differ from it: Apply shows.
    helix::Subject cycle_edited_subject_{};

    /// "Hours" before a start, "Hours left" while a cycle runs.
    helix::Subject hours_label_subject_{};
    char hours_label_buf_[32] = {};

    /// Zone selector + per-zone ceiling. "env_zone_" prefix; the pools are
    /// distinct from AmsZoneOverviewOverlay's, which use "zone_ov_".
    helix::Subject zone_count_subject_{};
    helix::Subject zone_state_subject_{};
    helix::Subject temp_range_subject_{};
    char temp_range_buf_[32] = {};

    /// Which lanes the shown zone covers. The header names the box; this says how
    /// much of the printer is inside it, which a single-zone view cannot infer.
    /// Sized for a translated plural noun plus a range: a ToolChanger reports
    /// LaneNoun::Tool, whose Russian plural makes "Инструменты 10-13" 28 bytes.
    helix::Subject slots_text_subject_{};
    char slots_text_buf_[64] = {};

    /// Cross-unit affordance: offered only when the printer has more zones than this
    /// view is showing and no overview already sits beneath this overlay.
    helix::Subject all_zones_visible_subject_{};
    helix::Subject all_zones_text_subject_{};
    char all_zones_text_buf_[64] = {};

    /// Names the zone actually running, for the banner shown while
    /// zone_state_subject_ reads Queued. Empty otherwise.
    helix::Subject queued_banner_subject_{};
    char queued_banner_buf_[128] = {};

    helix::xml::IndexedSubjectPool tab_label_pool_{"env_zone_tab_label",
                                                   helix::xml::IndexedSubjectPool::Type::String};
    helix::xml::IndexedSubjectPool tab_state_pool_{"env_zone_tab_state",
                                                   helix::xml::IndexedSubjectPool::Type::Int};
    helix::xml::IndexedSubjectPool tab_active_pool_{"env_zone_tab_active",
                                                    helix::xml::IndexedSubjectPool::Type::Int};

    /// Gate chips: the acting unit's heated gates on a dryer that takes a gate
    /// selection. Every chip starts selected each time the overlay is shown, which
    /// is the whole unit, the start the dryer gets with no selection.
    std::vector<int> dry_gates_;
    std::vector<int> deselected_dry_gates_;
    bool dry_rotate_ = false;
    helix::Subject dry_gate_count_subject_{};
    helix::Subject dry_rotate_visible_subject_{};
    helix::Subject dry_rotate_on_subject_{};
    helix::Subject dry_rotate_label_subject_{};
    char dry_rotate_label_buf_[32] = {};
    helix::xml::IndexedSubjectPool dry_gate_label_pool_{
        "env_dry_gate_label", helix::xml::IndexedSubjectPool::Type::String};
    helix::xml::IndexedSubjectPool dry_gate_selected_pool_{
        "env_dry_gate_selected", helix::xml::IndexedSubjectPool::Type::Int};
};

/// The notice for a Stop that applied to some of a dryer's lanes only: "Stopped drying
/// Gate 2, Gate 3", in the system's own lane noun.
[[nodiscard]] std::string stopped_lanes_text(const std::vector<int>& gates, LaneNoun noun);

inline AmsEnvironmentOverlay& get_ams_environment_overlay() {
    return lazy_global<AmsEnvironmentOverlay>("AmsEnvironmentOverlay");
}

/**
 * @brief Open the environment UI for one unit.
 *
 * The branch lives here rather than inside either overlay, so neither has to decide
 * which one should have been opened. A unit with one zone goes straight to detail; a
 * few interchangeable zones get the tab strip; anything else gets the list.
 *
 * @param host Whose unit numbering @p unit_index uses: a filament-system unit, or a
 *        standalone dryer's zone handle (the dryer's zones open, on that handle's zone).
 */
void open_environment_for_unit(int unit_index, helix::printer::ZoneHostKind host =
                                                   helix::printer::ZoneHostKind::FilamentSystem);

/**
 * @brief Register the AMS environment-indicator badge (component + click callback) once.
 *
 * The single-unit AmsPanel and the multi-unit AmsOverviewPanel both embed the
 * <ams_environment_indicator> badge. Each calls this before parsing the XML that
 * nests it. A process-lifetime guard ensures the component file and the
 * on_env_indicator_clicked event_cb are registered exactly once: the event_cb
 * double-registration is last-wins-safe, but lv_xml_register_component_from_data
 * does an unconditional insert with no dedup, so a second component registration
 * would orphan the first scope node (a bounded one-time leak).
 */
void ensure_ams_env_indicator_registered();

} // namespace helix::ui
