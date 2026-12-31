// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "helix_features.h"
#include "label_outcome_hold.h"
#include "spool_change.h"
#include "spoolman_types.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace helix::ui {

/// A spool that went into a place: what the toast about it says and what its Undo puts back.
struct AssignedSpool {
    int slot_index = -1; ///< a lane, kExternalSpoolSlot, or the editor's target
    std::string place;   ///< its name on screen
    SlotInfo before;     ///< what the place held
    SlotInfo after;      ///< what it holds now
    SpoolInfo label;     ///< the spool Print Label prints
    bool created = false;
    bool undoable = false;
    std::optional<MovedFrom> moved;        ///< the lane the spool left, which Undo gives it back
    std::function<SlotInfo()> read_target; ///< what a target holds now; unset for a lane
    std::function<void()> undo_target;     ///< puts a target back
};

/// "Lane 2: Polymaker PLA" with Undo, Print Label, and the new spool's id. @p hold is the
/// label being printed for it: the toast waits a moment to report that too.
void show_assigned_toast(const AssignedSpool& spool,
                         const std::shared_ptr<helix::LabelOutcomeHold>& hold = nullptr);

/// What a label for the spool @p lane holds says, from the lane alone.
[[nodiscard]] SpoolInfo label_spool(const SlotInfo& lane);

#if HELIX_HAS_LABEL_PRINTER
/// Print @p spool's label because the user asked, and report it.
void print_spool_label(const SpoolInfo& spool);

/// Print a just-created spool's label. The outcome is the caller's to report; null when a
/// dialog took the print over and reports it itself.
[[nodiscard]] std::shared_ptr<helix::LabelOutcomeHold>
print_new_spool_label(const SpoolInfo& spool);

/// Report a held label print in toasts of its own.
void report_label_alone(const std::shared_ptr<helix::LabelOutcomeHold>& hold);
#endif

} // namespace helix::ui
