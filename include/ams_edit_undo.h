// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"
#include "filament_slot_override.h"
#include "lane_apply.h"
#include "lane_observation.h"

#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

namespace helix {

/// A lane as an edit found it.
struct EditedLane {
    SlotInfo shown;
    std::optional<helix::ams::FilamentSlotOverride> record;
    std::optional<helix::ams::Observation> spoolman;
};

/// Names an edit to the log that can undo it. Its answer is out for as long as a callback
/// holds this.
struct EditUndo {
    int slot_index = -1;
    /// Puts back what the backend itself moved for the edit. Main thread.
    std::function<void()> also_undo;
    /// The edit wrote the lane record. False leaves the record alone on the way back: it may
    /// describe something else (openams_spoolman keeps lane_data per tool).
    bool recorded = true;
};

/// What undoing an edit has to know: every lane as it was before each edit the printer has
/// yet to answer. Holds values only; the engine writes the outcome back, and guards this with
/// its mutex_.
class EditUndoLog {
  public:
    /// Call before the edit touches the lane, also for one that turns out to send nothing: a
    /// refused earlier edit is then undone without it. @p edited_weight_g is the weight the
    /// edit leaves on the lane.
    [[nodiscard]] std::shared_ptr<EditUndo> begin(int slot_index, EditedLane before,
                                                  float edited_weight_g);

  private:
    struct Edit {
        std::weak_ptr<EditUndo> answer;
        EditedLane before;
        /// A print meters the lane down from here.
        float edited_weight_g = -1.0f;
    };

  public:
    /// A refused edit, to take off a state of its lane that has it: every field goes back to
    /// what it was before the edit, except what a later edit moved.
    class Refused {
      public:
        void take_off(SlotInfo& shown,
                      std::optional<helix::ams::FilamentSlotOverride>& record) const;
        [[nodiscard]] const EditedLane& before() const {
            return edit_.before;
        }
        /// A later edit stated its own weight.
        [[nodiscard]] bool reweighed() const {
            return reweighed_;
        }

      private:
        friend class EditUndoLog;
        Edit edit_;
        std::optional<EditedLane> next_; ///< as the next edit found it; unset without one
        bool reweighed_ = false;
    };

    /// Takes @p undo's edit off what every later edit of the lane goes back to. Unset when the
    /// lane itself has to stay: the edit is settled already, or a later one is still unanswered
    /// and its refusal goes back past both.
    [[nodiscard]] std::optional<Refused> refuse(const std::shared_ptr<EditUndo>& undo);

    /// Another spool is in the lane, which was cleared down to @p kept and @p record: a refused
    /// edit made before this goes back to the lane as it was then, cleared the same way.
    void spool_replaced(int slot_index, const helix::ams::KeptOnClear& kept,
                        const std::optional<helix::ams::FilamentSlotOverride>& record);

    /// An edit of @p slot_index was sent and nothing has answered it yet.
    [[nodiscard]] bool answer_out(int slot_index) const;

  private:
    /// Per slot, oldest first, from the oldest edit still unanswered on.
    std::unordered_map<int, std::vector<Edit>> edits_;
};

} // namespace helix
