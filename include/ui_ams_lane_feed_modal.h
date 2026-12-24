// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_modal.h"

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/subject.h"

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
 * the load sensor. This dialog jogs the lane through ILaneMove, 10 / 20 / 50 / 100 mm
 * at a time, and shows the load sensor live. Once the sensor reads filament, Feed is
 * withdrawn and Load is offered.
 *
 * One move at a time, process-wide: a move's reply is the only thing that frees the
 * next one, so a dialog reopened mid-move cannot queue behind it. Moves are refused
 * while a print blocks filament ops or the system is busy.
 *
 * Subjects are static, as for every modal: the XML engine has one name scope.
 */
class AmsLaneFeedModal : public Modal {
    HELIX_KIND_TAG(AmsLaneFeedModal)

  public:
    using LoadLane = std::function<void(int slot)>;

    /// What the lane's menu row does: hidden, shown but greyed, or usable.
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

    /// The most a lane may be fed, net, from one dialog: well past any lane's length to
    /// its load sensor, so a repeated tap cannot push a strand on without end.
    static constexpr float kNetLimitMm = 600.0f;

    AmsLaneFeedModal(int slot, LoadLane load);
    ~AmsLaneFeedModal() override;

    const char* get_name() const override {
        return "Lane Feed";
    }
    const char* component_name() const override {
        return "ams_lane_feed_modal";
    }

    /// Create the dialog for @p slot and show it, stack-owned. @p load runs the lane
    /// menu's Load for the slot.
    static void show_for(int slot, LoadLane load);

    /// Jog the lane by the selected step. Refused when jog_allowed() says no.
    void jog(int direction);
    /// Select step chip @p index and republish what the jog allows.
    void select_step(int index);

    /// Write the subjects for @p slot from @p backend (nullptr: no backend).
    void populate(const AmsBackend* backend);

    static void init_subjects();
    /// Forget a move still marked in flight, so a test case starts with none.
    static void reset_for_test();

    /// Whether a move is waiting on the firmware's reply.
    [[nodiscard]] static bool move_in_flight();

  protected:
    void on_show() override;
    /// Load.
    void on_ok() override;
    /// Done.
    void on_cancel() override;
    /// Closes without loading: a stray key must not move filament.
    void on_escape() override;

  private:
    void refresh();

    int slot_;
    LoadLane load_;
    float net_mm_ = 0.0f;
    bool sensor_reads_filament_ = false;
    bool hub_reads_filament_ = false;
    bool blocked_ = false;
    float hub_distance_mm_ = 0.0f;
    /// AmsState::backend_generation() when the dialog opened. The slot number names a
    /// lane of that backend, so the dialog closes when another takes its place.
    uint64_t backend_generation_ = 0;
    ObserverGuard revision_observer_;
    ObserverGuard backend_observer_;
    /// Gates a move's completion; last, so it expires first.
    helix::AsyncLifetimeGuard lifetime_;

    static helix::Subject lane_subject_;
    static char lane_buf_[64];
    static helix::Subject prompt_subject_;
    static char prompt_buf_[256];
    static helix::Subject color_subject_;
    static helix::Subject state_subject_;
    static helix::Subject step_subject_;
    static helix::Subject retract_ok_subject_;
    static helix::Subject feed_ok_subject_;
    static helix::Subject load_ok_subject_;
};

} // namespace helix::ui
