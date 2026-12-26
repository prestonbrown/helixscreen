// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker.h"
#include "ams_lane_nouns.h"
#include "ams_shared_spool_lanes.h"
#include "multiace_status.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

/**
 * @file ams_backend_multiace.h
 * @brief A Snapmaker U1 with multiACE: ACE Pro units upstream of its heads.
 *
 * The U1 stays the printer. Its four heads, `T<n>`, channel_state, pre-print
 * remap, preferences and resume all stay AmsBackendSnapmaker's, on global
 * slots 0..3. Each ACE unit multiACE reports becomes one more unit whose four
 * bays sit at multiace::bay_global(ace, bay); a bay feeds the head its mode
 * routes it to. The engine is driven through its gcode contract only
 * (docs/devel/FILAMENT_BACKEND_MULTIACE.md).
 *
 * Until a frame shows api_version 1 and a multi or head mode, this backend
 * answers exactly as the base does: no ACE units, the stock feed path.
 */
class AmsBackendMultiAce : public AmsBackendSnapmaker,
                           public helix::ILaneNouns,
                           public helix::ISharedSpoolLanes {
  public:
    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::IDryer>()) {
            return static_cast<helix::IDryer*>(&dryer_);
        }
        if (tag == helix::type_tag<helix::ILaneNouns>()) {
            return static_cast<helix::ILaneNouns*>(this);
        }
        if (tag == helix::type_tag<helix::ISharedSpoolLanes>()) {
            return static_cast<helix::ISharedSpoolLanes*>(this);
        }
        return AmsBackendSnapmaker::capability(tag);
    }

    AmsBackendMultiAce(IMoonrakerAPI* api, helix::IMoonrakerClient* client);

    /// A head is a Toolhead while the engine feeds it, else the U1's Feeder; a bay is a Slot.
    [[nodiscard]] helix::ui::LaneNoun lane_noun_for(int global_slot) const override;

    /// Unit 0 is the heads (PARALLEL). An ACE unit is a HUB in head mode, its
    /// four bays merging into the one head wired to it, and PARALLEL in multi
    /// mode, bay s feeding head s.
    [[nodiscard]] PathTopology get_unit_topology(int unit_index) const override;

    [[nodiscard]] PathSegment get_slot_filament_segment(int slot_index) const override;

    /// The bay routed to an ACE-fed head, whose filament the head shows; nullopt everywhere else.
    [[nodiscard]] std::optional<int> upstream_slot(int slot_index) const override;

    /// A routed head wears its bay's number, so the two lanes count one spool.
    [[nodiscard]] int spool_display_number(int slot_index) const override;

    /// A bay load into a full head sends the unload itself.
    [[nodiscard]] bool needs_unload_before_load(const AmsSystemInfo& info,
                                                int target_slot) const override;

    /// A bay feeds the head its mode routes it to, an unrouted one none.
    [[nodiscard]] std::optional<int> head_for_slot(int slot) const override;
    /// An ACE-fed head's one routed bay, or of several the one loaded now.
    [[nodiscard]] std::optional<int> head_source_slot(int head,
                                                      const AmsSystemInfo& info) const override;
    /// An ACE feeds a head the U1 frame reports with no feeder module, so no head
    /// here is a hand load.
    [[nodiscard]] HeadFilamentOps head_filament_ops(int head) const override {
        return AmsBackend::head_filament_ops(head);
    }

    /// Also drops a bay load waiting behind its head's unload, which the restart ended.
    void on_klipper_restarted() override;

    [[nodiscard]] bool can_unload_from_toolhead(int slot_index) const override;
    [[nodiscard]] bool slot_has_filament_at_toolhead(int slot_index) const override;
    [[nodiscard]] bool slot_is_actively_loaded(int slot_index) const override;

    /// multiACE's own faults (id 525, codes from 200) are filed as a filament error on their head.
    [[nodiscard]] std::optional<helix::ErrorEvent>
    classify_error(const std::string& raw_line, const helix::ClassifyContext& ctx) const override;

    /// A head's clear is Snapmaker's; a bay has no head firmware record to
    /// drop and no tag product line to restate.
    void after_override_cleared_locked(int slot_index, SlotInfo& slot) override;

  protected:
    [[nodiscard]] helix::ams::EditPlan plan_edit_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const override;
    [[nodiscard]] std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) override;
    void record_edit_locked(int slot_index, const SlotInfo& edited) override;
    /// Unit 0 has no dryer; every ACE unit has the ACE Pro's.
    [[nodiscard]] std::optional<DryerInfo> dryer_locked(int unit) const override;
    /// The ACE index, which a unit keeps wherever the list puts it.
    [[nodiscard]] int dryer_key_locked(int unit) const override;
    void on_dryer_settled_locked(int key, const std::optional<DryingRequest>& start) override;
    [[nodiscard]] AmsError dryer_start_gcode_locked(const DryingRequest& request,
                                                    std::string& gcode) const override;
    [[nodiscard]] AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const override;
    [[nodiscard]] AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const override;
    void on_job_started_locked(const JobRequest& want, const JobPlan& plan) override;
    void on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) override;
    void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) override;
    [[nodiscard]] int fed_head_locked(int slot_index) const override {
        return head_for_global_locked(slot_index).value_or(slot_index);
    }
    /// A batch load is refused into ACE-fed heads: the engine sequences its own swaps.
    [[nodiscard]] FilamentOpEligibility slot_op_eligibility_locked(int slot_index,
                                                                   bool load) const override;

    [[nodiscard]] bool head_is_upstream_fed_locked(int head) const override;
    [[nodiscard]] bool preload_finish_ends_unload_locked(int head) const override;
    /// While the engine is active, Resume never sends the stock AUTO_FEEDING load.
    [[nodiscard]] bool resume_may_refeed_locked(int head) const override;
    /// The engine's answer while its contract is in force: not while head_loading is set, and for
    /// an ACE-fed head once it is routed, unless route_outlived_. An engine without head_loading
    /// keeps the channel_state latch.
    [[nodiscard]] std::optional<bool> head_loaded_override_locked(int head) const override;
    void apply_extension_locked(const nlohmann::json& status, bool& changed) override;
    /// Rebuilds the units when a head's loaded state moved: a routed bay reads LOADED only then.
    void finish_extension_locked(bool& changed) override;

    /// The base frame parse, then the deferred bay load it may release.
    void handle_status(const nlohmann::json& status) override;

    const char* backend_log_tag() const override {
        return "[AMS multiACE]";
    }

  private:
    static constexpr int kHeads = multiace::kHeadCount;

    /// The engine contract is in force: api_version 1 in multi or head mode.
    [[nodiscard]] bool active_locked() const;

    /// Head @p head is fed by an ACE.
    [[nodiscard]] bool ace_fed_locked(int head) const;

    /// The bay routed to @p head, when one is and its load did not fail.
    [[nodiscard]] std::optional<std::pair<int, int>> routed_bay_locked(int head) const;

    /// The head bay @p global feeds, when @p global names a bay of a unit
    /// this backend shows.
    [[nodiscard]] std::optional<int> head_for_global_locked(int global) const;

    /// Position in units_ of the unit whose idx is @p ace, or -1.
    [[nodiscard]] int unit_position_locked(int ace) const;

    /// The ACE unit an AmsUnit index names, or nullptr for unit 0 and indices
    /// beyond the units shown.
    [[nodiscard]] const multiace::Unit* unit_for_index_locked(int unit_index) const;

    /// Names unit 0 and its heads, then replaces every unit after it from the
    /// held engine state, and total_slots with them.
    void rebuild_units_locked();

    /// A bay load waiting on its head's unload. It goes out once a frame shows the head empty; the
    /// unload's OK is no proof and only starts the grace window, whose end drops the load.
    struct PendingBayLoad {
        int head = -1;
        std::pair<int, int> bay{-1, -1};
        /// Its name when asked for: the unit may have left since.
        std::string unit_name;
        /// When the unload was over, unset while it runs.
        std::optional<std::chrono::steady_clock::time_point> unloaded_at;
    };

    /// A frame can trail the unload's answer.
    static constexpr std::chrono::seconds kPendingLoadGrace{15};

    /// Drops a pending bay load: another filament op owns the heads now.
    void cancel_pending_load_locked(const char* why);

    /// Sends the pending bay load once its head is empty. Drops it with an error once its window
    /// has closed, the engine stops driving the units, or a print holds the heads. Main thread,
    /// without mutex_.
    void advance_pending_load();

    /// Why @p head cannot take a lane load now, or nullopt.
    [[nodiscard]] std::optional<AmsError> head_load_refusal_locked(int head, bool ace_head) const;
    [[nodiscard]] AmsError plan_head_load_locked(int head, JobPlan& plan) const;
    /// A bay into its head: the load, or the unload that has to come first.
    [[nodiscard]] AmsError plan_bay_load_locked(int slot_index, int head, JobPlan& plan) const;
    [[nodiscard]] AmsError plan_unload_locked(int slot_index, JobPlan& plan) const;
    [[nodiscard]] AmsError plan_batch_locked(const JobRequest& want, JobPlan& plan) const;
    [[nodiscard]] bool unloads_for_a_bay(JobKind kind, const JobPlan& plan) const {
        return kind == JobKind::Load && plan.action == AmsAction::UNLOADING;
    }

    // Engine state, merged across delta frames. All under mutex_.
    std::optional<int> api_version_;
    multiace::Mode mode_ = multiace::Mode::UNKNOWN;
    std::array<int, kHeads> head_ace_{0, 1, 2, 3};
    std::array<bool, kHeads> head_feeder_{};
    std::array<bool, kHeads> head_manual_{};
    /// head_loading per head (multiACE 1.99 and later); nullopt: unreported.
    std::array<std::optional<bool>, kHeads> head_loading_{};
    /// The route no longer proves the head loaded: since it was written a load has not finished,
    /// or an unload the engine did not run has ended. A new route clears it.
    std::array<bool, kHeads> route_outlived_{};
    /// Each head's channel_state and load latch as the last frame left them.
    std::array<std::string, kHeads> seen_channel_state_{};
    std::array<bool, kHeads> seen_load_latch_{};
    /// Keeps route_outlived_ up to this frame.
    void note_route_evidence_locked();
    std::array<std::optional<multiace::HeadSource>, kHeads> head_source_{};
    std::vector<multiace::Unit> units_;
    std::unordered_map<int, DryerInfo> dryers_; ///< by ACE index
    EngineDryer dryer_{*this};
    bool swap_in_progress_ = false;
    bool unload_all_active_ = false;
    std::string swap_phase_;
    multiace::LastSwap last_swap_;
    int64_t event_seq_ = -1;
    /// api_version mismatch already logged, so a stream of frames logs once.
    bool api_mismatch_logged_ = false;
    /// Each head's load latch as the units were last built from it.
    std::array<bool, kHeads> built_head_loaded_{};
    /// The bay each head's latch belongs to: the one routed when it was first seen set. A bay
    /// routed later is not loaded yet.
    std::array<std::optional<std::pair<int, int>>, kHeads> latched_bay_{};

    /// Brings latched_bay_ up to this frame's latches and routes. Caller
    /// holds mutex_.
    void note_head_latches_locked();

    /// Each head's lane_noun_for(). Read without mutex_: error text composed under it names heads
    /// too.
    std::array<std::atomic<helix::ui::LaneNoun>, kHeads> head_nouns_{
        helix::ui::LaneNoun::Feeder, helix::ui::LaneNoun::Feeder, helix::ui::LaneNoun::Feeder,
        helix::ui::LaneNoun::Feeder};

    /// Under mutex_.
    std::optional<PendingBayLoad> pending_load_;

    /// Load failures of this frame, emitted once mutex_ is released.
    std::vector<std::string> pending_load_failed_errors_;

  protected:
    /// kPendingLoadGrace, held per backend so a test can close the window.
    /// Under mutex_.
    std::chrono::milliseconds pending_load_grace_{kPendingLoadGrace};
};

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
