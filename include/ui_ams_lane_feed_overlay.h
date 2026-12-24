// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "subject_managed_panel.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>

namespace helix {
class AmsBackend;
} // namespace helix

namespace helix::ui {

/**
 * @brief Feed and Retract for an empty lane on a unit with no prep sensor
 *
 * A lane whose unit has no prep sensor (AmsBackend::slot_has_prep_sensor()) never
 * notices a spool inserted by hand: its drive has to turn before the filament reaches
 * the load sensor. This panel jogs the lane through ILaneMove, 10 / 20 / 50 / 100 mm
 * at a time, and shows the load sensor live. Once the sensor reads filament, Feed is
 * withdrawn and Load is offered.
 *
 * One move at a time, process-wide: a move's reply is the only thing that frees the
 * next one, so a panel reopened mid-move cannot queue behind it. Moves are refused
 * while a print blocks filament ops or the system is busy.
 *
 * What the panel does not do: a move already sent is the firmware's, so closing,
 * covering or sleeping behind the panel neither stops it nor waits for it. The net
 * travel, the selected step and the lane belong to one opening.
 */
class AmsLaneFeedOverlay : public OverlayBase {
  public:
    HELIX_KIND_TAG(AmsLaneFeedOverlay)
    using LoadLane = std::function<void(int slot)>;

    /// What the lane menu's row does: hidden, shown but greyed, or usable.
    enum class MenuRow { Hidden = 0, Disabled = 1, Enabled = 2 };

    /// The lane menu's "Feed Filament" row. Offered for an empty lane that can be fed
    /// by hand (ILaneMove::lane_hand_feedable()), where inserting a spool does nothing
    /// by itself. A lane whose presence is unknown is not empty.
    [[nodiscard]] static MenuRow menu_row(bool hand_feedable, std::optional<bool> presence,
                                          bool system_busy, bool print_blocks_op);

    /// Whether a jog may be sent now. @p direction > 0 feeds, < 0 retracts. Nothing
    /// moves while @p blocked (busy or a print) or a move is @p in_flight. Feed stops
    /// once the load sensor reads filament, so a gripped strand is never pushed on. With
    /// the hub occupied (@p hub_reads_filament, as while another lane is loaded) Feed
    /// takes steps of kHubOccupiedMaxStepMm or less, and none longer than the lane's
    /// distance to its hub (@p hub_distance_mm, 0 when unknown): the load sensor sits
    /// before the hub, so a short step cannot overshoot into it. The net travel
    /// (@p net_mm, feed positive) stays within +/- @p limit_mm.
    [[nodiscard]] static bool jog_allowed(bool sensor_reads_filament, bool hub_reads_filament,
                                          float hub_distance_mm, bool blocked, bool in_flight,
                                          float net_mm, float step_mm, float limit_mm,
                                          int direction);

    /// The longest Feed step with the hub occupied.
    static constexpr float kHubOccupiedMaxStepMm = 20.0f;

    /// The jog distance for step chip @p index (10, 20, 50 or 100 mm); 50 for an
    /// unknown index.
    [[nodiscard]] static float step_mm(int index);

    /// The most a lane may be fed, net, from one opening: well past any lane's length to
    /// its load sensor, so a repeated tap cannot push a strand on without end.
    static constexpr float kNetLimitMm = 600.0f;

    AmsLaneFeedOverlay() = default;
    ~AmsLaneFeedOverlay() override;

    const char* get_name() const override {
        return "Lane Feed";
    }
    const char* xml_component() const override {
        return "ams_lane_feed_overlay";
    }

    /// Open the panel for @p slot. @p load runs the lane menu's Load for the slot.
    static void show_for(int slot, LoadLane load);

    void init_subjects() override;
    void register_callbacks() override;

    /// Jog the lane by the selected step. Refused when jog_allowed() says no.
    void jog(int direction);
    /// Select step chip @p index and republish what the jog allows.
    void select_step(int index);
    /// Load: close the panel and run the lane menu's Load, when the sensor reads
    /// filament and nothing is moving.
    void load();

    /// Write the subjects for the lane from @p backend (nullptr: no backend).
    void populate(const AmsBackend* backend);

    /// Forget a move still marked in flight, so a test case starts with none.
    static void reset_for_test();

    /// Whether a move is waiting on the firmware's reply.
    [[nodiscard]] static bool move_in_flight();

  protected:
    void before_show() override;
    void on_dismissed() override;

  private:
    void refresh();

    int slot_ = -1;
    LoadLane load_;
    float net_mm_ = 0.0f;
    bool sensor_reads_filament_ = false;
    bool hub_reads_filament_ = false;
    bool blocked_ = false;
    float hub_distance_mm_ = 0.0f;
    /// AmsState::backend_generation() when the panel opened. The slot number names a
    /// lane of that backend, so the panel closes when another takes its place.
    uint64_t backend_generation_ = 0;
    /// Bumped by each opening, so a late reply to a move sent in an earlier one leaves
    /// this opening's travel alone.
    unsigned open_id_ = 0;
    ObserverGuard revision_observer_;
    ObserverGuard backend_observer_;

    SubjectManager subjects_;
    helix::Subject lane_subject_{};
    std::array<char, 64> lane_buf_{};
    helix::Subject prompt_subject_{};
    std::array<char, 256> prompt_buf_{};
    helix::Subject color_subject_{};
    helix::Subject state_subject_{};
    helix::Subject moving_subject_{};
    helix::Subject step_subject_{};
    helix::Subject retract_ok_subject_{};
    helix::Subject feed_ok_subject_{};
    helix::Subject load_ok_subject_{};
};

inline AmsLaneFeedOverlay& get_ams_lane_feed_overlay() {
    return lazy_global<AmsLaneFeedOverlay>("AmsLaneFeedOverlay");
}

} // namespace helix::ui
