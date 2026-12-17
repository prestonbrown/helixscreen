// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"

#include <vector>

namespace helix::printer {

/// What happens to the other tools when one tool is aimed at a lane.
enum class ToolRemapShape : int {
    /// Any number of tools may share a lane and a lane may have none
    /// (Happy Hare's TTG map). Aiming a tool moves only that tool.
    Assign = 0,
    /// A lane answers to exactly one tool, so aiming a tool at a lane hands
    /// that lane's tool to the lane the first one left (AFC `SET_MAP`).
    Swap = 1,
};

/// The printer's standing routing as the Tool Map editor shows and edits it.
struct ToolMapState {
    /// Index = tool number, value = global slot index.
    std::vector<int> tool_to_slot;
    /// Per global slot, in the shape the backend's endless-spool editability
    /// writes. Group: the slot's canonical group id (the lowest slot of its
    /// group; a slot on its own carries its own index). PerSlot: the backup
    /// slot, or -1. Empty when endless spool is not editable.
    std::vector<int> endless_spool;

    bool operator==(const ToolMapState& o) const {
        return tool_to_slot == o.tool_to_slot && endless_spool == o.endless_spool;
    }
    bool operator!=(const ToolMapState& o) const {
        return !(*this == o);
    }
};

/// Group ids made canonical: every member carries the lowest slot index among
/// the slots sharing its id. A negative id stands alone and gets its own index.
[[nodiscard]] std::vector<int> canonical_endless_spool_groups(const std::vector<int>& group_ids);

/// The per-slot endless-spool vector @p editability writes, from a relation.
/// Group: canonical group ids. PerSlot: backup slot or -1. ReadOnly: empty.
[[nodiscard]] std::vector<int> endless_spool_draft_vector(const EndlessSpoolConfig& config,
                                                          EndlessSpoolEditability editability,
                                                          int slot_count);

/// One Tool Map editing session: a single draft over the live state, with undo.
///
/// Every edit is a whole-state step, so Undo walks back exactly what the user
/// did, Reset included. The draft never talks to a backend; the caller sends
/// current() through AmsBackend::apply_tool_map().
class ToolMapDraft {
  public:
    struct Rules {
        ToolRemapShape remap = ToolRemapShape::Assign;
        bool tools_editable = false;
        EndlessSpoolEditability endless_spool = EndlessSpoolEditability::ReadOnly;
    };

    /// @param slot_count Global slots a tool may be aimed at.
    ToolMapDraft(ToolMapState live, int slot_count, Rules rules);

    [[nodiscard]] const ToolMapState& base() const {
        return base_;
    }
    [[nodiscard]] const ToolMapState& current() const {
        return current_;
    }
    [[nodiscard]] const Rules& rules() const {
        return rules_;
    }
    [[nodiscard]] int slot_count() const {
        return slot_count_;
    }
    [[nodiscard]] bool dirty() const {
        return current_ != base_;
    }
    [[nodiscard]] bool can_undo() const {
        return !history_.empty();
    }

    /// Aim @p tool at @p slot under the rules' remap shape. One undo step.
    /// False, with no step, when refused or when nothing changes.
    bool assign_tool(int tool, int slot);

    /// Group: put @p slot into @p partner's group, or on its own with -1.
    /// PerSlot: make @p partner the backup of @p slot, or clear it with -1.
    /// One undo step; false when refused or unchanged.
    bool set_runout_partner(int slot, int partner);

    /// Stage @p defaults, taking each part the rules let the user edit and
    /// whose size matches. One undo step; false when nothing changes.
    bool stage(const ToolMapState& defaults);

    /// Step back one edit. False when there is nothing to undo.
    bool undo();

  private:
    bool push(ToolMapState next);

    ToolMapState base_;
    ToolMapState current_;
    std::vector<ToolMapState> history_;
    Rules rules_;
    int slot_count_ = 0;
};

} // namespace helix::printer
